# History, comments and worklogs

[DuckDB Jira](../README.md) / History, comments and worklogs

What happened to an issue: its changes, the time it spent in each status, what was written and what was booked.
The columns of these tables are on the [tables](tables.md) page.

The examples run top to bottom as one session and are tested against a mock Jira. The data is invented: a pump maker with
the projects `DEV` and `SUP`. You need a [build of the extension](../README.md#install) and your API token in the
environment variable `JIRA_TOKEN` ([connect](connect.md)). The session starts with:

<!-- runs -->
```sql
LOAD 'build/release/extension/jira/jira.duckdb_extension';
CREATE SECRET acme (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', API_TOKEN getenv('JIRA_TOKEN'));
ATTACH 'acme.atlassian.net' AS j (TYPE jira, PROJECTS ['DEV', 'SUP']);
```

## The history of changes

`changelog` has one row for each changed field. `id` is the id of the change: several rows share it if one edit changed
several fields. `field_id` is stable (`status`, `resolution`, `customfield_10016`); `field` is the name as Jira shows it.
`from_text` and `to_text` are the texts, `from_id` and `to_id` the ids.

Choose the issues with `issue_id`, `issue_key` or `project_key`, and the fields with `field_id` (`=` or `IN`, at most 10
values). Filters on `created` are not sent to Jira; DuckDB applies them.

A new link between two issues is in the history of both, as `field = 'Link'` with the other issue's key in `to_id`. Jira gives
these rows no `field_id`, so choose them with `field`.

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

The category of the status that a change led to comes from `statuses`, joined by the id. That is also right for a status
that no issue has today:

```sql
SELECT c.from_text, c.to_text, s.category
FROM j.changelog c LEFT JOIN j.statuses s ON s.id = c.to_id
WHERE c.issue_key = 'DEV-1' AND c.field_id = 'status';
```

```text
┌───────────┬─────────────┬───────────────┐
│ from_text │   to_text   │   category    │
├───────────┼─────────────┼───────────────┤
│ To Do     │ In Progress │ indeterminate │
└───────────┴─────────────┴───────────────┘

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
