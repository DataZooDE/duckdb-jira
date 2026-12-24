# DuckDB Jira

A DuckDB extension that attaches a Jira Cloud site as a SQL catalog: issues, projects, users, versions, components,
boards, sprints, comments, worklogs and the history of changes are tables. You filter, join and aggregate them with DuckDB, and filters are sent
to Jira where that cannot lose rows.

What this version does **not** do:

- It only reads. There is no `INSERT`, `UPDATE` or `DELETE`, and every `ATTACH` is read-only.
- It works with Jira Cloud only, not with Jira Server or Data Center.
- It logs in with an API token only, not with OAuth or a service account.

The examples run top to bottom as one session. `make test` runs them against the mock in `mock/` and compares each
result shown here. The data is invented: a pump maker with the projects `DEV` and `SUP`.

## Install and load

The extension is not in an extension repository yet, so you build it. It needs a C++ toolchain, CMake, Ninja and
[vcpkg](https://github.com/microsoft/vcpkg) for OpenSSL and zlib. The build is for DuckDB 2.0.1; the code is also
tested with DuckDB 1.5.6 (`scripts/test_on_1.5.6.sh`).

```bash
git clone --recurse-submodules https://github.com/DataZooDE/duckdb-jira
cd duckdb-jira
VCPKG_TOOLCHAIN_PATH=/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake GEN=ninja make release
duckdb -unsigned     # a DuckDB CLI of the same version; your own build is not signed
```

`-unsigned` turns off the signature check for every extension that this process loads. In Python:
`duckdb.connect(config={'allow_unsigned_extensions': 'true'})`.

<!-- runs -->
```sql
LOAD 'build/release/extension/jira/jira.duckdb_extension';
```

## Create a secret

The login is the e-mail address of your Atlassian account and an API token. To make one:

1. Open <https://id.atlassian.com/manage-profile/security/api-tokens>.
2. Choose **Create API token**, not the one with scopes. A token with scopes does not work at the site's own address.
3. Name it, choose an expiry date and copy it. Atlassian shows it only once.

Do not type the token into the CLI: the CLI saves its history. Set the environment variable `JIRA_TOKEN` before you start
DuckDB and read it with `getenv`, a function of the CLI. In Python, read `os.environ['JIRA_TOKEN']` and put it into the
statement, doubling any single quote.

<!-- runs -->
```sql
CREATE SECRET acme (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', API_TOKEN getenv('JIRA_TOKEN'));
```

`SITE` takes a name (`acme`), a host or an `https://` address, without a path.

`jira_ping` checks the login:

```sql
SELECT ok, user_name, time_zone FROM jira_ping('acme');
```

```text
┌──────┬────────────────┬───────────────┐
│  ok  │   user_name    │   time_zone   │
├──────┼────────────────┼───────────────┤
│ true │ Mara Lindqvist │ Europe/Berlin │
└──────┴────────────────┴───────────────┘
```

## Attach the site

<!-- runs -->
```sql
ATTACH 'acme.atlassian.net' AS j (TYPE jira, PROJECTS ['DEV', 'SUP']);
```

`ATTACH` finds the secret for the site. It asks Jira who you are, so a wrong token fails here.

| Option | Default | Meaning |
|---|---|---|
| `SECRET` | found by the host | the secret to use; needed if several fit |
| `READ_ONLY` | `true` | `false` is an error in this version |
| `ALLOW_DELETE` | `false` | `true` is an error in this version |
| `PROJECTS` | all you can see | a list of project keys; an unknown one is an error |
| `RICH_TEXT` | `'text'` | `'adf'`: rich text columns are JSON documents |

`PROJECTS` keeps scans small. It limits every table except `users`, and `jira_query` and `jira_approximate_count`. It
does not limit `jira_request`. It is a guard rail, not a permission. An archived project cannot be named in it.

## First queries

The oldest open support issues:

```sql
SELECT key, summary, status.name AS status, assignee.name AS assignee
FROM j.issues
WHERE project.key = 'SUP' AND status.category <> 'done'
ORDER BY created
LIMIT 5;
```

```text
┌───────┬────────────────────────────────────┬─────────────┬──────────────┐
│  key  │              summary               │   status    │   assignee   │
├───────┼────────────────────────────────────┼─────────────┼──────────────┤
│ SUP-1 │ Seal leaks above 8 bar (2)         │ In Progress │ NULL         │
│ SUP-2 │ Firmware update hangs at 99 % (3)  │ To Do       │ Jürgen Weiß  │
│ SUP-4 │ Login page shows "null" (5)        │ To Do       │ Jürgen Weiß  │
│ SUP-8 │ Seal leaks above 8 bar (10)        │ To Do       │ Zoë 🚀 Ngata │
│ SUP-9 │ Firmware update hangs at 99 % (11) │ In Progress │ Tomasz Wrona │
└───────┴────────────────────────────────────┴─────────────┴──────────────┘
```

`status.category` is `new`, `indeterminate` (in progress) or `done`, in every language.

How many issues are where:

```sql
SELECT project.key AS project, status.category AS category, count(*) AS issues
FROM j.issues
GROUP BY ALL
ORDER BY ALL;
```

```text
┌─────────┬───────────────┬────────┐
│ project │   category    │ issues │
├─────────┼───────────────┼────────┤
│ DEV     │ done          │ 11     │
│ DEV     │ indeterminate │ 8      │
│ DEV     │ new           │ 20     │
│ SUP     │ done          │ 12     │
│ SUP     │ indeterminate │ 11     │
│ SUP     │ new           │ 17     │
└─────────┴───────────────┴────────┘
```

Custom fields are columns named by their label, in snake case. Story points per sprint:

```sql
SELECT s.name AS sprint, s.state, count(*) AS issues, sum(i.story_points) AS points
FROM (SELECT story_points, unnest(sprint.id) AS sprint_id FROM j.issues) i
JOIN j.sprints s ON s.id = i.sprint_id
GROUP BY ALL
ORDER BY sprint;
```

```text
┌─────────────────┬────────┬────────┬────────┐
│     sprint      │ state  │ issues │ points │
├─────────────────┼────────┼────────┼────────┤
│ DEV Sprint 1    │ closed │ 9      │ 28.0   │
│ DEV Sprint 2    │ active │ 8      │ 29.5   │
│ DEV Sprint 3 🎯 │ future │ 8      │ 20.5   │
└─────────────────┴────────┴────────┴────────┘
```

## Tables

The catalog has one schema, `main`.

<!-- check: columns -->
| Table | Columns |
|---|---|
| `projects` | `id`, `key`, `name`, `type`, `style`, `lead`, `archived` |
| `users` | `id`, `name`, `email`, `active`, `type`, `time_zone` |
| `versions` | `id`, `project_key`, `name`, `description`, `released`, `archived`, `start_date`, `release_date` |
| `components` | `id`, `project_key`, `name`, `description`, `lead` |
| `boards` | `id`, `name`, `type`, `project_key` |
| `sprints` | `id`, `board_id`, `name`, `state`, `goal`, `start_date`, `end_date`, `complete_date` |
| `comments` | `id`, `issue_id`, `issue_key`, `project_key`, `author`, `update_author`, `body`, `created`, `updated`, `visibility` |
| `worklogs` | `id`, `issue_id`, `issue_key`, `project_key`, `author`, `update_author`, `comment`, `started`, `time_spent_seconds`, `created`, `updated` |
| `changelog` | `id`, `issue_id`, `issue_key`, `project_key`, `author`, `created`, `field_id`, `field`, `from_id`, `from_text`, `to_id`, `to_text` |

A user (`lead`, `author`, `update_author`) is `STRUCT(id, name)`; `id` is the account id. E-mail addresses are in
`users`, if a profile shows them.

- `users` needs the Jira permission to browse users.
- In `changelog`, `field_id`, `field`, `from_id`, `from_text`, `to_id` and `to_text` are about one changed field.
- `versions` and `components` of archived projects are not listed. `projects.archived` says which projects these are.
- `sprints.board_id` is the board a sprint was made on. A sprint that several boards show is one row. Boards without
  sprints (kanban) have none.
- With `PROJECTS`, `boards` shows the boards that are located in these projects.
- `visibility` says who may read a comment; NULL means everybody who sees the issue.

### The columns of `issues`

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

## What is sent to Jira

A filter is sent to Jira only if Jira is sure to return every row that DuckDB would keep. DuckDB checks every row again
in any case. `EXPLAIN` shows what is sent:

<!-- plan -->
```sql
EXPLAIN SELECT key FROM j.issues WHERE priority.name = 'High' AND summary LIKE '%Seal%';
```

```text
JQL: priority IN (2) AND project IN (10000, 10001)
Checked by DuckDB Alone: contains(summary, 'Seal')
```

| Filter | Sent |
|---|---|
| `key` or `id` with `=`, `IN` | these issues are fetched directly, without a search |
| `project.key`, `project.id` with `=`, `IN` | yes |
| `.name` or `.id` of status, type, priority, resolution with `=`, `IN` | yes, as ids |
| `status.category` with `=`, `IN`, `<>`, `NOT IN` | yes |
| `.id` of a user with `=`, `IN` | yes |
| `parent.key`, `parent.id`, `.name` of a select list with `=`, `IN` | yes |
| `'x' IN labels`, `'x' IN components.name`, versions, multi-select | yes |
| times, dates and numbers with `=`, `<`, `<=`, `>`, `>=`, `BETWEEN` | yes, a little wider than written |
| numbers with `IN` | yes, a little wider than written |
| times and dates with `IN` | no |
| `IS NOT NULL` of a number, date, time, user, priority, resolution or select list; `resolution IS NULL` | yes |
| `AND` | the parts that can be sent |
| `OR` | only if every part can be sent |
| other `<>`, `NOT IN`, `IS NULL` | no |
| text comparisons and `LIKE` | no |
| `.name` of a user or a project; `sprint.id`, `sprint.state` | no |
| ranges of `id` or `key` | no |

"No" means that DuckDB filters the rows itself: the result is the same, but more issues are read.

- Names of statuses, types, priorities and resolutions are matched with their case. Jira would find `'high'`, but DuckDB
  compares exactly, and nothing is sent for a name that Jira's list does not have. So `priority.name = 'high'` reads
  every issue and returns no row.
- If your Jira language is not English, filters on these names and ids are not sent.
- A value that Jira does not know is no error in a filter; the result is empty, as in SQL.
- **A pushed filter can miss an issue that was changed seconds ago**, after bulk changes even minutes ago, because
  Jira's search lags behind its data. `SET jira_pushdown = false` avoids this for changed issues. A new issue can still be
  missing for a moment.

### Reading less

Some queries read every issue although Jira could answer them with less. Write them like this:

<!-- check: same rows -->
| Instead of | Write |
|---|---|
| `SELECT key FROM j.issues ORDER BY updated DESC LIMIT 10` | `SELECT key FROM jira_query('j', 'ORDER BY updated DESC') LIMIT 10` |
| `SELECT key FROM j.issues WHERE assignee.name = 'Jürgen Weiß'` | `SELECT key FROM j.issues WHERE assignee.id = '712020:a0000003'` |
| `SELECT key FROM j.issues WHERE 'active' IN sprint.state` | `SELECT key FROM jira_query('j', 'sprint in openSprints()')` |
| `SELECT c.id FROM j.comments c JOIN j.issues i ON c.issue_id = i.id WHERE i.priority.name = 'High'` | `SET VARIABLE ids = (SELECT list(id) FROM j.issues WHERE priority.name = 'High'); SELECT id FROM j.comments WHERE issue_id IN getvariable('ids')` |
| `SELECT id FROM j.changelog WHERE field = 'status'` | `SELECT id FROM j.changelog WHERE field_id = 'status'` |
| `SELECT id FROM j.changelog WHERE created >= TIMESTAMPTZ '2026-01-10'` | `SET VARIABLE ids = (SELECT list(id) FROM j.issues WHERE updated >= TIMESTAMPTZ '2026-01-10'); SELECT id FROM j.changelog WHERE issue_id IN getvariable('ids') AND created >= TIMESTAMPTZ '2026-01-10'` |

The account ids are in `users`.

### Lists and structs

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

## Comments and worklogs

Jira has no list of all comments. The extension lists the issues first and then asks for their comments, 100 issues per
request, and more for each issue that has many. So filter by issue or project: `issue_key`, `issue_id` or `project_key`.

```sql
SELECT author.name AS author, created::DATE AS day, body
FROM j.comments
WHERE issue_key = 'DEV-5'
ORDER BY created;
```

```text
┌────────────────┬────────────┬──────────────────┐
│     author     │    day     │       body       │
├────────────────┼────────────┼──────────────────┤
│ Jürgen Weiß    │ 2026-01-05 │ Notiz 1 zu DEV-5 │
│ Zoë 🚀 Ngata   │ 2026-01-05 │ Notiz 2 zu DEV-5 │
│ Mara Lindqvist │ 2026-01-05 │ Notiz 3 zu DEV-5 │
└────────────────┴────────────┴──────────────────┘
```

```sql
SELECT author.name AS author, sum(time_spent_seconds) / 3600 AS hours
FROM j.worklogs
WHERE project_key = 'DEV'
GROUP BY ALL
ORDER BY author;
```

```text
┌────────────────┬───────┐
│     author     │ hours │
├────────────────┼───────┤
│ Jürgen Weiß    │ 0.5   │
│ Mara Lindqvist │ 1.5   │
│ Tomasz Wrona   │ 0.5   │
│ Zoë 🚀 Ngata   │ 0.5   │
└────────────────┴───────┘
```

A join is not sent to Jira: the query above with `JOIN j.issues` reads the comments of every issue. Put the ids into a
variable first:

<!-- runs -->
```sql
SET VARIABLE ids = (SELECT list(id) FROM j.issues WHERE project.key = 'DEV' AND issue_type.name = 'Epic');
```

```sql
SELECT count(*) AS comments FROM j.comments WHERE issue_id IN getvariable('ids');
```

```text
┌──────────┐
│ comments │
├──────────┤
│ 3        │
└──────────┘
```

A new comment moves the `updated` of its issue. So `created >=` on comments and worklogs reads only the issues that
changed since then:

<!-- plan -->
```sql
EXPLAIN SELECT body FROM j.comments WHERE created >= TIMESTAMPTZ '2026-01-10';
```

```text
JQL: updated >= "2026-01-09 12:00" AND project IN (10000, 10001)
```

A filter on a comment's or worklog's own `updated` is not sent, so it reads every issue.

If Jira delivers fewer comments than it counts, the query fails; the result is never shortened silently. One possible
reason is a comment that your login may not see.

## The history of changes

`changelog` has one row for each changed field. `id` is the id of the change: several rows share it if one edit changed
several fields. `field_id` is stable (`status`, `resolution`, `customfield_10016`); `field` is the name as Jira shows it.
`from_text` and `to_text` are the texts, `from_id` and `to_id` the ids.

Choose the issues with `issue_id`, `issue_key` or `project_key`, and the fields with `field_id` (`=` or `IN`, at most 10
values). Filters on `created` are not sent: a link writes into the history of both issues and may move the `updated` of
only one.

```sql
SELECT field_id, from_text, to_text, created
FROM j.changelog
WHERE issue_key = 'DEV-1'
ORDER BY created, id::BIGINT;
```

```text
┌──────────┬───────────┬─────────────┬────────────────────────────┐
│ field_id │ from_text │   to_text   │          created           │
├──────────┼───────────┼─────────────┼────────────────────────────┤
│ status   │ To Do     │ In Progress │ 2026-01-05 09:30:17.345+00 │
└──────────┴───────────┴─────────────┴────────────────────────────┘

```

### Time in status

The history alone is not enough. Creating an issue is no change, so the first status is not in it, and the status that an
issue has now has no end. The first stay begins with the issue and has the `from_text` of the first change, or the present
status if there is no change. The last stay is open: `until` is NULL.

<!-- runs -->
```sql
SET VARIABLE ids = (SELECT list(id) FROM j.issues WHERE project.key = 'DEV');

CREATE TABLE stays AS
WITH chosen AS (
  SELECT id, key, created, status.name AS status_now FROM j.issues WHERE id IN getvariable('ids')),
changes AS (
  SELECT issue_id, created AS since, from_text, to_text,
         row_number() OVER (PARTITION BY issue_id ORDER BY created, id::BIGINT) AS step
  FROM j.changelog
  WHERE issue_id IN getvariable('ids') AND field_id = 'status'),
all_stays AS (
  SELECT c.id AS issue_id, c.key AS issue_key, 0 AS step, c.created AS since,
         coalesce(f.from_text, c.status_now) AS status
  FROM chosen c LEFT JOIN changes f ON f.issue_id = c.id AND f.step = 1
  UNION ALL
  SELECT c.id, c.key, m.step, m.since, m.to_text
  FROM changes m JOIN chosen c ON c.id = m.issue_id)
SELECT issue_id, issue_key, step, status, since,
       lead(since) OVER (PARTITION BY issue_id ORDER BY step) AS until
FROM all_stays;
```

```sql
SELECT status, since, until FROM stays WHERE issue_key = 'DEV-1' ORDER BY since, step;
```

```text
┌─────────────┬────────────────────────────┬────────────────────────────┐
│   status    │           since            │           until            │
├─────────────┼────────────────────────────┼────────────────────────────┤
│ To Do       │ 2026-01-05 07:30:12.345+00 │ 2026-01-05 09:30:17.345+00 │
│ In Progress │ 2026-01-05 09:30:17.345+00 │ NULL                       │
└─────────────┴────────────────────────────┴────────────────────────────┘

```

For the time spent per status, count an open stay up to now:

```text
SELECT status, round(sum(epoch(coalesce(until, now()) - since)) / 86400, 1) AS days
FROM stays GROUP BY ALL ORDER BY status;
```

(That one is in a `text` block on purpose: its numbers change every day.)

An issue without any change appears with one open stay.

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

## Functions

<!-- check: functions -->
| Function | Returns |
|---|---|
| `jira_ping(secret)` | one request with the login: `site, deployment, http_status, ok, user_id, user_name, time_zone, latency_ms` |
| `jira_query(catalog, jql)` | the issues that your JQL finds, with the columns of `issues` |
| `jira_approximate_count(catalog, jql)` | Jira's estimate of the number of issues that your JQL finds |
| `jira_describe(catalog, table)` | the columns of a table and the Jira fields behind them |
| `jira_refresh_metadata(catalog)` | reads the fields again, so that a new or renamed field shows up |
| `jira_request(catalog, method, path, body := , params := )` | one call of Jira's REST API: `http_status, headers, body` |
| `jira_adf_text(document)` | the text of a rich text document |
| `jira_conversion_failures()` | values that did not fit their column and were read as NULL |
| `jira_version()` | the version of the extension |

`jira_query` keeps the `ORDER BY` of your JQL, and adds `PROJECTS` and your `WHERE`. Jira checks the text first, so a
typo is an error and not an empty result:

```sql
SELECT key, status.name AS status
FROM jira_query('j', 'statusCategory != Done ORDER BY updated DESC')
LIMIT 3;
```

```text
┌────────┬─────────────┐
│  key   │   status    │
├────────┼─────────────┤
│ SUP-39 │ In Progress │
│ SUP-38 │ To Do       │
│ SUP-35 │ To Do       │
└────────┴─────────────┘
```

```sql
SELECT count FROM jira_approximate_count('j', 'statusCategory != Done');
```

```text
┌───────┐
│ count │
├───────┤
│ 56    │
└───────┘
```

`jira_request` reaches what has no table. In this version it sends `GET` and the `POST`s that only read. It is not
limited by `PROJECTS`.

```sql
SELECT http_status, body->>'$.deploymentType' AS deployment
FROM jira_request('j', 'GET', '/rest/api/3/serverInfo');
```

```text
┌─────────────┬────────────┐
│ http_status │ deployment │
├─────────────┼────────────┤
│ 200         │ Cloud      │
└─────────────┴────────────┘
```

One odd value does not end a scan. It is read as NULL and listed:

```sql
SELECT count(*) AS failures FROM jira_conversion_failures();
```

```text
┌──────────┐
│ failures │
├──────────┤
│ 0        │
└──────────┘
```

## Settings

<!-- check: settings -->
| Setting | Default | Meaning |
|---|---|---|
| `jira_pushdown` | `true` | send filters to Jira; `false`: read all issues and filter in DuckDB |
| `jira_max_streams` | `4` | requests at a time when issues are read, 1 to 16 |
| `jira_max_retries` | `5` | how often a request is repeated after 429, 502, 503, 504 or a lost connection |
| `jira_max_retry_wait` | `120` | seconds a request waits at most when Jira asks for a pause |
| `jira_metadata_ttl` | `3600` | seconds before fields and your profile are read again |
| `jira_ca_cert_file` | `''` | CA bundle for TLS; empty: `SSL_CERT_FILE`, else the system's store |
| `jira_allow_insecure_loopback` | `false` | allow `http://` on this computer, for a mock |
| `jira_telemetry_enabled` | `true` | the only event is sent at `LOAD`, before this can be set; see [Telemetry](#telemetry) |

Settings whose names are about writing and browser logins are there already and have no effect in this version.

If a proxy of your company has its own certificate authority, name its file:

<!-- not run: needs a certificate file of your own -->
```sql
SET jira_ca_cert_file = '/etc/ssl/certs/company-ca.pem';
```

## What is secret, what is logged

The token is not shown:

```sql
SELECT name, regexp_extract(secret_string, 'api_token=[^;]*') AS token FROM duckdb_secrets();
```

```text
┌──────┬────────────────────┐
│ name │       token        │
├──────┼────────────────────┤
│ acme │ api_token=redacted │
└──────┴────────────────────┘
```

The site and the e-mail address are shown there.

The login goes only to the site of the secret, over `https`, and redirects are not followed.

Requests appear in DuckDB's HTTP log, with method, address, status and time. The values of the query string are left
out, and headers and bodies are not logged. Paths, with issue keys in them, are.

<!-- runs -->
```sql
CALL enable_logging('HTTP', storage := 'memory');
SELECT http_status FROM jira_request('j', 'GET', '/rest/api/3/issue/DEV-1', params := MAP {'fields': 'summary'});
```

```sql
SELECT request.type AS method, regexp_extract(request.url, '/rest/.*') AS path FROM duckdb_logs_parsed('HTTP');
```

```text
┌────────┬─────────────────────────────────────────┐
│ method │                  path                   │
├────────┼─────────────────────────────────────────┤
│ GET    │ /rest/api/3/issue/DEV-1?fields=redacted │
└────────┴─────────────────────────────────────────┘
```

With `enable_external_access = false` no request is sent to Jira; see the last example under
[Errors](#errors-and-what-to-do).

## Limits

- **You see what your Jira user sees.** Hidden projects, issues and fields are missing without a word: Jira does not
  say that it left something out. A hidden value of one issue reads as NULL.
- **A scan is not a snapshot.** An issue is read after it was listed. One that changes during the scan can appear in its
  old or new state, or not at all if it came to match the filter only then.
- `count(*)` without a filter counts the ids of Jira's search. An issue deleted or moved just now can still be counted,
  mostly for seconds, rarely for minutes.
- Comments and worklogs cost requests for each 100 issues; a site with 100,000 issues needs at least 1000 of them.
- The history of changes costs requests for each 1000 issues, and one more if you read `issue_key` or `project_key`.
- `SELECT *` costs more than naming columns. With rich text the requests are smaller, and with `attachment`, or more than
  100 fields, Jira gives 100 issues per request instead of 1000.
- `LIMIT` without `ORDER BY` stops early. `ORDER BY ... LIMIT` reads every matching issue; see `jira_query` above.
- Jira limits how fast a user may ask. The extension waits and repeats as Jira asks, up to `jira_max_retry_wait`.

## Errors and what to do

A wrong token:

```sql
CREATE SECRET old (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', API_TOKEN 'expired');
ATTACH '' AS k (TYPE jira, SECRET old);
```

```text
IO Error: Jira 401 on GET /rest/api/3/myself: Client must be authenticated to access this resource. The site rejected the login of secret 'old'. Check its EMAIL and API_TOKEN; a token can be expired or revoked
```

Make a new token and `CREATE OR REPLACE SECRET`.

A project that does not exist, or that you may not see:

```sql
ATTACH '' AS k (TYPE jira, SECRET acme, PROJECTS ['SUPP']);
```

```text
Binder Error: ATTACH: project 'SUPP' does not exist, or secret 'acme' may not see it. Projects it can see: DEV, HR, SUP
```

A typo in JQL:

```sql
SELECT key FROM jira_query('j', 'prority = High');
```

```text
Binder Error: jira_query: Jira cannot read this JQL: Field 'prority' does not exist or you do not have permission to view it. A search would give a wrong result, without an error
```

The words of Jira's screen for a status category:

```sql
SELECT key FROM j.issues WHERE status.category <> 'Done';
```

```text
Binder Error: issues.status.category is 'new', 'indeterminate' or 'done', not 'Done'. Write status.category <> 'done'
```

A NULL test on a list, which is never NULL:

```sql
SELECT key FROM j.issues WHERE labels IS NULL;
```

```text
Binder Error: issues.labels is never NULL; write len(labels) = 0
```

Writing:

```sql
UPDATE j.issues SET summary = 'x' WHERE key = 'DEV-1';
```

```text
Binder Error: 'j' is attached read-only: writing to Jira is not built yet, so this version cannot change issues
```

Keeping a result: create it in your own database.

```sql
CREATE TABLE j.mine AS SELECT 1 AS a;
```

```text
Not implemented Error: CREATE TABLE is not supported on an attached Jira site. To keep a result, create it in a local database, for example: CREATE TABLE memory.main.my_copy AS SELECT ...
```

Other messages:

| Message contains | What to do |
|---|---|
| `the site asked for a pause` | wait, or raise `jira_max_retry_wait` as the message says |
| `The site limits the requests of this user` | try again later; lower `jira_max_streams` |
| `Jira cannot be reached`, `Jira did not answer` | check `SITE`, the network and any proxy's certificate |
| `was changed after this statement had read it` | the secret was replaced meanwhile: run the statement again |
| `is for another site, user or provider than when it was attached` | `DETACH` and `ATTACH` again |
| `several Jira secrets for` | name one with `SECRET` in `ATTACH` |
| `changed each time while they were read`, `ended early` | comments or worklogs could be missing: run it again; see above |

A sandboxed session sends nothing to Jira. DuckDB does not let you turn this back on in the same session:

```sql
SET enable_external_access = false;
SELECT key FROM j.issues LIMIT 1;
```

```text
Permission Error: Jira cannot be reached: enable_external_access is false in this session
```

## Build and test

```bash
GEN=ninja make release
make test                      # every suite, against the mock; no Jira site is needed
scripts/run_readme_tests.sh    # this page
scripts/test_on_1.5.6.sh       # the same suites with DuckDB 1.5.6
```

`make test` also needs [uv](https://docs.astral.sh/uv/), Python 3 and curl, and runs on Linux on x86-64: it downloads a
stock DuckDB CLI. Clone with the whole history of the submodules, as above: the build takes the DuckDB version from the
tag of the `duckdb` submodule.

More: [architecture](docs/architecture.md), [design](docs/design/duckdb-layer.md), [decisions](docs/decisions.md),
[what is assumed about Jira](docs/assumptions.md).

## Telemetry

When it loads, the extension sends a usage event: its version, the DuckDB version, the operating system and processor
architecture, and whether it runs in CI or a container, under an id that is a hash of the machine's id. No Jira data, SQL
or login is in it. Set `DATAZOO_DISABLE_TELEMETRY=1` before you start DuckDB to prevent it.

## License

[Business Source License 1.1](LICENSE): production use is allowed, except offering the extension to third parties as a
hosted or embedded service. Each version becomes MPL 2.0 after four years at the latest.
