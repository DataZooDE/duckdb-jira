# Reference

[DuckDB Jira](../README.md) / Reference

Functions, writing, settings, logging and limits.

The examples run top to bottom as one session and are tested against a mock Jira. The data is invented: a pump maker with
the projects `DEV` and `SUP`. You need the [extension installed](../README.md#install) and your API token in the
environment variable `JIRA_TOKEN` ([connect](connect.md)). The session starts with:

<!-- runs -->
```sql
LOAD jira;
CREATE SECRET acme (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', API_TOKEN getenv('JIRA_TOKEN'));
ATTACH 'acme.atlassian.net' AS j (TYPE jira, PROJECTS ['DEV', 'SUP']);
```

## Functions

<!-- check: functions -->
| Function | Returns |
|---|---|
| `jira_login(secret, open_browser :=, redirect_url :=)` | signs a user in at Atlassian, for a secret of `PROVIDER oauth_authorization_code`: `secret, site, user_id, user_name, granted_scope, stored_in, url`, see [signing in](#secrets-and-signing-in) |
| `jira_ping(secret)` | one request with the login: `site, deployment, http_status, ok, user_id, user_name, time_zone, latency_ms` |
| `jira_attachment_content(catalog, issue, filename := , ids := )` | the files of an issue or a list of issues, with their bytes, see [files of issues](#files-of-issues) |
| `jira_query(catalog, jql)` | the issues that your JQL finds, with the columns of `issues` |
| `jira_approximate_count(catalog, jql)` | Jira's estimate of the number of issues that your JQL finds |
| `jira_describe(catalog, table)` | the columns of a table and the Jira fields behind them |
| `jira_refresh_metadata(catalog)` | reads the fields again, so that a new or renamed field shows up |
| `jira_request(catalog, method, path, body := , params := )` | one call of Jira's REST API: `http_status, headers, body` |
| `jira_sync(catalog, table, target :=, query :=, fields :=, deletes :=, overlap :=, full :=, max_delete :=, reconcile_every :=, refresh_every :=, accept_missing_projects :=, accept_empty :=)` | brings a copy of `issues`, `comments`, `worklogs`, `changelog` or `links` up to date ([keep a copy](mirror.md)): `run_id, target, mode, rows_read, inserted, updated, unchanged, left_query, deleted, restored, deletes_by, watermark, duration, conversion_failures, note` |
| `jira_adf_text(document)` | the text of a rich text document |
| `jira_last_commit()` | what became of each change of the last `COMMIT` of this connection: `commit_id, seq, site, table_name, op, id, key, summary, status, verification, may_have_mailed, http_status, error_message, error_detail`, see [writing](#writing) |
| `jira_conversion_failures()` | values that did not fit their column and were read as NULL: `table_name, column_name, id, value, duckdb_type` |
| `jira_version()` | the version of the extension |

See [your own JQL](filters.md#your-own-jql) for `jira_query` and `jira_approximate_count`.

## Secrets and signing in

A secret is `CREATE [OR REPLACE] [PERSISTENT] SECRET name (TYPE jira, ...)`. `PROVIDER` defaults to `api_token`. Every
provider needs `SITE`: a name, a host or an `https://` address.

| `PROVIDER` | Required besides `SITE` | Optional | Hidden in `duckdb_secrets()` |
|---|---|---|---|
| `api_token` | `EMAIL`, `API_TOKEN` | | `api_token` |
| `service_account` | `API_TOKEN` | | `api_token` |
| `oauth_client_credentials` | `CLIENT_ID`, `CLIENT_SECRET` | | `client_secret` |
| `oauth_authorization_code` | `CLIENT_ID`, `CLIENT_SECRET` | `REDIRECT_URI` (default `http://localhost:65000/`), `OAUTH_SCOPE` (default `read:jira-work read:jira-user`) | `client_secret`, `refresh_token`, `access_token` |

`jira_login` writes `login_id`, `account_id`, `cloud_id`, `granted_scope`, `refresh_token`, `access_token` and
`expires_at` into the secret; you cannot set them. DuckDB writes a `PERSISTENT` secret to disk **unencrypted**.

`CALL jira_login('me')` opens a browser. `open_browser := false` returns the address in `url` at once, with the columns
between `site` and `url` empty; `redirect_url := '<the address the browser ended on>'` then finishes, in the same DuckDB process.
`granted_scope` is what the login may do on this site, and `stored_in` is `memory` or `local_file`. It does not run inside
`BEGIN`, nor with `enable_external_access = false`. See [connect](connect.md#sign-in-with-a-browser).

| Work | Scope |
|---|---|
| issues, projects, comments, worklogs, changelog, fields, JQL | `read:jira-work` |
| `users`, and who you are | `read:jira-user` |
| every change | `write:jira-work` |
| `boards`, `sprints` | scopes of Jira Software, such as `read:board-scope:jira-software` |

The scopes are from Atlassian's documentation; a real sign-in has confirmed them for some requests only (J-188 in
[assumptions](assumptions.md)).

## The rest of the REST API

`jira_request` reaches what has no table. It is not limited by `PROJECTS`. A read-only catalog sends `GET` and the `POST`s that only
read. One for [writing](#writing) also adds records and overwrites values of single ones, such as a `PUT` of an issue, a
comment or a version. Calls that could remove or replace whole records need `ALLOW_DELETE true`.
An answer that is not a success is an error with Jira's words, not a row. `jira_request` has no guard for service desks: a
comment sent this way can reach a customer.
A change goes out at once, once for each call: `ROLLBACK` does not take it back, and `jira_last_commit()` does not list it.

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

## Files of issues

The table `attachments` lists the files of issues. Their bytes come from `jira_attachment_content`, which is asked by
issue: one key or id, or a list of them. It has the columns of the table and `content`, a `BLOB`.

```sql
SELECT issue_key, filename, size FROM j.attachments WHERE project_key = 'SUP' AND filename = 'pressures.csv';
```

```text
┌───────────┬───────────────┬──────┐
│ issue_key │   filename    │ size │
├───────────┼───────────────┼──────┤
│ SUP-2     │ pressures.csv │ 51   │
└───────────┴───────────────┴──────┘
```

```sql
SELECT filename, mime_type, octet_length(content) AS bytes
FROM jira_attachment_content('j', 'SUP-2', filename := '*.XML');
```

```text
┌─────────────┬─────────────────┬───────┐
│  filename   │    mime_type    │ bytes │
├─────────────┼─────────────────┼───────┤
│ invoice.xml │ application/xml │ 141   │
└─────────────┴─────────────────┴───────┘
```

- `filename` is a glob (`*`, `?`, `[...]`) without regard to case, or the name as it is, such as `scan [1].pdf`.
- `ids` takes only these files. With `filename` too, both must hold. An id that no file of the issues has is an error.
- `[]` gives no row (DuckDB 1.5 needs `[]::VARCHAR[]` where it stands alone). A NULL is an error, never "no filter":
  `coalesce(..., [])` around a list where a lookup may find nothing.
- An issue that does not exist, or is outside `PROJECTS`, is an error. A moved issue answers to its old key. An issue that
  leaves `PROJECTS` while its files are downloaded gives fewer rows, without an error.

To find files, filter on `filename` (`filename ILIKE '%.xml'`), not on `mime_type`. That is what the uploader said, or NULL: an
XML file that this extension uploaded is `text/xml`, one from another program often `application/xml`.

The files that a query found, across issues, need one variable:

<!-- runs -->
```sql
SET VARIABLE f = (SELECT {'issues': coalesce(list(DISTINCT issue_key), []), 'ids': coalesce(list(id), [])}
                  FROM j.attachments WHERE project_key = 'SUP' AND filename ILIKE '%.pdf');
```

```sql
SELECT issue_key, filename FROM jira_attachment_content('j', getvariable('f').issues, ids := getvariable('f').ids);
```

```text
┌───────────┬────────────┐
│ issue_key │  filename  │
├───────────┼────────────┤
│ SUP-4     │ report.pdf │
└───────────┴────────────┘
```

Functions that take a path, such as `read_csv`, read a file that `COPY` wrote. `COPY ... (FORMAT blob)` writes all rows
into **one** file, and Jira allows several files with one name on an issue. So take one file by its id:

```sql
COPY (SELECT content FROM jira_attachment_content('j', 'SUP-2', ids := ['10001']))
TO 'pressures.csv' (FORMAT blob);
SELECT pump, bar FROM read_csv('pressures.csv') ORDER BY pump;
```

```text
┌───────┬─────┐
│ pump  │ bar │
├───────┼─────┤
│ P-100 │ 7.9 │
│ P-200 │ 8.4 │
│ P-300 │ 6.1 │
└───────┴─────┘
```

For many files, partition by `id`: each gets a folder of its own (`inbox/id=10001/data_0.blob`), and no name that a
stranger chose becomes a path. Keep a list of what the ids stand for:

<!-- runs -->
```sql
CREATE TABLE saved AS SELECT id, issue_key, filename FROM j.attachments WHERE issue_key IN ['SUP-2', 'SUP-5'];
COPY (SELECT id, content FROM jira_attachment_content('j', ['SUP-2', 'SUP-5']))
TO 'inbox' (FORMAT blob, PARTITION_BY (id), OVERWRITE_OR_IGNORE);
```

```sql
SELECT s.issue_key, s.filename, octet_length(f.content) AS bytes
FROM read_blob('inbox/**') f JOIN saved s ON s.id = regexp_extract(f.filename, 'id=(\d+)', 1)
ORDER BY s.id;
```

```text
┌───────────┬───────────────┬───────┐
│ issue_key │   filename    │ bytes │
├───────────┼───────────────┼───────┤
│ SUP-2     │ pressures.csv │ 51    │
│ SUP-2     │ invoice.xml   │ 141   │
│ SUP-5     │ log.txt       │ 10    │
│ SUP-5     │ log.txt       │ 11    │
└───────────┴───────────────┴───────┘
```

What it costs:

- `attachments` takes a request for each 100 issues that it looks at, as `comments` does. A filter on `issue_key`, `issue_id`,
  `project_key` or `created >=` makes them fewer.
- `jira_attachment_content` takes a request for each 100 issues given, and one for each file whose bytes are read. With
  `PROJECTS` one more for each file, to see that its issue is still in them.
- A file that a `WHERE` on another column leaves out is not asked for. Without `content` in the query, none is.
- Up to `jira_max_streams` files are downloaded at a time, fewer if `memory_limit` has no room for four times the largest
  file for each. What a query keeps of them is DuckDB's memory, as for any table.
- A file longer than `jira_max_attachment_bytes` is refused before anything is downloaded; the error says which `SET`
  would read it.
- The bytes are those that Jira has: nothing is converted or repaired.

## Writing

`READ_ONLY false` allows `INSERT` and `UPDATE`; deleting issues needs `ALLOW_DELETE true` too. `issues` takes all three, `comments`,
`worklogs` and `links` take `INSERT`, and so does `uploads`, for [files](#uploading-files).

<!-- runs -->
```sql
ATTACH 'acme.atlassian.net' AS w (TYPE jira, PROJECTS ['DEV'], READ_ONLY false);
BEGIN;
INSERT INTO w.issues (project, issue_type, summary) VALUES ({'key': 'DEV'}, {'name': 'Task'}, 'Order new seals');
UPDATE w.issues SET due_date = DATE '2026-03-31', status = {'name': 'In Progress'} WHERE key = 'DEV-4';
INSERT INTO w.comments (issue_key, body) VALUES ('DEV-4', 'Seals are on their way');
COMMIT;
```

`jira_last_commit()` says what became of each change:

```sql
SELECT seq, table_name, op, key, status, verification FROM jira_last_commit() ORDER BY seq;
```

```text
┌─────┬────────────┬────────────┬────────┬─────────┬──────────────┐
│ seq │ table_name │     op     │  key   │ status  │ verification │
├─────┼────────────┼────────────┼────────┼─────────┼──────────────┤
│ 1   │ issues     │ insert     │ DEV-40 │ applied │ matched      │
│ 2   │ issues     │ update     │ DEV-4  │ applied │ matched      │
│ 3   │ issues     │ transition │ DEV-4  │ applied │ matched      │
│ 4   │ comments   │ insert     │ DEV-4  │ applied │ matched      │
└─────┴────────────┴────────────┴────────┴─────────┴──────────────┘
```

| `status` | Meaning |
|---|---|
| `applied` | Jira has the change |
| `rejected` | Jira refused it, or the issue had changed and it was not sent; `error_message` says which |
| `skipped` | not sent, as the `COMMIT` stopped before it |
| `unknown` | the answer was lost and the change was not found within 30 seconds. Look into Jira before you run it again |

`verification` compares what Jira stored with what was sent: `matched`, `different` or `unverifiable`. `may_have_mailed` says whether Jira
may have sent mails: new issues, comments, new statuses, links, files and deletes have no silent way.

What is different from a database:

- **Nothing is sent before `COMMIT`**, and nothing after `ROLLBACK`. Without `BEGIN`, each statement is a `COMMIT` of its own. Your
  own `SELECT`s do not show changes that wait.
- **`COMMIT` is not all or nothing.** The changes go out one after the other, and Jira has no rollback. If `COMMIT` fails, the error
  counts what was applied, and that stays. No change is made twice.
- **The last one wins.** An `UPDATE` overwrites what somebody else wrote into the same field a moment before. Only a status, a rich text and a
  `DELETE` are checked again: if the issue is not as the statement read it, they are not sent.
- **After a statement that failed, the transaction is over.** DuckDB 2.0 lets a `COMMIT` then succeed, but it is a `ROLLBACK`: nothing is
  sent, and `jira_last_commit()` still shows the `COMMIT` before.
- **Ctrl-C during `COMMIT`** stops before the next change. What is under way is still looked for, and a second Ctrl-C ends that. DuckDB may
  only say `Interrupted!`; `jira_last_commit()` knows what was applied.
- **`EXPLAIN ANALYZE UPDATE` really sends the change**, as it runs the statement. So does `EXPLAIN ANALYZE` of an `INSERT` or
  `DELETE`. Plain `EXPLAIN` sends nothing.
- A new issue gets its key at `COMMIT`, so a comment or a sub-task for it needs a second transaction.
- `RETURNING`, `ON CONFLICT` and `MERGE` are not supported.

### Values

| Column | Written as |
|---|---|
| `project`, `parent` | `{'key': 'DEV'}` or `{'id': '10000'}`; an issue cannot be moved to another project |
| `issue_type`, `priority`, `resolution`, `status` | `{'name': 'High'}` or `{'id': '2'}` |
| `assignee`, `reporter` | `{'id': '<account id>'}` or `{'name': '...'}`: exactly one active user must have the name |
| `components`, `fix_versions` | `{'name': ['API', 'Firmware']}` |
| `sprint` | `{'id': ['2']}`: one id from `j.sprints` |
| `labels` | `['leak', 'kuehlung']` |

- Only the named columns are sent. `NULL` clears a field. A list is replaced as a whole, and `NULL` empties it.
- A new issue needs `project`, `issue_type` and `summary`. It starts in the first status of its workflow: an `INSERT` with a
  `status` is refused; `UPDATE` it after `COMMIT`.
- `DELETE` needs a `WHERE` (`WHERE true` if you mean every issue). **`UPDATE` does not:** without one it changes every
  issue in `PROJECTS`. Only a statement for more than `jira_max_write_rows` (1000) issues is refused. Run the `WHERE` as a
  `SELECT` first.
- Jira sets these itself, so they cannot be written: `id`, `key`, `created`, `updated`, `resolved`, `creator`, `subtasks`,
  `issue_links`, `attachment`, `votes`, `watches` and the time tracking.
- Text written to `description` replaces it. If the old one has formatting, lists or mentions, the `UPDATE` is refused
  unless you attach with `RICH_TEXT 'adf'` and write the document, or `SET jira_overwrite_formatting = true`.
- The extension never deletes sub-tasks by itself: name them in the same `DELETE`. The stories of a deleted epic stay,
  without a parent.
- Comments are refused in projects that are not software or business projects, such as service desks: a customer could
  see them.
- Both ends of a new link must be in `PROJECTS`.
- Jira does not see your local tables. With `UPDATE ... FROM` one, repeat the keys in the `WHERE`
  (`AND issues.key IN getvariable('keys')`), or every issue is read.
- A change takes about half a second; new issues go 50 to a request.

A status is changed by a transition of the issue's workflow. If none leads there in one step, or several do, the `UPDATE` fails and
lists them; choose one with `SET jira_transition = 'Close'`.

Every new issue, comment and worklog carries a hidden property `duckdb-jira` with the `commit_id` and `seq` of `jira_last_commit()`. With it, a
new issue whose outcome stayed `unknown` can be found later:

```sql
SELECT i->>'$.key' AS key, i->>'$.properties."duckdb-jira".row' AS seq
FROM (SELECT unnest(from_json(body->'$.issues', '["json"]')) AS i
      FROM jira_request('w', 'POST', '/rest/api/3/search/jql', body := '{
        "jql": "creator = currentUser() AND created >= \"-60m\" ORDER BY created DESC",
        "fields": ["summary"], "properties": ["duckdb-jira"], "maxResults": 100}'))
WHERE i->>'$.properties."duckdb-jira".commit' = (SELECT any_value(commit_id) FROM jira_last_commit());
```

```text
┌────────┬─────┐
│  key   │ seq │
├────────┼─────┤
│ DEV-40 │ 1   │
└────────┴─────┘
```

### Worklogs and links

They are insert only, as comments are:

<!-- runs -->
```sql
INSERT INTO w.worklogs (issue_key, time_spent_seconds, started, comment)
VALUES ('DEV-4', 5400, TIMESTAMPTZ '2026-01-12 09:00:00+01', 'On site');
INSERT INTO w.links (issue_key, relation, linked_issue_key) VALUES ('DEV-4', 'blocks', 'DEV-6');
```

A worklog needs the issue and `time_spent_seconds`; `started` and `comment` are optional. `relation` is the wording that
the table `links` shows, such as `blocks` or `is blocked by`.

### Uploading files

Each row that you insert into `uploads` is a new file for an issue. `content` takes text and bytes:

<!-- runs -->
```sql
BEGIN;
INSERT INTO w.uploads (issue_key, filename, content) VALUES
  ('DEV-4', 'RE-1.xml', '<Invoice>Größe 5</Invoice>'),
  ('DEV-4', 'seal.bin', '\x00\xFF'::BLOB);
COMMIT;
```

```sql
SELECT key, summary AS filename, status, verification FROM jira_last_commit() ORDER BY seq;
```

```text
┌───────┬──────────┬─────────┬──────────────┐
│  key  │ filename │ status  │ verification │
├───────┼──────────┼─────────┼──────────────┤
│ DEV-4 │ RE-1.xml │ applied │ matched      │
│ DEV-4 │ seal.bin │ applied │ matched      │
└───────┴──────────┴─────────┴──────────────┘
```

A report of a query as a CSV file: `COPY` writes it, `read_blob` reads it back.

<!-- runs -->
```sql
COPY (SELECT project.key AS project, status.category AS category, count(*) AS issues FROM j.issues GROUP BY ALL ORDER BY ALL)
TO 'open-issues.csv';
INSERT INTO w.uploads (issue_key, filename, content)
SELECT 'DEV-4', parse_filename(filename), content FROM read_blob('open-issues.csv');
```

An invoice from a function that returns text (`VARCHAR`) or bytes (`BLOB`), such as those of `erpl_edi`, goes in as it is:

<!-- not run: needs the extension erpl_edi and a table of yours -->
```sql
INSERT INTO w.uploads (issue_key, filename, content)
SELECT issue_key, number || '.xml', to_xrechnung(b) FROM billing b;
INSERT INTO w.uploads (issue_key, filename, content)
SELECT issue_key, number || '.pdf', to_zugferd_pdf(b) FROM billing b;
```

A `JSON` value is refused, as DuckDB would take it apart: cast it, `content::VARCHAR`.

Files from a folder. `parse_filename` takes the folders off, as Jira would write `_` for each `/`:

<!-- not run: needs files of yours -->
```sql
INSERT INTO w.uploads (issue_key, filename, content)
SELECT 'DEV-4', parse_filename(filename), content FROM read_blob('out/*.edi');
```

Jira keeps two files with the same name. To run a batch again after a `COMMIT` that failed in part, leave out what is
there. Say `outbox` is your table of what should be attached; `RE-1.xml` is on `DEV-4` already:

<!-- runs -->
```sql
CREATE TABLE outbox AS SELECT * FROM (VALUES
  ('dev-4', 'RE-1.xml', '<Invoice>1</Invoice>'),
  ('DEV-4', 'RE-2.xml', '<Invoice>2</Invoice>')) t(issue_key, filename, xml);
SET VARIABLE keys = (SELECT list(DISTINCT upper(issue_key)) FROM outbox);
INSERT INTO w.uploads (issue_key, filename, content)
SELECT o.issue_key, o.filename, o.xml
FROM outbox o ANTI JOIN (FROM w.attachments WHERE issue_key IN getvariable('keys')) a
ON a.issue_key = upper(o.issue_key) AND a.filename = o.filename;
```

```sql
SELECT key, summary AS filename, status FROM jira_last_commit();
```

```text
┌───────┬──────────┬─────────┐
│  key  │ filename │ status  │
├───────┼──────────┼─────────┤
│ DEV-4 │ RE-2.xml │ applied │
└───────┴──────────┴─────────┘
```

`uploads` takes a key in lower case, `attachments.issue_key` holds it as Jira writes it: hence `upper`. The `WHERE` reads the
lists of these issues only. A file with the same name but new content is left out, too.

An issue that was moved to another project has a new key. `uploads` still takes the old one, but the join does not find
it, and the file would be attached twice. Where that can happen, look up the ids once, keep them in the table, and use
`issue_id`:

<!-- runs -->
```sql
ALTER TABLE outbox ADD COLUMN issue_id VARCHAR;
UPDATE outbox SET issue_id = i.id FROM (SELECT id, key FROM w.issues WHERE key IN getvariable('keys')) i
WHERE i.key = upper(outbox.issue_key);
SET VARIABLE ids = (SELECT list(DISTINCT issue_id) FROM outbox);
INSERT INTO w.uploads (issue_id, filename, content)
SELECT o.issue_id, o.filename, o.xml
FROM outbox o ANTI JOIN (FROM w.attachments WHERE issue_id IN getvariable('ids')) a
ON a.issue_id = o.issue_id AND a.filename = o.filename;
```

Jira's search is behind its data: an issue created seconds ago by somebody else may be missing from `attachments` of a
project or of the whole site, and its files with it. A filter on `issue_key` or `issue_id` asks for the issues by name.

- **Text is sent as UTF-8, bytes as they are.** But where your query puts both into one column itself, with `UNION ALL` or `CASE`,
  DuckDB makes bytes of the text first: it refuses `ü` and turns the four characters `\x41` into `A`. Write `encode(text)` there.
- `mime_type` can be left out. Then the extension decides by the end of the name: `.xml` is `text/xml`, `.csv` `text/csv`, `.txt`
  `text/plain`, `.html` `text/html`, `.json` `application/json`, `.pdf` `application/pdf`, `.zip` `application/zip`, `.png`
  `image/png`, `.jpg` and `.jpeg` `image/jpeg`, `.xlsx` and `.docx` the types of Office. Else it is `text/plain` for text and
  `application/octet-stream` for bytes.
- A name that Jira would change is refused, and so is a file that is larger than the site allows.
- If Jira refuses a file, the later files for that issue are `skipped`; those for other issues are sent.
- One transaction holds 256 MB, in memory; one file may have all of it. Upload larger batches in several transactions.
- Files are refused in projects that are not software or business projects, as comments are: a customer could see them.
- If the answer to an upload is lost, the file counts as `applied` if exactly one new file of your login has its name, size and
  bytes; else the status is `unknown`. It is never sent twice. Another program with the same login that attached the same file
  at that moment cannot be told apart.
- Ctrl-C waits for the file that is on its way. On a slow line that takes as long as the file does.
- `COPY FROM DATABASE` and `EXPORT DATABASE` see `uploads` as an empty table.
- `uploads` cannot be read: the files are in `attachments`. The extension deletes no files. `jira_request` can, in a catalog with
  `ALLOW_DELETE`.

## Values that do not fit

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
| `jira_max_attachment_bytes` | `67108864` | `jira_attachment_content` refuses a longer file before it asks for it; 1 to 4294967295 |
| `jira_max_retries` | `5` | how often a request is repeated after 429, 502, 503, 504 or a lost connection |
| `jira_max_retry_wait` | `120` | seconds a request waits at most when Jira asks for a pause |
| `jira_metadata_ttl` | `3600` | seconds before fields and your profile are read again |
| `jira_login_timeout` | `300` | seconds `jira_login` waits for the browser, or for the pasted address; at least 1 |
| `jira_login_browser_command` | `''` | a program that gets the address as its only argument, instead of the default browser; an absolute path, `SET GLOBAL` only, not on Windows |
| `jira_ca_cert_file` | `''` | CA bundle for TLS; empty: `SSL_CERT_FILE`, else the system's store |
| `jira_allow_insecure_loopback` | `false` | allow `http://` on this computer, for a mock |
| `jira_telemetry_enabled` | `true` | events are sent only at `LOAD`, before this can be set; see [Telemetry](../README.md#telemetry) |

For [writing](#writing):

<!-- check: settings -->
| Setting | Default | Meaning |
|---|---|---|
| `jira_max_write_rows` | `1000` | changes in one transaction at most; a new status counts as a change of its own |
| `jira_max_delete_rows` | `100` | deleted issues in one transaction at most |
| `jira_notify_users` | `false` | `true`: edits and worklogs send Jira's usual mails; `false`: Jira is asked not to, if you may administer the project |
| `jira_transition` | `''` | name or id of the transition to take where several lead to the new status |
| `jira_overwrite_formatting` | `false` | `true`: plain text may replace a text with lists, links or mentions, which are lost |
| `jira_strict_writes` | `false` | `true`: `COMMIT` fails if Jira stored something else than was sent; the change stays |

For `jira_ca_cert_file`, see [proxies and certificates](connect.md#proxies-and-certificates).

## Logging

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

With `enable_external_access = false` no request is sent to Jira; see the last example on the
[errors](errors.md) page.

## Limits

- **You see what your Jira user sees.** Hidden projects, issues and fields are missing without a word: Jira does not
  say that it left something out. A hidden value of one issue reads as NULL.
- **A scan is not a snapshot.** An issue is read after it was listed. One that changes during the scan can appear in its
  old or new state, or not at all if it came to match the filter only then.
- `count(*)` without a filter counts the ids of Jira's search. An issue deleted or moved just now can still be counted,
  mostly for seconds, rarely for minutes.
- Comments, worklogs, attachments and links cost requests for each 100 issues; a site with 100,000 issues needs at least 1000 of them.
- The history of changes costs requests for each 1000 issues, and one more if you read `issue_key` or `project_key`.
- `SELECT *` costs more than naming columns. With rich text the requests are smaller, and with `attachment`, or more than
  100 fields, Jira gives 100 issues per request instead of 1000.
- `LIMIT` without `ORDER BY` stops early. `ORDER BY ... LIMIT` reads every matching issue; see `jira_query` above.
- Jira limits how fast a user may ask. The extension waits and repeats as Jira asks, up to `jira_max_retry_wait`.
