# Design: the DuckDB layer of `jira`

Status: proposed 2026-12-23. No extension code yet. The stories in `test/sql/stories/` are the first red tests.

The extension resembles `duckdb-servicenow`: same names, same order of steps, same guard rails. This document says what is the
same in one line and spends its words on what Jira forces to be different. Facts marked J-x are in
[assumptions.md](../assumptions.md). Facts marked *(doc)* are from Atlassian's public documents and not measured; M-x is the
measurement in [§13](#13-measurements-still-needed) that a decision waits for.

## 1. In short

- One catalog with ten fixed tables. `issues` has a column per field; custom fields are named by their label.
- A scan lists ids with a search and then reads the issues with `issue/bulkfetch` in parallel. Every filter is checked again by DuckDB.
- Jira answers many mistakes with an empty result. So an unknown login, field or project is looked for actively and is an error.
- Writes are staged and sent at COMMIT, one row per change in `jira_last_commit()`. A lost create is never repeated.
- `jira_sync` mirrors by `updated` and finds deletes by comparing ids, because Jira has no feed of deletes for normal users.

## 2. SQL surface

```sql
CREATE SECRET acme (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'bot@example.com', API_TOKEN getenv('JIRA_TOKEN'));
ATTACH 'acme.atlassian.net' AS j (TYPE jira);
SELECT key, summary, assignee.name FROM j.issues WHERE project.key = 'SUP' AND status.category <> 'done';
```

### Secrets

| Provider | Options | Sent to |
|---|---|---|
| `api_token` (default) | `SITE`, `EMAIL`, `API_TOKEN` | the site, Basic |
| `service_account` | `SITE`, `API_TOKEN` | gateway, Bearer *(doc, M-13)* |
| `oauth_client_credentials` | `SITE`, `CLIENT_ID`, `CLIENT_SECRET`, `OAUTH_SCOPE` | gateway, Bearer; the service account's other credential *(doc)* |
| `oauth_authorization_code` | `SITE`, `CLIENT_ID`, `CLIENT_SECRET`, `REDIRECT_URI` (`http://localhost:65000/`), `OAUTH_SCOPE` | gateway, Bearer; then `CALL jira_login('acme')` |
| `personal_access_token` | `SITE`, `ACCESS_TOKEN` | Data Center, Bearer, REST v2 |

- `SITE` takes `acme`, a host or an `https` URL; Data Center may have a path (`https://jira.example.com/jira`). ServiceNow says
  `INSTANCE`, Atlassian says site. *Rejected:* `INSTANCE` for symmetry, a word no Jira user knows.
- The gateway is `https://api.atlassian.com/ex/jira/<cloud id>`. The cloud id of a service account comes from the site's public
  `/_edge/tenant_info`; for a browser login from `accessible-resources`, where the entry's `url` must equal `SITE`. *Rejected:*
  asking the user for a cloud id.
- Browser login: Atlassian requires a client secret and JSON token requests, and refresh tokens rotate *(doc)*:
  `Provider{format=JSON, client_authentication=BODY, refresh_tokens_rotate=true}` with `audience` and `prompt=consent`. PKCE is not
  mentioned; it is sent if M-14 shows that it does no harm. Default `OAUTH_SCOPE`: `read:jira-work read:jira-user`; writing needs
  `write:jira-work`, boards and sprints need Jira Software scopes. `offline_access` is always added.
- An option of another provider is an error. There is no option called `SCOPE`. A secret's DuckDB scope is its site's host.

### ATTACH

| Option | Default | |
|---|---|---|
| `SECRET` | found by host | as ServiceNow; several matches are an error that names them |
| `READ_ONLY` | `true` | |
| `ALLOW_DELETE` | `false` | needs `READ_ONLY false` |
| `PROJECTS ['DEV', 'SUP']` | all | restricts every table and every write to these projects; an unknown key is an error |
| `RICH_TEXT` | `'text'` | `'adf'`: rich text columns are JSON documents, for reading and writing |

`PROJECTS` keeps scans small and tests safe. It is a filter, not a right: `jira_request` is not bound by it. ServiceNow's `INCLUDE`
(which tables to list) has no use with ten tables. *Rejected:* one table per project or per issue type (decided with the user), and
one schema per project, because an issue can move.

ATTACH sends `/myself` and `/field`. The first proves the login and gives the user's time zone. So a wrong token fails here (J-13).

### Tables

`id`s are VARCHAR everywhere, as Jira writes them, so joins need no casts. *Rejected:* BIGINT, smaller but wrong for comparing with `->>`.

| Table | Columns | Written |
|---|---|---|
| `issues` | §3 | insert, update, delete |
| `comments` | `id, issue_id, issue_key, project_key, author, update_author, body, created, updated, visibility` | insert |
| `worklogs` | `id, issue_id, issue_key, project_key, author, update_author, comment, started, time_spent_seconds, created, updated` | insert |
| `changelog` | `id, issue_id, issue_key, project_key, author, created, field_id, field, from_id, from_text, to_id, to_text` (one row per changed field) | – |
| `projects` | `id, key, name, type, style, lead, archived` | – |
| `users` | `id, name, email, active, type, time_zone` | – |
| `versions` | `id, project_key, name, description, released, archived, start_date, release_date` | – |
| `components` | `id, project_key, name, description, lead` | – |
| `boards` | `id, name, type, project_key` | – |
| `sprints` | `id, board_id, name, state, goal, start_date, end_date, complete_date` | – |

Everything else is `jira_request`. CREATE, ALTER and DROP are refused with ServiceNow's advice to use a local table.

### Functions and settings

| Function | Same as in ServiceNow, except |
|---|---|
| `jira_ping(secret)` | `site, deployment, http_status, ok, user_name, time_zone, latency_ms` |
| `jira_describe(catalog, table)` | `column_name, label, field_id, jira_type, duckdb_type, custom, filterable` |
| `jira_refresh_metadata(catalog)` | fields are one list, so there is no table argument |
| `jira_query(catalog, jql)` | columns of `issues`; the JQL's `ORDER BY` is kept |
| `jira_approximate_count(catalog, jql)` | replaces `servicenow_aggregate`: Jira has only an estimated count |
| `jira_request(catalog, method, path, body, params)` | paths under `/rest/`; the POSTs that only read (`search/jql`, `bulkfetch`, `jql/parse`, `*/list`, `approximate-count`) work read-only; `/bulk/issues/delete` needs `ALLOW_DELETE` |
| `jira_last_commit()`, `jira_sync(...)` | §8, §9 |
| `jira_adf_text(json)` | the counterpart of `servicenow_html_text` |
| `jira_login`, `jira_conversion_failures`, `jira_version` | nothing |

| Setting | Default | |
|---|---|---|
| `jira_pushdown` | `true` | |
| `jira_max_streams` | `4` (1 to 16) | requests at a time in a scan |
| `jira_max_retries`, `jira_max_retry_wait` | `5`, `120` s | a longer `Retry-After` fails at once (§10) |
| `jira_metadata_ttl` | `3600` s | |
| `jira_max_write_rows`, `jira_max_delete_rows` | `1000`, `100` | lower than ServiceNow's: 50 creates take 16 to 23 s, deletes are final |
| `jira_notify_users`, `jira_notify_limit` | `NULL`, `50` | §8 |
| `jira_overwrite_formatting` | `false` | §8 |
| `jira_strict_writes`, `jira_ca_cert_file`, `jira_login_timeout`, `jira_login_browser_command`, `jira_telemetry_enabled`, `jira_allow_insecure_loopback` | as ServiceNow | |

Left out of ServiceNow's list: page size, partition threshold, batch size (Jira's limits are fixed), aggregate pushdown.

## 3. Columns of `issues`

Order: `id`, `key`, the system fields in a fixed order, then custom fields by field number, so new ones come last.

| Kind | Type | Example |
|---|---|---|
| status | `STRUCT(id, name, category)` | `status.category` is `new`, `indeterminate` or `done` in every language |
| priority, type, resolution, select list | `STRUCT(id, name)` | `priority.name = 'High'` |
| project | `STRUCT(id, key, name)` | |
| parent | `STRUCT(id, key)` | hierarchy: `epic.id = story.parent.id`; the depth is in `issue_type` |
| user | `STRUCT(id, name)` | `id` is the account id; e-mail addresses are in `users`, if the profile shows them |
| labels | `VARCHAR[]` | `'leak' IN labels` |
| versions, components, multi-select, users | `STRUCT(id VARCHAR[], name VARCHAR[])` | `'API' IN components.name` |
| sprint | `STRUCT(id VARCHAR[], name VARCHAR[], state VARCHAR[])` | every sprint the issue was in; `'active' IN sprint.state` |
| rich text | `VARCHAR`, or `JSON` with `RICH_TEXT 'adf'` | |
| number, date, time | `DOUBLE`, `DATE`, `TIMESTAMPTZ` | |
| anything else | `JSON` | |

- **Struct members are Jira's own words** (`id`, `key`, `name`), not ServiceNow's `value`/`display`: `project` has three, and `value` would be
  the id for one kind and a text for another. The struct of lists is ServiceNow's shape. *Rejected:* a list of structs, which needs a
  lambda for each filter.
- **Empty:** a single value is NULL. A list is never NULL but empty, because `NOT ('x' IN NULL)` would drop the row.
- **Colliding labels:** all of them get their number (`severity_10035`, `severity_10036`), as `BuildColumns` does. If a second "Severity" is
  created later, the query with `severity` fails and DuckDB names the candidates. *Rejected:* the first field keeps the name; the
  same query would mean another field on another site.
- **Changing labels:** `customfield_10035` also works as a name, as a virtual column that `SELECT *` does not show. Scripts that must
  survive a rename use it. Spike S-1 checks virtual columns on both DuckDB lines; if they fail, `jira_describe` is the answer.
- **Hidden fields** are missing in `/field`, so they are no column. A value that is hidden in one issue reads as NULL.
- **What `SELECT *` costs:** up to 100 named simple fields: 1000 issues per request. With more fields, or with `attachment`, the limit
  is 100 (J-24): ten times the requests. A scan asks only for the columns the query uses.

## 4. Filters

Every filter is sent as a safe superset or not at all. None is exact, because Jira's filters lag behind its values (J-34).

| Filter | Sent as | DuckDB again |
|---|---|---|
| `key` or `id` with `=`, `IN` | no search: `bulkfetch` of these issues, which does not lag | yes |
| `project.key`, `.name` of status, type, priority, resolution, option; user `.id`; `parent.key`, `parent.id`; `=`, `IN` | `clause = "x"`, `IN (...)` | yes |
| `status.category` with `=`, `IN`, `<>` | `statusCategory IN (ids)`; `<>` becomes the other ids, as a status always has a category (M-3) | yes |
| `'x' IN labels`, `'x' IN components.name` (versions, multi-select) | `labels = "x"` | yes |
| `'12' IN sprint.id` | `sprint = 12` (M-16) | yes |
| times with `=`, `<`, `<=`, `>`, `>=`, `BETWEEN` | whole minutes, widened by the user's UTC offsets | yes |
| dates, the same | widened by a day | yes |
| numbers, the same and `IN` | widened to whole numbers | yes |
| `IS NOT NULL` on single values | `IS NOT EMPTY` | yes |
| `AND`; `OR` if every part can be sent | the same | yes |
| `resolution IS NULL` | `IS EMPTY`, only after M-4 | yes |
| `<>`, `NOT IN`, other `IS NULL`, text and `LIKE`, project, sprint and user names, ranges of `id` or `key`, functions, casts | not sent | alone |

- **What a pushed filter can miss:** an issue changed seconds ago (minutes after bulk changes, *doc*). `SET jira_pushdown = false` avoids it
  for changed issues; a new issue can still be missing for a moment. This is said in the README. After its own writes the extension corrects it (§8).
- **A value that Jira does not know** finds nothing and is harmless in `IN` and `OR` (J-6, J-7). One case would lose rows: the name an
  issue shows is a translation that JQL does not know. So terms with names or custom fields go once through
  `/jql/parse?validation=strict`, and the verdict is kept for `jira_metadata_ttl`. Unknown field: reload the fields, do not send the
  term. Unknown value that is in the site's own list of statuses, types or priorities: do not send it. Other unknown values: send, the
  answer is empty. *Rejected:* an error for an unknown value; in SQL that is an empty result.
- **An empty first page is not believed** until the login is confirmed: `X-Seraph-LoginReason` on any answer is an error, and an empty
  answer without proof of the user asks `/myself` once (at most once a minute; M-12 may make it free).
- **Order:** the extension always adds `ORDER BY key ASC` to its own searches: keys do not change while the scan runs, and Jira's
  default is newest first. `ORDER BY id` is the same order (J-4), never the order of the ids. DuckDB sorts.
- **`LIMIT n`** is a hint, as DuckDB checks the rows again: up to 100 rows are read by plain search and the scan stops when DuckDB does.
- **Top-N is not sent.** The filter is not exact and `updated` lags. `jira_query('j', 'project = SUP ORDER BY updated DESC') LIMIT 10` does it in one request.
- **`count(*)`** counts listed ids without reading issues; with a filter it reads the filtered columns. `jira_approximate_count` is never
  used for it. A deleted issue can be counted for a few seconds.
- **`jira_query`** sends the user's text after a strict `/jql/parse`: every problem is an error, unknown values included. `WHERE` on the
  result is added as `(user's JQL) AND ...`.
- `EXPLAIN` shows the JQL, the fields and how the issues are read; it sends nothing.

## 5. Reading issues

| Way | When | Requests |
|---|---|---|
| **A** `bulkfetch` directly | filter on `id` or `key` | one per 1000 (100) issues |
| **B** plain search with fields | `LIMIT` up to 100 without a sort | one per 100 issues, one after another |
| **C** ids first, then `bulkfetch` | everything else | one per 5000 ids (200 seen, M-2), then one per 1000 (100) issues, `jira_max_streams` at a time |

C is a `RangeListing`: `Accept` cuts each page of ids into blocks, and each block is a `PageSource` with one request. *Rejected:* windows of
`created` (bounds to guess, minutes with over 100 issues) and following tokens only (nothing in parallel).

- **Blocks:** 1000 issues with up to 100 simple fields, else 100. With rich text or JSON columns the first blocks hold 200; later ones
  aim at 8 MB by the size seen. A block that is too large or too slow is halved (`SMALLER_PAGE`). Search and `bulkfetch` are POSTs that only read, so they
  are marked `Repeat::SAFE`; the library's default for POST would not repeat them.
- **Small results** need two requests. If a token can go on with other `fields` (M-1), the first page brings 100 whole issues and
  the listing continues from its token: one request for up to 100 issues. This needs a small addition to `PagedScan`: a range that
  starts with rows at hand. It comes with the performance slice.
- **Memory:** pages count in `PagedScan`. In addition the listing keeps a compressed bitmap of the ids it has seen: about 8 KB per 65,000
  neighbouring ids. The number of rows does not otherwise matter.
- **No row twice:** an id that is listed again is skipped. A block must bring only ids that were asked for, each once; anything else is an error.
- **No row lost:** `TokenPageCursor` stops with an error on a repeated token, a repeated page or a missing token. Ids that a block does not bring are
  deleted, moved out of sight or archived meanwhile. They are counted in `EXPLAIN ANALYZE`. If a whole block is missing, the login is checked again.
- **Not a snapshot:** an issue is read later than it is listed. The filter is checked on the values read, so an answer never shows a
  row that contradicts its own filter. An issue that changes during the scan can appear in its old or new state, or not at all if it
  entered the filter meanwhile.
- **`jira_query` with `ORDER BY`** puts each block back into the listed order (`bulkfetch` sorts by id) and hands blocks out in order.

## 6. Child tables

No endpoint lists the comments of a site, so a child scan first lists issues as in §5, then asks per block.

| Table | Per block | Then |
|---|---|---|
| `comments`, `worklogs` | `bulkfetch` of 100 issues with the field `comment` or `worklog` | `/issue/<id>/comment` or `/worklog` only where `total` says that some are missing (more than 20 worklogs; M-8) |
| `changelog` | `changelog/bulkfetch` of 1000 issues, page tokens; `field_id` with `=`, `IN` up to 10 is sent as `fieldIds` | – |

- Filters on `issue_id`, `issue_key` and `project_key` choose the issues. `created >= t`, `updated >= t` become `updated >= t` of the issue,
  if a comment, a worklog and a change always move it (M-9); until then they are not sent.
- A join is not sent. The recipe is as in ServiceNow: `SET VARIABLE ids = (SELECT list(id) ...)`, `WHERE issue_id IN getvariable('ids')`.
- The two shapes of the changelog (J-22) have two readers. Only the bulk one is used on Cloud.
- *Rejected:* `/worklog/updated` for queries: it covers the whole site, leaves out the last minute, and is not bound to the projects the
  user may browse *(doc)*. *Rejected:* a limit on fan-out for reads: 100,000 issues are 1000 requests for comments, 100 for changes, and `EXPLAIN` says so.

| Table | Requests |
|---|---|
| `boards` | pages of 50 |
| `sprints` | boards, then one or more pages per board, in parallel; `board_id =` asks one board. `board_id` is the board a sprint was made on; a sprint shown on several boards is one row. Boards without sprints (kanban) are skipped, not an error |
| `versions`, `components` | per project, in parallel; `project_key =`, `IN` ask only these |
| `projects`, `users` | pages by `startAt`, repeated ids dropped. `users` needs the right to browse users |

## 7. Limits of what the user sees

Hidden issues and fields are missing without a word (J-27). The extension cannot tell hidden from absent, so it says so in the
README, and names the cases it can see: an unknown project in `PROJECTS`, a hidden field in JQL, a whole block that is missing, a 403.

## 8. Writes

As in ServiceNow: sinks stage per statement, COMMIT flushes in statement order, one request at a time; ROLLBACK sends nothing; a
transaction does not see its own changes; `MERGE`, `ON CONFLICT`, `RETURNING`, `DELETE` without `WHERE` and changing one record twice in a statement are
refused. Only named columns are sent; NULL clears. What differs:

| Change | Request | Notes |
|---|---|---|
| insert issues | `issue/bulk`, up to 50, time-out 180 s | one statement's rows in order, so the keys have that order |
| update | `PUT /issue/<id>?returnIssue=true` *(doc, M-7)* | the returned issue is the `verification`; without M-7 it is read by `bulkfetch` |
| update of `status` | `POST /issue/<id>/transitions` | a change of its own in the log (`op` = `transition`), after the other columns of the same row |
| delete | `DELETE /issue/<id>` | sub-tasks of the same statement first; an issue with other sub-tasks is rejected by Jira |
| insert comments, worklogs | one request each | |

*Rejected:* Jira's bulk edit, bulk transition and bulk delete: they need the global right "bulk change", run in the background, take one value for
all issues, and do not say which issue failed for what reason. *Rejected:* parallel PUTs; ServiceNow's maintainers chose
statement order, and the measurement belongs into the performance slice.

**A new issue has no id before COMMIT**, so nothing in the same transaction can point to it. An epic and its stories are two
transactions. *Rejected:* placeholder keys, a second kind of reference to learn and to get wrong.

**Names.** `{'name': 'High'}` or `{'id': '2'}`. Jira resolves types, priorities, options, versions and components itself. A user's name is looked up while
staging and must match exactly one active user.

**Transitions.** While staging, the transitions of each issue are read (at COMMIT for an issue whose status was staged before).
- Already there: nothing is sent; `applied`.
- One transition leads there: it is used. Columns set in the same statement that are on its screen (such as `resolution`) go with it.
- None: an error that lists the statuses that can be reached. No path over several steps is taken: each step has its own rules and mails.
- Several, or a required field is missing: an error with the names and ids of the transitions and the `jira_request` that chooses one.
- `status` in an INSERT is refused: a new issue starts where its workflow starts.

**Rich text.** Writing text over a document with lists, links or mentions would delete them. While staging, the present document is
read; if it is more than plain paragraphs, the UPDATE is refused, unless `jira_overwrite_formatting` is on. `RICH_TEXT 'adf'` writes documents.

**Mails.** Jira mails watchers about each change. Only edits and worklogs can be sent without (`notifyUsers=false`), and only by administrators of
the project; for others Jira "ignores the request" *(doc, M-6)*.
- `NULL` (default): Jira's normal behaviour, up to `jira_notify_limit` (50) issues per COMMIT. A larger COMMIT is refused before anything
  is sent, and the user must choose.
- `true`: no limit. `false`: `notifyUsers=false`; a COMMIT with creates, comments, transitions or deletes is refused, because Jira would mail anyway.
- *Rejected:* `false` as default. It fails, or is silently ignored, for everyone who is not an administrator.

**Outcomes.** `applied`, `rejected`, `skipped`, `unknown`, and the COMMIT texts of ServiceNow (`writes.md` §5.4) with Jira's name. An error for
one element of a bulk create belongs to its row; the others stay. A field that cannot be set hides further errors of that row (J-25).

**After a lost answer:**

| Lost | Sent again | Settled by |
|---|---|---|
| any request answered 429 | yes, it did not run | |
| create | never | each create carries an issue property `duckdb-jira` with a random commit id and the row number. Issues created since then by the user are searched with this property for up to 30 s: found is `applied`, not found stays `unknown` (search lags). Needs M-5 |
| update, transition | no | reading the issue: it has the values or the status sent: `applied`; else `unknown` |
| delete | no | reading the issue: gone is `applied` |
| comment, worklog | no | reading the issue's own: same author, text and time: `applied`; else `unknown` |

After a lost answer the flush stops; what follows is `skipped`. *Rejected:* recognising a create by its summary, which is not unique.

**Reading your own writes.** The catalog remembers the ids it changed for 10 minutes. A scan (way C) adds them to its listing, and DuckDB's
filter decides; `bulkfetch` leaves out the deleted ones. That works for any number of issues. While ids are remembered, way B is not used,
and `count(*)` asks `bulkfetch` which of them exist. Where DuckDB cannot check, in
`jira_query`, the newest 50 go into `reconcileIssues`, the same on every page (J-17, J-19); with more, the README says that a query can be behind.
*Rejected:* `reconcileIssues` everywhere (50 is one batch) and waiting until the search has caught up (it can step back, J-34).

**`jira_last_commit()`**: `seq, site, table_name, op, id, key, summary, status, verification, http_status, error_message, error_detail`. `seq`
counts rows from 1 in the order they were staged, so a source table can be joined back to the new keys.

## 9. `jira_sync`

`CALL jira_sync('j', 'issues', target := 'lake.main.issues', query := 'project = SUP', fields := ['summary', 'status'])`: ServiceNow's design
(`mirror-governed-writes.md` §1: claim, one transaction, binding to site, user, query and fields, state in `_jira.sync_state` and
`_jira.sync_runs`, guard of max(5 %, 100) removals, `full := true`), with these differences:

- **Changes:** `updated >= watermark - overlap` (one hour). JQL compares whole minutes in the time zone of the Jira user, so the bound is widened as
  every time filter (§4). The hour covers the lag of the search and a clock change. The watermark is the largest `updated` read, never later than the site's clock (`Date`).
- **Bound by field id:** the state keeps the field of each column. A renamed label does not rename the mirror's column.
- **Deletes:** no feed exists for normal users (the audit API is deprecated and for administrators). Every run lists all ids of the query; that is cheap (§5).
  `reconcile_every := INTERVAL 7 DAY` makes it rarer, `deletes := 'none'` turns it off.
  An id that is missing is asked for by `bulkfetch`, which does not lag: not there, it was deleted or hidden and is removed (`deleted`);
  there, it is checked against the query once more: it left (`left_query`) or the search was behind (kept).
- **Moved issues** keep their id and get a new key and project; the mirror's key is `id`. One that moved out of the query leaves the mirror.
- **What does not move `updated`** stays old in the mirror: a renamed status, sprint, version or user, and what else M-9 shows.
  `full := true` refreshes it; the README says so.
- `id`, `key` and `updated` are always mirrored, also if `fields` does not name them.
- **Child tables:** for each changed issue all its rows are replaced. Rows of removed issues go too.

## 10. Limits and permissions

- **Governor:** the library's, per site. Jira has no published limit on parallel requests but 100 POSTs a second and endpoint *(doc)*, so 4 streams are modest.
- **429:** wait for `Retry-After` and halve the streams. `jira-per-issue-on-write` does not halve, it only waits.
- **Hourly quota** (`jira-quota-*`): applies to OAuth apps, not to API tokens *(doc)*; one point per issue read. `Retry-After` can be most of an hour. The library cuts a longer
  one to 60 s and tries again, which is wrong here: `Policy::give_up` ends the request if the wait is longer than `jira_max_retry_wait`, and the error names the time.
- Never provoked on a real site (J-26).

## 11. Security

External access: `RequireExternalAccess` before every request, also of catalogs attached earlier. Redacted in errors, logs, `EXPLAIN` and
`duckdb_secrets()`: API and access tokens, client secrets, OAuth codes and tokens, the Basic header in base64. Page tokens (they hold the
JQL in base64) and request bodies are never logged. E-mail addresses do not appear in errors.

| Threat | Rule | Test |
|---|---|---|
| credentials reach another host (redirect, page link, `self` URL) | `Authenticator` bound to one origin; no redirects; `self` and `nextPage` are never followed | mock redirects; second mock sees no login |
| a secret replaced by one for another site | ATTACH checks site, kind and login again | mock SQL |
| `accessible-resources` offers another site | its `url` must equal `SITE` | two sites in the mock |
| a cloud id that is no id | UUID only, before it enters a path | Catch2 |
| plain `http`, or TLS checks off | refused; loopback only with `jira_allow_insecure_loopback`; no switch for TLS | offline SQL |
| JQL injection by a value, or by `jira_query` text closing the parenthesis around it | `QuoteJql`, `SplitJql`; ids and keys are checked by pattern | property tests, contract test |
| path or header injection (`jira_request`, ids in paths) | `/rest/` only; no `..`, `//`, encoded slashes, control characters | fuzz, mock request log |
| a write or a delete by a reading catalog, also through `jira_request` | list of POSTs that read; `ALLOW_DELETE` for DELETE and bulk delete | mock SQL per path |
| an anonymous answer taken for data | login proof at ATTACH and on empty answers | fault: the token is revoked in mid-scan |
| tokens shared between users | state per login identity | two users of one app |
| the refresh token is lost or used twice | the library's rules; write-back after the statement | two processes, dropped answer |
| huge or endless answers, deep JSON | 64 MB per answer, also after gzip; depth limit in ADF; cursor rejects loops | faults, fuzz |
| sandbox bypassed | see above | `enable_external_access = false` for each function |
| text in issues that gives orders to an assistant | it is data; skills say so; `jira_adf_text` runs nothing | skill check |
| real names or content in the public repository | `check_no_credentials.sh`; observations hold only numbers and booleans | CI |

## 12. Error texts

DuckDB adds its prefix (`Binder Error: `, `Failed to commit: `). `<...>` is filled in. Texts never contain "HTTP": DuckDB's test runner would skip the file.

| # | Mistake | Text |
|---|---|---|
| 1 | no token | `jira: API_TOKEN is required for provider api_token (create one in your Atlassian account under Security, API tokens)` |
| 2 | no site | `jira: SITE is required, for example SITE 'acme.atlassian.net'` |
| 3 | `ATTACH ''` without a secret | `ATTACH needs the site or a secret: ATTACH 'acme.atlassian.net' AS j (TYPE jira), with a secret for it: CREATE SECRET (TYPE jira, SITE 'acme.atlassian.net', EMAIL '...', API_TOKEN '...')` |
| 4 | wrong or expired token | `Jira 401 on GET /rest/api/3/myself: Client must be authenticated to access this resource. The site rejected the login of secret 'j'. Check its EMAIL and API_TOKEN; a token can be expired or revoked` |
| 5 | unknown or hidden project | `ATTACH: project 'SUPP' does not exist, or secret 'j' may not see it. Projects it can see: DEV, HR, SUP` |
| 6 | typo in JQL | `jira_query: Jira cannot read this JQL: Field 'prority' does not exist or you do not have permission to view it. Did you mean 'priority'? A search would find nothing, without an error` |
| 7 | writing to a read-only ATTACH | `'j' is attached read-only. To change issues, attach the site once more for writing: ATTACH '<site>' AS j_write (TYPE jira, SECRET j, READ_ONLY false)` |
| 8 | deleting without the option | `'jw' does not allow deletes. To delete issues, attach the site once more: ATTACH '<site>' AS jw_delete (TYPE jira, SECRET j, READ_ONLY false, ALLOW_DELETE true)` |
| 9 | `DELETE` without `WHERE` | `DELETE without WHERE would delete every issue you can see, and Jira cannot restore them; write WHERE true if you mean that` |
| 10 | status that cannot be reached | `DEV-7 cannot go from 'To Do' to 'Done' in one step. Its workflow allows now: 'In Progress'. Nothing was sent` |
| 11 | several ways to a status | `2 transitions lead DEV-7 to 'Done': 'Close' (31), 'Reject' (41). Choose one: SELECT * FROM jira_request('jw', 'POST', '/rest/api/3/issue/DEV-7/transitions', body := '{"transition": {"id": "31"}}')` |
| 12 | too many mails | `this COMMIT changes 60 issues, and Jira mails the watchers of each. Nothing was sent. SET jira_notify_users = true to allow it, or raise jira_notify_limit (50)` |
| 13 | some rows rejected | `Jira rejected 1 of 4 changes; 3 were applied and stay applied (Jira has no rollback). First rejected: insert of row 3 ('Seal leaks above 8 bar'): Issue Type: Specify a valid issue type. See jira_last_commit()` |
| 14 | user name that is not unique, or unknown | `UPDATE issues.assignee: no active user is named 'Nobody Of That Name'. Write {'id': '<account id>'}; the ids are in the table users` (or `2 active users are named ...`) |
| 15 | formatting would be lost | `UPDATE issues.description: the text of DEV-4 has formatting (lists, links, mentions, ...) that plain text would delete. Nothing was staged. Attach with RICH_TEXT 'adf' to write the document, or SET jira_overwrite_formatting = true` |

Also with fixed texts: `status` in an INSERT (`INSERT issues.status: a new issue starts in the first status of its workflow. Leave status out and
UPDATE it after COMMIT`), an unknown secret, the used-up quota, a lost answer, a wrong ATTACH option, and `priority = 'High'`, where DuckDB's own
cast error comes first and the README explains it, as ServiceNow's does.

## 13. Measurements still needed

On the test project, through `guard.py`. M-13, M-14, M-15 and M-21 need something from the user (another login or an app).

| # | Question | Request |
|---|---|---|
| M-1 | Can a page token go on with other `fields` and `maxResults`? | `search/jql` with `fields=[summary]`, 10; then its token with `fields=[id]`, 5000 |
| M-2 | Ids per page, time per page; time and size of `bulkfetch` with 100, 200, 1000 issues, with and without rich text | the same on at least 1000 issues, 1, 2, 4 and 8 at a time |
| M-3 | `statusCategory` by id | `statusCategory IN (1, 2, 4)` against the values returned; `/jql/parse` |
| M-4 | Is `resolution IS EMPTY` true exactly where it is null? | search, before and after a transition to Done and back |
| M-5 | Properties of a create, and searching with them | `issue/bulk` with `properties`; `search/jql` with `properties=["duckdb-jira"]`; how long until found |
| M-6 | `notifyUsers=false` without the right: 403, ignored parameter, or ignored edit? | `PUT /issue/<id>?notifyUsers=false` as a normal user, then read |
| M-7 | `returnIssue=true` | `PUT /issue/<id>?returnIssue=true`: status, body, are the values the stored ones |
| M-8 | How many comments and worklogs come inside an issue? | `bulkfetch` with `comment`, `worklog` on an issue with 120 and 25 |
| M-9 | What moves `updated`? | read it after: comment added, edited, deleted; worklog; link; sprint; attachment; version renamed |
| M-10 | Transitions with required fields; `transition` inside a create | `GET transitions?expand=transitions.fields`; `issue/bulk` with `transition` |
| M-11 | Issues edited, deleted or moved while paging in `ORDER BY key ASC` | `search/jql` in pages of 10, changes in between: gaps, repetitions |
| M-12 | Does every answer name the user (`X-AACCOUNTID`)? | headers of `search/jql`, with a right and a wrong token |
| M-13 | Service account: Bearer at the gateway, `/_edge/tenant_info`, wrong token, scopes for the Agile API | `/myself`, `search/jql`, `/board` through the gateway |
| M-14 | Browser login: PKCE, rotation, an expired token's answer, `localhost` as redirect | one login by hand, one refresh |
| M-15 | Hidden issues and fields; edit and delete without the right | second user: search, `bulkfetch`, `/field`, `PUT`, `DELETE` |
| M-16 | `sprint = <id>`: does it find past sprints? | search against the field `sprint` |
| M-17 | Paging of `/users/search`, and without the right | `startAt` 0 and 50; as second user |
| M-18 | A moved issue: id, `updated`, old key in JQL and `bulkfetch` | move by hand between two test projects |
| M-19 | Pages of the bulk changelog | `changelog/bulkfetch` with `maxResults=10` on an issue with 25 changes |
| M-20 | Sprints of a team-managed board (`simple`) | `/board/<id>/sprint` with sprints switched on and off |
| M-21 | Names in another language | the test user set to German: `/status`, an issue, `status = "Fertig"`, `status = "Done"` |

## 14. Slices

Each slice: story red, then unit, mock and live tests, both DuckDB lines, loadable in a stock CLI, sanitizers.

| # | Slice | Story | Unit and mock | Live |
|---|---|---|---|---|
| 0 | Build for both lines with `datazoo-http` and `duckdb-compat`; story runner; the contract guard as a **proxy on loopback** that adds the login, so SQL tests cannot leave the test project and never see the token (it also puts the labelled issues there that the reading stories need, and learns comments and worklogs); spike S-1 | loads, version | guard as proxy | guard refuses a foreign project |
| 1 | `api_token`, `jira_ping`, ATTACH, fields, `issues` (ways A and C), `jira_describe`, `jira_request` GET | `first_five_minutes` | blocks, bitmap, decoding of each kind; revoked login, dropped, 429, missing and repeated ids | M-2, M-11, M-12 |
| 2 | Filters, `jira_query`, way B, `jira_approximate_count` | `support_lead` | rows equal with pushdown on and off for random filters | M-3, M-4, M-16, M-21 |
| 3 | `projects`, `users`, `versions`, `components`, `boards`, `sprints` | `scrum_master` | paging, boards without sprints, 403 | M-17, M-20 |
| 4 | `comments`, `worklogs`, `changelog`. **Read-only release** | `flow_analyst` | issues with more comments than fit; both changelogs | M-8, M-9, M-19 |
| 5 | `service_account`, `oauth_client_credentials`, `oauth_authorization_code`, `jira_login` | logins in `mock/e2e` with a stock CLI | OAuth endpoints of the mock; §11 | M-13, M-14 |
| 6 | Writes, `jira_last_commit`, transitions, comments, worklogs, deletes | `team_writes`, `bulk_import`, `limited_user` | flush as a pure state machine; workflows with no, one and several ways; every row of the lost-answer table | M-5, M-6, M-7, M-10, M-15 |
| 7 | `jira_sync` | `nightly_mirror` | lag, clock change, moved, deleted, guard, two runs at once | M-9, M-18 |
| 8 | Performance: first page with rows, block sizes, streams, parallel PUTs; `docs/perf.md` | all, with async on and off | 100,000 and 1 million issues at 0, 50 and 200 ms | M-1, M-2 |
| 9 | Data Center; README as a test, Claude Code skills, community descriptor | stories against the mock's Data Center mode | REST v2 | open until there is a token |

The mock needs, before the slice that uses it: limits for comments inside an issue, `statusCategory`, `returnIssue`, `properties`,
several workflows, the gateway and OAuth, moving an issue.

**Data Center, prepared from slice 1:** one interface `SiteApi` builds requests and reads answers; nothing else knows a path. Differences: REST v2; `/search` with
`startAt` and `total`, without tokens or `bulkfetch`, so pages carry the fields and repeated ids are dropped; rich text is wiki text; a user's `id` is the user key; a wrong token is a
401 and bad JQL a 400, so the checks for silence are off; changes come with `expand=changelog`.

## 15. Not built

Attachments as bytes, versions, sprints and boards as writable tables, issue links as a table (they are a JSON column), changing or deleting comments and worklogs, moving issues, Jira
Service Management. `jira_request` reaches most of them.
