# Errors and what to do

[DuckDB Jira](../README.md) / Errors and what to do

The errors you are likely to meet, with their full text. Conditions on lists and structs that are errors are on the
[tables](tables.md#lists-and-structs) page.

The examples run top to bottom as one session and are tested against a mock Jira. The data is invented: a pump maker with
the projects `DEV` and `SUP`. You need a [build of the extension](../README.md#install) and your API token in the
environment variable `JIRA_TOKEN` ([connect](connect.md)). The session starts with:

<!-- runs -->
```sql
LOAD 'build/release/extension/jira/jira.duckdb_extension';
CREATE SECRET acme (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', API_TOKEN getenv('JIRA_TOKEN'));
ATTACH 'acme.atlassian.net' AS j (TYPE jira, PROJECTS ['DEV', 'SUP']);
```

## By error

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
Binder Error: ATTACH: project 'SUPP' does not exist, or secret 'acme' may not see it. Projects it can see: DEV, HR, SUP. If it was deleted, leave it out of PROJECTS; a mirror then asks for accept_missing_projects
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

The same for the column of the table `statuses`:

```sql
SELECT name FROM j.statuses WHERE category <> 'Done';
```

```text
Binder Error: statuses.category is 'new', 'indeterminate' or 'done', not 'Done'. Write category <> 'done'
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
Binder Error: 'j' is attached read-only. To change issues, attach the site once more for writing: ATTACH 'acme.atlassian.net' AS j_write (TYPE jira, SECRET acme, READ_ONLY false, PROJECTS ['DEV', 'SUP'])
```

Other errors of writing. Those about a `COMMIT` leave what was applied; `jira_last_commit()` says what became of each
change.

| Message contains | What to do |
|---|---|
| `The outcome of`, `unknown` | look in Jira before you run it again; new issues: [find them by the commit id](reference.md#writing) |
| `Jira rejected`, `not sent` | read `error_message` in `jira_last_commit()`, correct it, and send only the `rejected` and `skipped` rows again |
| `The change may have been made` | a `jira_request` without a sure answer: look in Jira before you run it again |
| `does not allow deletes` | `ATTACH` once more with `ALLOW_DELETE true`, as the message shows |
| `DELETE without WHERE` | add a `WHERE`; `WHERE true` if you mean every issue |
| `transitions lead` | choose one: `SET jira_transition = '...'`, run the `UPDATE` again, then `RESET jira_transition` |
| `has formatting` | attach with `RICH_TEXT 'adf'` to write the document, or `SET jira_overwrite_formatting = true` to lose the formatting |
| `jira_max_write_rows allows`, `jira_max_delete_rows allows` | narrow the statement, or raise the settings that the message names |
| `never deletes sub-tasks by itself` | name the sub-tasks in the same `DELETE` |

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
| `no field 'issuelinks'` | issue linking is switched off on the site, or your user may not see it; `links` has nothing to read |
| `Jira's links of issue`, `Jira's link ... of issue` | Jira's answer could lose a link: run it again, and report it if it stays |
| `changed each time while they were read`, `ended early` | comments or worklogs could be missing: run it again; see [comments and worklogs](history.md#comments-and-worklogs) |

Errors of `jira_sync` begin with `jira_sync: `. When it refuses or fails, the copy is as it was
([keep a copy](mirror.md)):

| Message contains | What to do |
|---|---|
| `are gone from Jira` | look in Jira and at your user's rights; if the issues were deleted, run once with the `max_delete` or `accept_empty` of the message |
| `does not see project`, `which is not in PROJECTS any more` | [projects that vanish](mirror.md#projects-that-vanish): restore the project or right, or `accept_missing_projects` |
| `another run on`, `has taken over` | wait; after a killed run see [a run that was killed](mirror.md#a-run-that-was-killed) |
| `exists and is not a mirror` | choose another target, or drop the table yourself |
| `mirrors`, `, not` | the copy was made with other options: use another target, or `full := true` |
| `Jira cannot read this JQL` | correct `query`; a field or sprint that it names may be gone |

If `ATTACH` says that a project of `PROJECTS` does not exist, take it out of `PROJECTS`; a copy that had it then asks for
`accept_missing_projects`.

A sandboxed session sends nothing to Jira. DuckDB does not let you turn this back on in the same session:

```sql
SET enable_external_access = false;
SELECT key FROM j.issues LIMIT 1;
```

```text
Permission Error: Jira cannot be reached: enable_external_access is false in this session
```
