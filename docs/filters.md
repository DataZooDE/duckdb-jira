# Filters and JQL

[DuckDB Jira](../README.md) / Filters and JQL

What of a `WHERE` clause Jira does, how to read less, and how to send your own JQL.
Conditions on lists and structs that are errors are on the [tables](tables.md#lists-and-structs) page.

The examples run top to bottom as one session and are tested against a mock Jira. The data is invented: a pump maker with
the projects `DEV` and `SUP`. You need the [extension installed](../README.md#install) and your API token in the
environment variable `JIRA_TOKEN` ([connect](connect.md)). The session starts with:

<!-- runs -->
```sql
LOAD jira;
CREATE SECRET acme (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', API_TOKEN getenv('JIRA_TOKEN'));
ATTACH 'acme.atlassian.net' AS j (TYPE jira, PROJECTS ['DEV', 'SUP']);
```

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

**Is the language of your Jira profile not English?** Then filters on the name or id of a status, type, priority or
resolution are not sent, and every issue in `PROJECTS` is read. Use `status.category`, which is sent in every language, or
[your own JQL](#your-own-jql).

- Names of statuses, types, priorities and resolutions are matched with their case. Jira would find `'high'`, but DuckDB
  compares exactly, and nothing is sent for a name that Jira's list does not have. So `priority.name = 'high'` reads
  every issue and returns no row.
- A value that Jira does not know is no error in a filter; the result is empty, as in SQL.
- **A pushed filter can miss an issue that was changed seconds ago**, after bulk changes even minutes ago, because
  Jira's search lags behind its data. `SET jira_pushdown = false` avoids this for changed issues. A new issue can still be
  missing for a moment.
- What this DuckDB process changed through the extension in the last 10 minutes is found at once.

## Reading less

Some queries read every issue although Jira could answer them with less. Write them like this:

<!-- check: same rows -->
| Instead of | Write |
|---|---|
| `SELECT key FROM j.issues ORDER BY updated DESC LIMIT 10` | `SELECT key FROM jira_query('j', 'ORDER BY updated DESC') LIMIT 10` |
| `SELECT key FROM j.issues WHERE assignee.name = 'Jürgen Weiß'` | `SELECT key FROM j.issues WHERE assignee.id = '712020:a0000003'` |
| `SELECT key FROM j.issues WHERE 'active' IN sprint.state` | `SELECT key FROM jira_query('j', 'sprint in openSprints()')` |
| `SELECT c.id FROM j.comments c JOIN j.issues i ON c.issue_id = i.id WHERE i.priority.name = 'High'` | `SET VARIABLE ids = (SELECT list(id) FROM j.issues WHERE priority.name = 'High'); SELECT id FROM j.comments WHERE issue_id IN getvariable('ids')` |
| `SELECT id FROM j.links WHERE linked_issue_key = 'DEV-6'` | `SELECT id FROM j.links WHERE issue_key = 'DEV-6'` |
| `SELECT id FROM j.changelog WHERE field = 'status'` | `SELECT id FROM j.changelog WHERE field_id = 'status'` |
| `SELECT id FROM j.changelog WHERE created >= TIMESTAMPTZ '2026-01-10'` | `SET VARIABLE ids = (SELECT list(id) FROM j.issues WHERE updated >= TIMESTAMPTZ '2026-01-10'); SELECT id FROM j.changelog WHERE issue_id IN getvariable('ids') AND created >= TIMESTAMPTZ '2026-01-10'` |

The account ids are in `users`.

A filter on the other end of a link reads every issue. The same links, seen from `DEV-6`, come with `issue_key = 'DEV-6'`,
with `linked_issue_key` naming what was in `issue_key`; that works only if you see `DEV-6` and `PROJECTS` has it.

## Your own JQL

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
