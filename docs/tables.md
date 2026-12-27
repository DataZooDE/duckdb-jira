# Tables

[DuckDB Jira](../README.md) / Tables

The tables of an attached site, the columns of `issues`, and their types.

The examples run top to bottom as one session and are tested against a mock Jira. The data is invented: a pump maker with
the projects `DEV` and `SUP`. You need a [build of the extension](../README.md#install) and your API token in the
environment variable `JIRA_TOKEN` ([connect](connect.md)). The session starts with:

<!-- runs -->
```sql
LOAD 'build/release/extension/jira/jira.duckdb_extension';
CREATE SECRET acme (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', API_TOKEN getenv('JIRA_TOKEN'));
ATTACH 'acme.atlassian.net' AS j (TYPE jira, PROJECTS ['DEV', 'SUP']);
```

## The tables of the catalog

The catalog has one schema, `main`.

<!-- check: columns -->
| Table | Columns |
|---|---|
| `projects` | `id`, `key`, `name`, `type`, `style`, `lead`, `archived` |
| `users` | `id`, `name`, `email`, `active`, `type`, `time_zone` |
| `statuses` | `id`, `name`, `category`, `description`, `project_id`, `project_key` |
| `versions` | `id`, `project_key`, `name`, `description`, `released`, `archived`, `start_date`, `release_date` |
| `components` | `id`, `project_key`, `name`, `description`, `lead` |
| `boards` | `id`, `name`, `type`, `project_key` |
| `sprints` | `id`, `board_id`, `name`, `state`, `goal`, `start_date`, `end_date`, `complete_date` |
| `comments` | `id`, `issue_id`, `issue_key`, `project_key`, `author`, `update_author`, `body`, `created`, `updated`, `visibility` |
| `worklogs` | `id`, `issue_id`, `issue_key`, `project_key`, `author`, `update_author`, `comment`, `started`, `time_spent_seconds`, `created`, `updated` |
| `changelog` | `id`, `issue_id`, `issue_key`, `project_key`, `author`, `created`, `field_id`, `field`, `from_id`, `from_text`, `to_id`, `to_text` |
| `links` | `id`, `issue_id`, `issue_key`, `project_key`, `type`, `direction`, `relation`, `linked_issue_id`, `linked_issue_key` |
| `attachments` | `id`, `issue_id`, `issue_key`, `project_key`, `filename`, `mime_type`, `size`, `author`, `created` |
| `uploads` | `issue_id`, `issue_key`, `filename`, `mime_type`, `content` |

A user (`lead`, `author`, `update_author`) is `STRUCT(id, name)`; `id` is the account id. E-mail addresses are in
`users`, if a profile shows them.

- `users` needs the Jira permission to browse users.
- In `changelog`, `field_id`, `field`, `from_id`, `from_text`, `to_id` and `to_text` are about one changed field.
- `versions` and `components` of archived projects are not listed. `projects.archived` says which projects these are.
- `sprints.board_id` is the board a sprint was made on. A sprint that several boards show is one row. Boards without
  sprints (kanban) have none.
- With `PROJECTS`, `boards` shows the boards that are located in these projects.
- `statuses` has one row for each status. `project_id` and `project_key` name the team-managed project that a status
  belongs to; both are NULL for a status that does not belong to one project. A `project_id` without a `project_key` is a
  project that the list of projects does not show you.
- Team-managed projects can use statuses without a project too, besides own ones. So `WHERE project_key = 'X'` does not
  give all statuses that project `X` uses.
- **Join statuses by `id`, not by name.** The same name can occur with several ids, as when team-managed projects make
  their own "To Do". `GROUP BY name` adds them up, which is often wanted; `GROUP BY id` does not.
- `statuses.category` is Jira's key, as `status.category` of an issue: `new`, `indeterminate`, `done` or `undefined`.
  The words on Jira's screen are refused.
- With `PROJECTS`, `statuses` shows the statuses of these projects and all shared ones. Jira does not say there which
  projects use a shared status, so some can belong to workflows outside. A status of a team-managed project outside is
  not there, though the history of an issue that was moved in can name it.
- `statuses` is one request; reading `project_key` also reads the list of projects.
- `uploads` only takes `INSERT`: each row is a [new file](reference.md#uploading-files).
- `visibility` says who may read a comment; NULL means everybody who sees the issue.
- `attachments` has the files of issues, without their bytes: those come from
  [`jira_attachment_content`](reference.md#files-of-issues). `mime_type` is NULL for a file that was uploaded without a
  type, and `size` counts bytes.

## Links

`links` has one row for each link **and end**: a link between two issues that you can see is there twice, once from each
side. A row reads from left to right, as `DEV-4` `blocks` `DEV-6` and `DEV-6` `is blocked by` `DEV-4`.

- `type` is `STRUCT(id, name)`, such as `Blocks`. `direction` is `outward` or `inward`, `relation` the wording of the
  type for that direction. The key is (`id`, `direction`).
- `linked_issue_id` and `linked_issue_key` name the other end. Join it to `issues` for its summary and status.
- With `PROJECTS`, the issue that shows the link is one of these projects; the other end can be outside. A join to
  `issues` then finds nothing for it: use a `LEFT JOIN` to keep the row.
- A link to an issue that you cannot see is, as far as is known, not there at all, and nothing says so (not yet checked on a
  real site). If Jira names a link without naming the other end, `direction`, `relation`, `linked_issue_id` and
  `linked_issue_key` are NULL.
- `count(*)` counts most links twice. `count(DISTINCT id)` counts each once.
- Jira does not say how many links an issue has, so a list that Jira cut short could not be told from a whole one. An issue
  with 60 links was read whole on a real site; more were not tried.
- Sub-tasks and parents are not links: they are in `issues.parent`. Web links are not in the table.
- The two ends are read at different times: a link made or removed meanwhile can be there from one end only.

The open issues that wait for an open one:

```sql
SELECT i.key, b.key AS blocker, b.status.name AS blocker_status
FROM j.issues i
JOIN j.links l ON l.issue_id = i.id
JOIN j.issues b ON b.id = l.linked_issue_id
WHERE l.type.name = 'Blocks' AND l.direction = 'inward'
  AND i.status.category <> 'done' AND b.status.category <> 'done'
ORDER BY ALL;
```

```text
┌───────┬─────────┬────────────────┐
│  key  │ blocker │ blocker_status │
├───────┼─────────┼────────────────┤
│ SUP-1 │ DEV-14  │ To Do          │
│ SUP-2 │ SUP-1   │ In Progress    │
└───────┴─────────┴────────────────┘
```

One row per link, whichever end you see:

```sql
SELECT DISTINCT type.name AS type,
       CASE direction WHEN 'outward' THEN issue_key ELSE linked_issue_key END AS source,
       CASE direction WHEN 'outward' THEN linked_issue_key ELSE issue_key END AS target
FROM j.links
WHERE direction IS NOT NULL
ORDER BY ALL;
```

```text
┌────────┬────────┬────────┐
│  type  │ source │ target │
├────────┼────────┼────────┤
│ Blocks │ DEV-14 │ SUP-1  │
│ Blocks │ DEV-4  │ DEV-6  │
│ Blocks │ DEV-7  │ SUP-2  │
│ Blocks │ SUP-1  │ SUP-2  │
└────────┴────────┴────────┘
```

Do not take `WHERE direction = 'outward'` for this: it loses the links whose source you cannot see or that is outside
`PROJECTS`.

## The columns of `issues`

`issues` has a column for each field of your site: `id`, `key`, the system fields, then the custom fields by field
number. These are the usual ones:

<!-- check: issue columns -->
| Columns | Type |
|---|---|
| `id`, `key`, `summary` | `VARCHAR` |
| `issue_type` | `STRUCT(id VARCHAR, "name" VARCHAR, "level" INTEGER)` |
| `status` | `STRUCT(id VARCHAR, "name" VARCHAR, category VARCHAR)` |
| `priority`, `resolution` | `STRUCT(id VARCHAR, "name" VARCHAR)` |
| `project` | `STRUCT(id VARCHAR, "key" VARCHAR, "name" VARCHAR)` |
| `parent` | `STRUCT(id VARCHAR, "key" VARCHAR)` |
| `assignee`, `reporter`, `creator` | `STRUCT(id VARCHAR, "name" VARCHAR)` |
| `created`, `updated`, `resolved` | `TIMESTAMP WITH TIME ZONE` |
| `due_date` | `DATE` |
| `labels` | `VARCHAR[]` |
| `components`, `fix_versions`, `affects_versions` | `STRUCT(id VARCHAR[], "name" VARCHAR[])` |
| `description`, `environment` | `VARCHAR` |
| `sprint` | `STRUCT(id VARCHAR[], "name" VARCHAR[], state VARCHAR[])` |

- `issue_type.level` is 1 for an epic, 0 for a standard issue, -1 for a sub-task.
- `sprint` holds every sprint the issue was in.
- Custom fields: a number is `DOUBLE`, a date `DATE`, a time `TIMESTAMPTZ`, a select list `STRUCT(id, name)`, a
  multi-select `STRUCT(id[], name[])`, a type the extension does not know `JSON`.
- A single value that is empty is NULL. A list is never NULL but empty.
- Two fields with the same label both get their number: `severity_10035`, `severity_10036`.
- A custom field also answers to `customfield_10016`. A query that uses this name survives a new label. `SELECT *` does
  not show these names, and they are not found through a view or subquery that selects `*`.
- Times are shown in the `TimeZone` of your DuckDB session. The results here use UTC.

`jira_describe` lists every column with its Jira field:

```sql
SELECT column_name, label, field_id, custom, filterable
FROM jira_describe('j', 'issues')
WHERE column_name IN ('due_date', 'story_points', 'severity_10035', 'summary')
ORDER BY column_name;
```

```text
┌────────────────┬──────────────┬───────────────────┬────────┬────────────┐
│  column_name   │    label     │     field_id      │ custom │ filterable │
├────────────────┼──────────────┼───────────────────┼────────┼────────────┤
│ due_date       │ Due date     │ duedate           │ false  │ true       │
│ severity_10035 │ Severity     │ customfield_10035 │ true   │ true       │
│ story_points   │ Story Points │ customfield_10016 │ true   │ true       │
│ summary        │ Summary      │ summary           │ false  │ false      │
└────────────────┴──────────────┴───────────────────┴────────┴────────────┘
```

`filterable` says whether a `WHERE` on the column can be sent to Jira at all.

## Lists and structs

Some conditions that look natural are errors:

<!-- check: says -->
| You wrote | DuckDB says | Write |
|---|---|---|
| `priority = 'High'` | `Type VARCHAR with value 'High' can't be cast to the destination type STRUCT` | `priority.name = 'High'` |
| `labels = 'leak'` | `Type VARCHAR with value 'leak' can't be cast to the destination type VARCHAR[]` | `'leak' IN labels` |
| `sprint.state = 'active'` | `Type VARCHAR with value 'active' can't be cast to the destination type VARCHAR[]` | `'active' IN sprint.state` |
| `components.name = 'API'` | `Type VARCHAR with value 'API' can't be cast to the destination type VARCHAR[]` | `'API' IN components.name` |
| `sprint.id = 2` | `Unimplemented type for cast (INTEGER -> VARCHAR[])` | `'2' IN sprint.id` |
| `2 IN sprint.id` | `Cannot deduce template type 'T'` | `'2' IN sprint.id` |

## Ids are text

Jira writes ids as text, and so do all the tables. Joins need no casts, but a comparison with a number does not bind:

```sql
SELECT count(*) FROM j.issues WHERE id > 10000;
```

```text
Binder Error: Cannot compare values of type VARCHAR and type INTEGER_LITERAL - an explicit cast is required
```

Compare with a cast:

```sql
SELECT count(*) AS issues FROM j.issues WHERE id::BIGINT > 10000;
```

```text
┌────────┐
│ issues │
├────────┤
│ 79     │
└────────┘
```

As text, `'DEV-10'` sorts before `'DEV-2'`. Sort by `created`, or by `id::BIGINT`.

## Rich text

`description`, `environment`, custom multi-line texts, `comments.body` and `worklogs.comment` are plain text. To get
Jira's document (ADF) as JSON, attach with `RICH_TEXT 'adf'`; `jira_adf_text` turns such a document into text:

<!-- runs -->
```sql
ATTACH 'acme.atlassian.net' AS docs (TYPE jira, RICH_TEXT 'adf');
```

```sql
SELECT key, description->>'$.content[0].type' AS first_block, jira_adf_text(description) LIKE 'Seeded%' AS text
FROM docs.issues
WHERE key = 'SUP-1';
```

```text
┌───────┬─────────────┬──────┐
│  key  │ first_block │ text │
├───────┼─────────────┼──────┤
│ SUP-1 │ paragraph   │ true │
└───────┴─────────────┴──────┘
```
