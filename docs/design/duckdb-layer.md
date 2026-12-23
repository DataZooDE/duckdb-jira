# Design: the DuckDB layer of `jira`

Status: revised 2026-12-23 after two reviews; the user has decided the open questions. No extension code yet. The stories in
`test/sql/stories/` are the first red tests.

The extension resembles `duckdb-servicenow`: same names, same order of steps, same guard rails. This document says what is the
same in one line and spends its words on what Jira forces to be different. Facts marked J-x are in
[assumptions.md](../assumptions.md). Facts marked *(doc)* are from Atlassian's public documents and not measured; M-x is the
measurement in [§13](#13-measurements-still-needed) that a decision waits for. Work packages with their interfaces are in
[§15](#15-work-packages-for-slices-0-to-4).

## 1. In short

- One catalog with ten fixed tables. `issues` has a column per field; custom fields are named by their label.
- A scan lists ids with a search and then reads the issues with `issue/bulkfetch` in parallel. Every filter is checked again by DuckDB.
- Jira answers many mistakes with an empty result. So a wrong login, an unknown project in ATTACH, and an unknown field or value in JQL
  are looked for actively and are errors. An incomplete answer is an error too, never a shorter result.
- Writes are staged and sent at COMMIT, one row per change in `jira_last_commit()`. A lost create is never repeated. Jira is asked not
  to send mails wherever it can be asked.
- `jira_sync` mirrors by `updated` and finds deletes by comparing ids, because Jira has no feed of deletes for normal users.
- The first release is read-only, with API tokens. Other logins, writes, the mirror and Data Center follow.

## 2. SQL surface

```sql
CREATE SECRET acme (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'bot@example.com', API_TOKEN getenv('JIRA_TOKEN'));
ATTACH 'acme.atlassian.net' AS j (TYPE jira);
SELECT key, summary, assignee.name FROM j.issues WHERE project.key = 'SUP' AND status.category <> 'done';
```

### Secrets

| Provider | Options | Sent to | Slice |
|---|---|---|---|
| `api_token` (default) | `SITE`, `EMAIL`, `API_TOKEN` | the site, Basic | 1 |
| `service_account` | `SITE`, `API_TOKEN` | gateway, Bearer *(doc, M-13)* | 5 |
| `oauth_client_credentials` | `SITE`, `CLIENT_ID`, `CLIENT_SECRET`, `OAUTH_SCOPE` | gateway, Bearer; the service account's other credential *(doc)* | 5 |
| `oauth_authorization_code` | `SITE`, `CLIENT_ID`, `CLIENT_SECRET`, `REDIRECT_URI` (`http://localhost:65000/`), `OAUTH_SCOPE` | gateway, Bearer; then `CALL jira_login('acme')` | 5 |
| `personal_access_token` | `SITE`, `ACCESS_TOKEN` | Data Center, Bearer, REST v2 | 9 |

- `SITE` takes `acme`, a host or an `https` URL; Data Center may have a path (`https://jira.example.com/jira`). ServiceNow says
  `INSTANCE`, Atlassian says site. *Rejected:* `INSTANCE` for symmetry, a word no Jira user knows.
- The gateway is `https://api.atlassian.com/ex/jira/<cloud id>`. The cloud id of a service account comes from the site's public
  `/_edge/tenant_info`; for a browser login from `accessible-resources`, where the entry's `url` must equal `SITE`. *Rejected:*
  asking the user for a cloud id.
- Browser login: Atlassian requires a client secret and JSON token requests, and refresh tokens rotate *(doc)*:
  `Provider{format=JSON, client_authentication=BODY, refresh_tokens_rotate=true}` with `audience` and `prompt=consent`. PKCE is not
  mentioned; it is sent if M-14 shows that it does no harm. Default `OAUTH_SCOPE`: `read:jira-work read:jira-user`; writing needs
  `write:jira-work`, boards and sprints need Jira Software scopes. `offline_access` is always added. `jira_login` stores ServiceNow's
  random `login_id`, so two users of one app never share tokens.
- **Rotated refresh tokens.** The old token is dead once the new one is out. So the new one is written to the secret at once, inside the
  library's `Keep`, over a connection of the extension's own, not after the statement; and `stored()` reads the stored secret itself, not DuckDB's
  copy in memory, so another process's token is seen. Spike S-2 at the start of slice 5 shows whether both DuckDB lines allow that. If not:
  one process per secret, stated in the README, and the two-process test goes.
- An option of another provider is an error. There is no option called `SCOPE`. A secret's DuckDB scope is its site's host.

### ATTACH

| Option | Default | |
|---|---|---|
| `SECRET` | found by host | as ServiceNow; several matches are an error that names them |
| `READ_ONLY` | `true` | |
| `ALLOW_DELETE` | `false` | needs `READ_ONLY false` |
| `PROJECTS ['DEV', 'SUP']` | all | binds every table, every write and every function but `jira_request`; an unknown key is an error |
| `RICH_TEXT` | `'text'` | `'adf'`: rich text columns are JSON documents, for reading and writing |

**`PROJECTS`** keeps scans small and tests safe. ATTACH turns the keys into ids, so a renamed key changes nothing. The condition
`project IN (10000, ...)` is part of every search, also of `jira_query`, `jira_approximate_count` and `jira_sync`. Reads without JQL (by id or key, remembered
ids, child tables) always ask for the field `project` too, and the extension itself drops rows of other projects; so does a scan for an issue
that moves away while it is read. A write is checked again while staging. Only `jira_request` is outside, and its description says
so. It is a guard rail, not a right. ServiceNow's `INCLUDE` (which tables to list) has no use with ten tables. *Rejected:* one table per project or per issue
type (decided with the user), and one schema per project, because an issue can move.

ATTACH sends `/myself` and `/field`, and `/project/search` if there are `PROJECTS`. The first proves the login and gives the user's account id,
language and time zone. So a wrong token fails here (J-13). `/myself` is read again after `jira_metadata_ttl` and at the start of each `jira_sync`,
because the zone can be changed in the profile.

### Tables

`id`s are VARCHAR everywhere, as Jira writes them, so joins need no casts. *Rejected:* BIGINT, smaller but wrong for comparing with `->>`. As texts, `DEV-10` sorts
before `DEV-2` and `max(id)` can be wrong: the README says `ORDER BY created` or `id::BIGINT`.

`user` below is `STRUCT(id VARCHAR, name VARCHAR)`. Other columns are VARCHAR unless a type is given.

| Table | Columns | Written | Slice |
|---|---|---|---|
| `issues` | §3 | insert, update, delete | 1 |
| `projects` | `id, key, name, type, style, lead user, archived BOOLEAN` | – | 3 |
| `users` | `id, name, email, active BOOLEAN, type, time_zone` | – | 3 |
| `versions` | `id, project_key, name, description, released BOOLEAN, archived BOOLEAN, start_date DATE, release_date DATE` | – | 3 |
| `components` | `id, project_key, name, description, lead user` | – | 3 |
| `boards` | `id, name, type, project_key` | – | 3 |
| `sprints` | `id, board_id, name, state, goal, start_date TIMESTAMPTZ, end_date TIMESTAMPTZ, complete_date TIMESTAMPTZ` | – | 3 |
| `comments` | `id, issue_id, issue_key, project_key, author user, update_author user, body, created TIMESTAMPTZ, updated TIMESTAMPTZ, visibility STRUCT(type VARCHAR, value VARCHAR)` | insert | 4 |
| `worklogs` | `id, issue_id, issue_key, project_key, author user, update_author user, comment, started TIMESTAMPTZ, time_spent_seconds BIGINT, created TIMESTAMPTZ, updated TIMESTAMPTZ` | insert | 4 |
| `changelog` | `id, issue_id, issue_key, project_key, author user, created TIMESTAMPTZ, field_id, field, from_id, from_text, to_id, to_text` (one row per changed field) | – | 4 |

Everything else is `jira_request`. CREATE, ALTER and DROP are refused with ServiceNow's advice to use a local table.

### Functions and settings

| Function | Same as in ServiceNow, except | Slice |
|---|---|---|
| `jira_ping(secret)` | `site, deployment, http_status, ok, user_id, user_name, time_zone, latency_ms`; "my issues" is `assignee.id = (SELECT user_id ...)` through a variable | 1 |
| `jira_describe(catalog, table)` | `column_name, label, field_id, jira_type, duckdb_type, custom, filterable` | 1 |
| `jira_refresh_metadata(catalog)` | fields and names are one list each, so there is no table argument | 1 |
| `jira_adf_text(json)` | the counterpart of `servicenow_html_text` | 1 |
| `jira_conversion_failures()`, `jira_version()` | nothing | 1, 0 |
| `jira_request(catalog, method, path, body, params)` | which paths: below. Not bound by `PROJECTS` | GET 1, all 6 |
| `jira_query(catalog, jql)` | columns of `issues`; the JQL's `ORDER BY` is kept; without a condition it means all issues | 2 |
| `jira_approximate_count(catalog, jql)` | replaces `servicenow_aggregate`: Jira has only an estimated count | 2 |
| `jira_login(secret)` | nothing | 5 |
| `jira_last_commit()`, `jira_sync(...)` | §8, §9 | 6, 7 |

ServiceNow's `servicenow_attach_writable` is left out: `duckdb_databases()` has `readonly`.

**Paths of `jira_request`.** A path must start with `/rest/`. Three lists of exact paths (`{}` stands for one id or key), nothing by pattern:

| Catalog | GET | POST, PUT | DELETE |
|---|---|---|---|
| read-only | yes | only the list *reads*: `search/jql`, `search/approximate-count`, `issue/bulkfetch`, `changelog/bulkfetch`, `issue/{}/changelog/list`, `comment/list`, `worklog/list`, `issue/watching`, `jql/parse`, `jql/match`, `jql/autocompletedata`, `permissions/check`, `permissions/project` (all POST) | no |
| writable | yes | also the list *adds or changes one record*: `issue`, `issue/bulk`, `issue/{}`, `issue/{}/assignee`, `/comment`, `/comment/{}`, `/transitions`, `/watchers`, `/votes`, `/worklog`, `/worklog/{}`, `/remotelink`, `/remotelink/{}`, `/properties/{}`; `issueLink`; `version`, `version/{}`, `version/{}/move`; `component`, `component/{}`; in the Agile API `sprint`, `sprint/{}`, `sprint/{}/issue`, `backlog/issue` | no |
| `ALLOW_DELETE` | yes | every path | yes |

Anything else is refused with a text that names the option (§12). A POST or PUT can delete a project, swap a version away, merge or archive. *Rejected:* a list of
forbidden words such as `delete` and `archive`: Jira adds endpoints, and apps have their own under `/rest/`. A test walks every POST and PUT of Atlassian's
API document (262 in the version of today) and compares which list each one is on; a new one is refused until somebody has looked at it.

| Setting | Default | |
|---|---|---|
| `jira_pushdown` | `true` | |
| `jira_max_streams` | `4` (1 to 16) | requests at a time in a scan |
| `jira_max_retries`, `jira_max_retry_wait` | `5`, `120` s | a longer `Retry-After` fails at once (§10) |
| `jira_metadata_ttl` | `3600` s | |
| `jira_max_write_rows`, `jira_max_delete_rows` | `1000`, `100` | lower than ServiceNow's: 50 creates take 16 to 23 s, deletes are final |
| `jira_notify_users` | `false` | `true`: Jira's normal mails for edits and worklogs too (§8) |
| `jira_overwrite_formatting` | `false` | §8 |
| `jira_strict_writes`, `jira_ca_cert_file`, `jira_login_timeout`, `jira_login_browser_command`, `jira_telemetry_enabled`, `jira_allow_insecure_loopback` | as ServiceNow | |

Left out of ServiceNow's list: page size, partition threshold, batch size (Jira's limits are fixed), aggregate pushdown.

## 3. Columns of `issues`

Order: `id`, `key`, the system fields in a fixed order, then custom fields by field number, so new ones come last.

| Kind | Type | Example |
|---|---|---|
| status | `STRUCT(id, name, category)` | `status.category` is `new`, `indeterminate` or `done` in every language (`undefined` for a status without one) |
| type | `STRUCT(id, name, level INTEGER)` | `issue_type.level`: 1 epic, 0 standard, -1 sub-task, in every language |
| priority, resolution, select list | `STRUCT(id, name)` | `priority.name = 'High'` |
| project | `STRUCT(id, key, name)` | |
| parent | `STRUCT(id, key)` | hierarchy: `epic.id = story.parent.id` |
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
- **Categories.** Jira's screens say "To Do", "In Progress", "Done"; `status.category <> 'Done'` would return closed issues too, without a word. So a constant
  that is no category is an error with the right SQL (§12). *Rejected:* an ENUM, which DuckDB compares with any text without complaint.
- **Empty:** a single value is NULL. A list is never NULL but empty, because `NOT ('x' IN NULL)` would drop the row. `labels IS NULL` would then never be
  true, which is not what its author means, so `IS NULL` and `IS NOT NULL` on a list column in a filter are errors with the right SQL (§12). After an outer
  join they are allowed: there NULL means "no issue". `IS NULL` never reaches the scan then; `IS NOT NULL` does, as DuckDB turns the join into an inner
  one. So this check runs before DuckDB's optimizer, on filters that stand on the scan itself.
- **No column `status_category`** for Jira's field `statusCategory`: `status.category` says it already.
- **Colliding labels:** all of them get their number (`severity_10035`, `severity_10036`), as `BuildColumns` does. If a second "Severity" is
  created later, the query with `severity` fails and DuckDB names the candidates. *Rejected:* the first field keeps the name; the
  same query would mean another field on another site.
- **Changing labels:** `customfield_10035` also works as a name, as a virtual column that `SELECT *` does not show. Scripts that must
  survive a rename use it. Spike S-1 checks virtual columns on both DuckDB lines; if they fail, `jira_describe` is the answer.
- **Hidden fields** are missing in `/field`, so they are no column. A value that is hidden in one issue reads as NULL.
- **What `SELECT *` costs:** up to 100 named simple fields: 1000 issues per request. With more fields, or with `attachment`, the limit
  is 100 (J-24): ten times the requests. A scan asks only for the columns the query uses.

## 4. Filters

Every filter is sent as a safe superset or not at all. None is exact, because Jira's filters lag behind its values (J-34). If it is not certain that a term
finds every row, it is not sent.

| Filter | Sent as | Waits for |
|---|---|---|
| `key` or `id` with `=`, `IN` | no search: `bulkfetch` of these issues, which does not lag | |
| `project.key`, `project.id` with `=`, `IN` | `project IN (ids)`; keys the user cannot see are left out; if none is left, the scan is empty without a request | |
| `.name` or `.id` of status, type, priority, resolution; `=`, `IN` | `status IN (ids)`: every id that shows this name | |
| `status.category` with `=`, `IN`, `<>`, `NOT IN` | `statusCategory IN (ids)`; negated: the other ids, always with 1, "no category" | measured (M-3) |
| `.name` of a select list, `parent.key`, `parent.id`; `=`, `IN` | `clause = "x"`, `IN (...)`, if `/jql/parse` has no complaint | |
| user `.id` with `=`, `IN` | `assignee = "<account id>"`; `IN` as an `OR`. `/jql/parse` says nothing about an unknown account id; in an `OR` it finds nothing and harms nothing | measured (M-23) |
| user `.name` with `=`, `IN` | all account ids that show this name | M-22 |
| `'x' IN labels`, `'x' IN components.name` (versions, multi-select) | `labels = "x"` | |
| `'12' IN sprint.id` | `sprint = 12` | M-16 |
| `'active' IN sprint.state` | `sprint IN openSprints()` | M-16 |
| times with `=`, `<`, `<=`, `>`, `>=`, `BETWEEN` | whole minutes, widened by the user's UTC offsets | |
| dates, the same | widened by a day | |
| numbers, the same and `IN` | widened to whole numbers | |
| `IS NOT NULL` on single values | `IS NOT EMPTY` | |
| `resolution IS NULL` | `IS EMPTY` | measured (M-4) |
| `AND`; `OR` if every part can be sent | the same | |
| other `<>`, `NOT IN`, `IS NULL`; text and `LIKE`; names of projects and sprints; ranges of `id` or `key`; functions | not sent | |

- **Numbers for ids:** DuckDB plans `id = 10042` as `CAST(id AS INTEGER) = 10042`. An integer cast on `id`, `issue_id`, `board_id`, a member `.id` (not of
  users) counts as the text `'10042'`, as Jira's ids have no leading zeros. No other cast is sent.
- **Names become ids.** Jira translates the names of statuses, types, priorities and resolutions; JQL may know only the original, and one name can be the
  translation of one status and the original of another. So a name is looked up in the site's lists, in the user's language, and *all* ids that show it are sent.
  A name without an id: the whole term is not sent, also if other names of the `IN` have one. The lists (`/status`, `/issuetype`,
  `/priority/search`, `/resolution/search`; the plain `/priority` and `/resolution` are deprecated *(doc)*) are read with the first such filter and again when they are older than 60
  seconds, because a status created meanwhile can share a name. `/status` holds the statuses of active workflows *(doc)*; an
  issue's status is one of these. Until M-21 has shown that lists and issues speak the same language, names are sent only for users whose language is English.
- **Generated terms are checked.** Terms with custom fields or values that are in none of these lists go once through `/jql/parse?validation=strict`; the
  verdict is kept for `jira_metadata_ttl`. Any complaint means: not sent. For an unknown field the fields are read again too. *Rejected:* sending an
  unknown value because "it finds nothing anyway": inside `IN` that is measured for statuses only. *Rejected:* an error for an
  unknown value; in SQL that is an empty result.
- **User names** are sent only if M-22 shows that `/users/search` lists everybody who can appear in an issue: former colleagues, apps, customers of a
  service desk. `/user/search` leaves out inactive users *(doc)* and does not do. Without the right to browse users, names are not sent.
- **What a pushed filter can miss:** an issue changed seconds ago (minutes after bulk changes, *doc*). `SET jira_pushdown = false` avoids it
  for changed issues; a new issue can still be missing for a moment. This is said in the README. After its own writes the extension corrects it (§8).
- **An empty page is not believed.** `X-Seraph-LoginReason` on any answer is an error. A scan that got an empty page asks `/myself` once more at its end, after the last such
  page, before it reports its last rows. Measured (M-12): every answer to a login names the user in `X-AACCOUNTID`, also an empty one, and an answer to a wrong
  login does not. So an empty page that names the user of `/myself` is proven, and the extra request is only made if the header is missing.
- **Warnings.** Jira can cut a search short and say so only in `warnings` *(doc, experimental)*. Any warning on a page is an error with Jira's text, in scans, `jira_query` and
  `jira_sync`: a shortened result must not look complete.
- **Order:** the extension's own searches end in `ORDER BY created ASC, key ASC`. `created` never changes, so neither an edit nor a move to another
  project shifts an issue while the scan runs. Measured (M-11, without moves): paging goes on behind the last issue it brought; edits, deletes and creates between two pages neither skip nor repeat another issue. *Rejected:* `ORDER BY key`: a moved issue gets a new key and can jump to a part that was
  listed already. DuckDB sorts.
- **`LIMIT n`** is a hint, as DuckDB checks the rows again: up to 100 rows are read by plain search and the scan stops when DuckDB does.
- **Top-N is not sent.** The filter is not exact, and an issue changed just now stands at its old place in Jira's order of `updated`.
  `jira_query('j', 'project = SUP ORDER BY updated DESC') LIMIT 10` does it in one request. *Proposed, not decided:* the one form that is
  certain, `ORDER BY created [DESC] LIMIT n` without a `WHERE`. `created` never changes, so its order cannot be old. The scan lists in that order and stops
  after `n` rows plus those within a minute of the last one (ties; the order was exact to the millisecond on 215 issues, M-24). A missing newest issue is
  missing in a full scan too. With a `WHERE` it is not certain, since only DuckDB knows which rows pass. It would come with slice 8.
- **`count(*)`** counts listed ids without reading issues; with a filter or remembered ids it reads what it must check.
  `jira_approximate_count` is never used for it. An issue deleted or moved out of `PROJECTS` just now can still be counted: mostly for seconds, once for more than 2 minutes after a burst of deletes (J-34). The README says so.
- **`jira_query`** sends the user's text after a strict `/jql/parse`: every problem is an error, unknown values included. `WHERE` and `PROJECTS`
  are added as `(user's JQL) AND ...`. A text with only `ORDER BY`, or none, means all issues: `BuildJql` puts `project IS NOT EMPTY` there (J-28, J-29).
- **`EXPLAIN`** shows the JQL, the fields and how the issues are read. If no filter could be sent it says so: `none (reads every issue you can see)`, or
  `none (reads every issue of DEV, SUP)`. It reads no issues, but may ask for the lists of names.

What reads everything, and what to write instead, is a table in the README, one test per row:

| Asked | Write |
|---|---|
| `ORDER BY updated DESC LIMIT 10` | `jira_query('j', 'ORDER BY updated DESC') LIMIT 10` |
| `assignee.name = 'Mara Lindqvist'` (until M-22) | `assignee.id = '<id>'`; the ids are in `users` |
| `'active' IN sprint.state` (until M-16) | `jira_query('j', 'sprint in openSprints()')` |
| `changelog WHERE created >= ...` | choose the issues by `updated`, then `issue_id IN getvariable('ids')` |
| `changelog WHERE field = 'Status'` | `field_id = 'status'` |
| `comments` joined with filtered `issues` | the same variable of ids |

A second table there has "You wrote / DuckDB says / Write", as in ServiceNow's README, also with a test per row: `priority = 'High'`, `labels = 'leak'`,
`sprint.state = 'active'`, `components.name = 'API'`, `sprint.id = 12`, `12 IN sprint.id`. And a line on case: Jira finds `'high'`, DuckDB then drops it.

## 5. Reading issues

| Way | When | Requests |
|---|---|---|
| **A** `bulkfetch` directly | filter on `id` or `key` | one per 1000 (100) issues |
| **B** plain search with fields | `LIMIT` up to 100 without a sort | one per 100 issues, one after another |
| **C** ids first, then `bulkfetch` | everything else | one per 5000 ids (200 seen, M-2), then one per 1000 (100) issues, `jira_max_streams` at a time |

C is a `RangeListing`: `Accept` cuts each page of ids into blocks, and each block is a `PageSource`. *Rejected:* windows of
`created` (bounds to guess, minutes with over 100 issues) and following tokens only (nothing in parallel).

- **Blocks:** 1000 issues with up to 100 simple fields, else 100. With rich text or JSON columns the first blocks hold 200; later ones
  aim at 8 MB by the size seen. A block that is too large or too slow is halved (`SMALLER_PAGE`): `Policy::give_up` says true for an answer over the size limit, a 504, and a
  read that failed after as long as the time-out, while the block can still be halved. Otherwise the library would repeat a slow block five times, a minute each.
  Search and `bulkfetch` are POSTs that only read, so they are marked `Repeat::SAFE`; the library's default for POST would not repeat them.
- **An id that a block does not bring** is one of two things. In `issueErrors`, Jira could not deliver it "due to a retriable error or payload constraint"
  *(doc)*: it is asked for again in blocks of a tenth, then alone; if it still fails, the scan fails with Jira's message. In neither list: it was deleted, moved
  out of sight or archived meanwhile, and is counted in `EXPLAIN ANALYZE`. If a whole block is missing, the login is checked again.
- **No row twice:** an id that is listed again is skipped. A block of *ids* must bring only ids that were asked for, each once; anything else is an error. *Keys* are different:
  Jira ignores case and follows moved issues, so `OLD-1` brings `NEW-7`. There duplicates are dropped by id and DuckDB's filter decides. A text that is no key or id is not sent; it matches nothing.
- **No row lost:** `TokenPageCursor` stops with an error on a repeated token, a repeated page, and a page that names no next token without saying `isLast: true`.
- **Small results** need two requests. A token can go on with other `fields` (M-1, measured), so the first page can bring 100 whole issues and
  the listing continue from its token: one request for up to 100 issues. It comes with the performance slice.
- **Memory:** pages count in `PagedScan`. In addition the listing keeps a compressed bitmap of the ids it has seen: about 8 KB per 65,000
  neighbouring ids. The number of rows does not otherwise matter.
- **Not a snapshot:** an issue is read later than it is listed. The filter is checked on the values read, so an answer never shows a
  row that contradicts its own filter. An issue that changes during the scan can appear in its old or new state, or not at all if it
  entered the filter meanwhile.
- **`jira_query` with `ORDER BY`** puts each block back into the listed order (`bulkfetch` sorts by id) and hands blocks out in order.

## 6. Child tables

No endpoint lists the comments of a site, so a child scan first lists issues as in §5, then asks per block.

| Table | Per block | Then |
|---|---|---|
| `comments`, `worklogs` | `bulkfetch` of 100 issues with the fields `project` and `comment` or `worklog` | `/issue/<id>/comment` or `/worklog` only where `total` is more than came. Measured (M-8): an issue brings its **newest 20 comments** and its **oldest 20 worklogs**; the pages of `/comment` hold 100, of `/worklog` 5000 |
| `changelog` | `changelog/bulkfetch` of 1000 issues, page tokens; `field_id` with `=`, `IN` up to 10 is sent as `fieldIds` | – |

- Filters on `issue_id`, `issue_key` and `project_key` choose the issues. The bulk changelog names only the issue's id, so its key and project come from the
  listing. For comments and worklogs `created >= t` becomes `updated >= t` of the issue: a new one moves it (M-9, measured). Not sent: their `updated >= t`, as
  nobody has measured what editing one does; and everything on times of the changelog, as a link writes into the history of both issues and may move only one.
- The rules of §5 for `issueErrors`, missing ids and `PROJECTS` hold here too.
- A join is not sent. The recipe is as in ServiceNow: `SET VARIABLE ids = (SELECT list(id) ...)`, `WHERE issue_id IN getvariable('ids')`.
- The bulk changelog counts changes, not issues: one issue can be split over pages, and the issues of a page come in no fixed order (M-19). Rows are matched by `issueId` alone.
- The two shapes of the changelog (J-22) have two readers. Only the bulk one is used on Cloud.
- **Time in status** needs more than the changelog: creating an issue is no change, and the present status has no end. The README and `flow_analyst` have the
  whole recipe.
- *Rejected:* `/worklog/updated` for queries: it covers the whole site, leaves out the last minute, and is not bound to the projects the
  user may browse *(doc)*. *Rejected:* a limit on fan-out for reads: 100,000 issues are 1000 requests for comments, 100 for changes, and `EXPLAIN` says so.

| Table | Requests |
|---|---|
| `boards` | pages of 50; with `PROJECTS` per project |
| `sprints` | boards, then one or more pages per board, in parallel; `board_id =` asks one board. `board_id` is the board a sprint was made on; a sprint shown on several boards is one row. Boards without sprints (kanban) are skipped, not an error |
| `versions`, `components` | per project, in parallel; `project_key =`, `IN` ask only these |
| `projects`, `users` | pages by `startAt` until an empty page (M-17), repeated ids dropped. `users` needs the right to browse users and is not bound by `PROJECTS` |

## 7. Limits of what the user sees

Hidden issues and fields are missing without a word (J-27). The extension cannot tell hidden from absent, so it says so in the
README, and names the cases it can see: an unknown project in `PROJECTS`, a hidden field in JQL, a whole block that is missing, a 403.

## 8. Writes

As in ServiceNow: sinks stage per statement, COMMIT flushes in statement order, one request at a time; ROLLBACK sends nothing; a
transaction does not see its own changes; `MERGE`, `ON CONFLICT`, `RETURNING`, `DELETE` without `WHERE` and changing one record twice in a statement are
refused. Only named columns are sent; NULL clears. What differs:

| Change | Request | Notes |
|---|---|---|
| insert issues | `issue/bulk`, up to 50, time-out 180 s | one statement's rows in order, so the keys have that order; each issue with the marker below |
| update | `PUT /issue/<id>?notifyUsers=false&returnIssue=true` *(doc, M-7)* | the returned issue is the `verification`; without M-7 it is read by `bulkfetch` |
| update of `status` | `POST /issue/<id>/transitions` | a change of its own in the log (`op` = `transition`), after the other columns of the same row |
| delete | `DELETE /issue/<id>` | sub-tasks of the same statement first; an issue with other sub-tasks is rejected by Jira |
| insert comments | one request each | with the marker (M-5) |
| insert worklogs | one request each, `notifyUsers=false` | with the marker (M-5) |

*Rejected:* Jira's bulk edit, bulk transition and bulk delete: they need the global right "bulk change", run in the background, take one value for
all issues, and do not say which issue failed for what reason. *Rejected:* parallel PUTs; ServiceNow's maintainers chose
statement order, and the measurement belongs into the performance slice.

**A new issue has no id before COMMIT**, so nothing in the same transaction can point to it. An epic and its stories are two
transactions. *Rejected:* placeholder keys, a second kind of reference to learn and to get wrong.

**The marker** (decided by the user). Every issue the extension creates carries a hidden issue property `duckdb-jira`:
`{"commit": "<random UUID>", "row": 3}`. No name, no host, no SQL. It is there to find a create whose answer was lost, and Jira's screens do not show it.
The README documents it and how to remove it (`DELETE .../properties/duckdb-jira`). Comments and worklogs get the same, as a property of their own.

**Values with several members.**
- A user's name is looked up while staging and must match exactly one active user. Types, priorities, options, versions and components go to Jira by name or id.
- If a struct has an `id`, the id is sent and the name is only compared: with the site's lists while staging (status, type, priority, resolution), otherwise with the
  stored issue. `{'id': '2', 'name': 'High'}` copied from another site, where 2 is "Low", is an error or `different`, never a silent change.
- `project`: `id`, else `key`. `name` alone is refused, as names are not unique.
- `sprint` holds every sprint an issue was in, but Jira takes one: write `{'id': ['12']}`. More than one id is refused; NULL takes the issue out of
  its open sprint; closed ones stay. The verification asks whether the id is among the stored ones.

**Verification** has ServiceNow's words `matched`, `different`, `unverifiable`. For an INSERT the created issues are read once by `bulkfetch`, up to 100 at a time, and every
field sent is compared; rich text as text, `labels` as a set. `different` names the fields.

**Transitions.** While staging, the transitions of each issue are read (at COMMIT for an issue whose status was staged before).
- One transition leads there: it is used. Columns set in the same statement that are on its screen (such as `resolution`) go with it.
- None: an error that lists the statuses that can be reached. No path over several steps is taken: each step has its own rules and mails.
- Several, or a required field is missing: an error with the names and ids of the transitions and the `jira_request` that chooses one.
- `status` in an INSERT is refused: a new issue starts where its workflow starts.

**What changed since staging.** Right before a transition, and before an edit of rich text, the issue is read again (`bulkfetch` does not lag). If its status or that text
is not what staging saw, the row is `rejected` and nothing is sent for it (§12). "Already in that status: nothing to send, `applied`" is decided here too, not while
staging. Other columns are sent as they are: a whole-value update such as `labels = [...]` replaces what a colleague added in between, which the README says.

**Rich text.** Writing text over a document with lists, links or mentions would delete them. While staging, the present document is
read; if it is more than plain paragraphs, the UPDATE is refused, unless `jira_overwrite_formatting` is on. `RICH_TEXT 'adf'` writes documents.

**Mails** (decided by the user): none if Jira lets us, but no change is refused because of them, and there is no limit.

| Change | What happens |
|---|---|
| edit of an issue, new worklog | sent with `notifyUsers=false`; `SET jira_notify_users = true` asks for Jira's normal mails |
| new issue, comment, transition, delete | Jira has no silent way: sent, and Jira mails as the project's notification scheme says |

`notifyUsers=false` needs the right to administer the project or Jira; without it "the request is ignored" *(doc)*, which can mean two things (M-6):
- *Jira refuses the edit* with a clear answer: it is sent again without the parameter. Other edits of that project in this COMMIT go without it at once. A lost answer never
  leads here; it goes to the table below.
- *Jira says yes and does nothing:* the verification finds it. For users without the right (`/mypermissions`, once per project and COMMIT) `updated` is read
  right before the edit. If it is the same afterwards and no field has the new value, the edit did not happen and is sent again without the parameter. If `updated` moved, somebody
  changed something: the row is `different`, and nothing is sent twice.

`jira_last_commit().may_have_mailed` is `false` where it is certain that this change caused no mail: nothing was applied, or a silent edit or worklog was applied for a
user who has the right. It is `true` where Jira was asked normally. It is NULL where nobody can know: the outcome is unknown, or M-6 has not settled the case.
*Rejected:* a limit on mails and refusing changes that mail; the user wants the change made. The README has the table above.

**Outcomes.** `applied`, `rejected`, `skipped`, `unknown`, and the COMMIT texts of ServiceNow (`writes.md` §5.4) with Jira's name. An error for
one element of a bulk create belongs to its row; the others stay. A field that cannot be set hides further errors of that row (J-25).

**After a lost answer:**

| Lost | Sent again | Settled by |
|---|---|---|
| any request answered 429 | yes, it did not run | |
| create | never | the marker: issues the user created since then are searched, with the property in the answer, for up to 30 s. Found is `applied`, not found stays `unknown` (search lags). Needs M-5 |
| update | no | reading the issue: every field sent has the value sent: `applied`; else `unknown` |
| transition | no | the same, for the status *and* every field sent with it, such as `resolution` |
| delete | no | reading the issue: gone is `applied`. In `issueErrors` is not gone, but `unknown` |
| comment, worklog | no | the marker on the issue's own comments or worklogs. Until M-5: same author, text and time, without those known from before the request or from this COMMIT; exactly one left is `applied`, none or several are `unknown` |

After a lost answer the flush stops; what follows is `skipped`. *Rejected:* recognising a create by its summary, which is not unique.

**Reading your own writes.** The ids changed in the last 10 minutes are kept per site and login, for the whole DuckDB instance: a write goes
through `jw`, the reading often through `j`. That includes creates, `unknown` changes as soon as their id is known, and issues named in the path of a writing `jira_request`. A scan
(way C) adds them to its listing, and DuckDB's filter and `PROJECTS` decide; `bulkfetch` leaves out the deleted ones. That works for any number of issues. While ids are
remembered, way B is not used, and `count(*)` asks `bulkfetch` which of them exist. Where DuckDB cannot check, in
`jira_query`, the newest 50 go into `reconcileIssues`, the same on every page (J-17, J-19); with more, the README says that a query can be behind.
*Rejected:* `reconcileIssues` everywhere (50 is one batch) and waiting until the search has caught up (it can step back, J-34).

**`jira_last_commit()`**: `seq, site, table_name, op, id, key, summary, status, verification, may_have_mailed, http_status, error_message, error_detail`. `seq`
counts rows from 1 in the order they were staged, so a source table can be joined back to the new keys.

## 9. `jira_sync`

`CALL jira_sync('j', 'issues', target := 'lake.main.issues', query := 'project = SUP', fields := ['summary', 'status'])`: ServiceNow's design
(`mirror-governed-writes.md` §1: claim, one transaction, binding to site, user, query and fields, state in `_jira.sync_state` and
`_jira.sync_runs`, guard of max(5 %, 100) removals, `full := true`), with these differences:

- **Changes:** `updated >= watermark - overlap` (one hour). JQL compares whole minutes in the time zone of the Jira user, so the bound is widened as
  every time filter (§4), with the zone read at the start of the run. The hour covers the lag of the search and a clock change.
- **Watermark**, as in ServiceNow: `max(old, least(max(updated) read, Date of the first listing answer))`. An issue that changes after it was read, in a load that
  takes longer than the overlap, is then read by the next run.
- **Bound by field id:** the state keeps the field of each column. A renamed label does not rename the mirror's column.
- **Comparison of ids:** no feed of deletes exists for normal users (the audit API is deprecated and for administrators). Every run lists all ids of the query; that is cheap (§5).
  `reconcile_every := INTERVAL 7 DAY` makes it rarer, `deletes := 'none'` turns it off.
  - *Listed, not in the mirror:* fetched and counted as `restored`. That is how an issue arrives that entered the query without a change of its own (`sprint IN openSprints()`, `due < now()`). Between
    comparisons and with `deletes := 'none'` it does not arrive; the README says so.
  - *In the mirror, not listed:* asked for by `bulkfetch`, which does not lag. In neither list of the answer: deleted or hidden, and removed (`deleted`). In
    `issueErrors`: the run fails after the retries of §5. There: checked against the query once more; it left (`left_query`) or the search was behind (kept).
- **Before anything is removed** the login is proved again and every project of the rows to be removed must still be visible; else the run stops and names the project. Removing *all* rows
  of a mirror needs `max_delete`, whatever its size.
- **Moved issues** keep their id and get a new key and project; the mirror's key is `id`. One that moved out of the query leaves the mirror.
- **What does not move `updated`** stays old in the mirror: a renamed status, sprint, version or user, and what else M-9 shows.
  `full := true` refreshes it; the README says so.
- `id`, `key` and `updated` are always mirrored, also if `fields` does not name them. An empty `query`, or none, means all issues, or those of `PROJECTS`.
- **Child tables:** for each changed issue all its rows are replaced. Rows of removed issues go too.

It needs no writes to Jira. Its story is split for that: `mirror_a_project` only reads, `nightly_mirror` changes issues in between. So slice 7 can come
before slice 6; `nightly_mirror` then joins with the writes.

## 10. Limits and permissions

- **Governor:** the library's, per site. Jira has no published limit on parallel requests but 100 POSTs a second and endpoint *(doc)*, so 4 streams are modest.
- **429:** wait for `Retry-After` and halve the streams. The library cuts a `Retry-After` to `Policy::longest_retry_after`, 60 s; it is set to `jira_max_retry_wait`,
  and `give_up` ends a request whose wait would be longer, with an error that names the time.
- **Hourly quota** (`jira-quota-*`): applies to OAuth apps, not to API tokens *(doc)*; one point per issue read. `Retry-After` can be most of an hour, so this is that error.
- Never provoked on a real site (J-26).

**Small additions to `datazoo-http`**, made there, each before the slice that needs it:

| # | Addition | Why | Slice |
|---|---|---|---|
| L-1 | `Policy::spares_the_site(const Attempt &)`: a 429 that concerns one record only is waited for, but neither halves the governor's window nor pauses the site | `RateLimit-Reason: jira-per-issue-on-write`; today every 429 is `THROTTLED` | 6 |
| L-2 | `Request::read_timeout`, default the transport's | a create of 50 takes 16 to 23 s and gets 180 s; today there is one time-out per transport. A second transport would do too, but splits the pool | 6 |
| L-3 | `PagedScan`: a range that starts with rows at hand | small results in one request (§5) | 8 |

Slices 0 to 5 and 7 use the library as it is.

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
| a write by a reading catalog, or a delete without `ALLOW_DELETE`, through `jira_request` or a POST or PUT that destroys | exact lists of paths (§2) | every POST and PUT of the API document against each kind of catalog |
| a read or write leaves `PROJECTS` | `project` is always asked for; rows outside are dropped, also after own writes and for moved issues; checked again while staging | mock SQL: `key = 'HR-1'`, `comments WHERE issue_key`, an issue moved in mid-scan |
| an anonymous answer taken for data | login proof at ATTACH and at the end of a scan with an empty page | fault: the token is revoked in mid-scan |
| an incomplete answer taken for a deletion | `issueErrors`, `warnings`, a missing token are errors; checks before removals (§9) | faults for each, on scan and sync |
| tokens shared between users | state per login identity; random `login_id` | two users of one app |
| the refresh token is lost or used twice | written back at once, stored secret read again (S-2) | two processes, dropped answer, process killed in mid-scan; or one process per secret |
| huge or endless answers, deep JSON | 64 MB per answer, also after gzip; depth limit in ADF; cursor rejects loops | faults, fuzz |
| sandbox bypassed | see above | `enable_external_access = false` for each function |
| text in issues that gives orders to an assistant | it is data; skills say so; `jira_adf_text` runs nothing | skill check |
| real names or content in the public repository | `check_no_credentials.sh`; observations hold only numbers and booleans | CI |

## 12. Error texts

DuckDB adds its prefix (`Binder Error: `, `Failed to commit: `). `<...>` is filled in. Texts never contain "HTTP": DuckDB's test runner would skip the file.

| # | Mistake | Text |
|---|---|---|
| 1 | no token | `jira: API_TOKEN is required for provider api_token (create one in your Atlassian account under Security, API tokens)` |
| 2 | no e-mail address | `jira: EMAIL is required for provider api_token: the address of the Atlassian account that made the token` |
| 3 | no site | `jira: SITE is required, for example SITE 'acme.atlassian.net'` |
| 4 | `ATTACH ''` without a secret | `ATTACH needs the site or a secret: ATTACH 'acme.atlassian.net' AS j (TYPE jira), with a secret for it: CREATE SECRET (TYPE jira, SITE 'acme.atlassian.net', EMAIL '...', API_TOKEN '...')` |
| 5 | wrong or expired token | `Jira 401 on GET /rest/api/3/myself: Client must be authenticated to access this resource. The site rejected the login of secret 'j'. Check its EMAIL and API_TOKEN; a token can be expired or revoked` |
| 6 | unknown or hidden project | `ATTACH: project 'SUPP' does not exist, or secret 'j' may not see it. Projects it can see: DEV, HR, SUP`; with more than 10: `... The closest of the 214 it can see: SUP, SUPA, SUPPLY` |
| 7 | typo in JQL | `jira_query: Jira cannot read this JQL: Field 'prority' does not exist or you do not have permission to view it. Did you mean 'priority'? A search would find nothing, without an error` |
| 8 | a category as on the screen | `issues.status.category is 'new', 'indeterminate' or 'done', not 'Done'. Write status.category <> 'done'` (the user's operator; "To Do" gives `new`, "In Progress" `indeterminate`; the last sentence is left out for other words) |
| 9 | NULL test on a list | `issues.labels is never NULL; write len(labels) = 0` (`IS NOT NULL`: `> 0`; for structs `len(components.id) = 0`) |
| 10 | writing to a read-only ATTACH | `'j' is attached read-only. To change issues, attach the site once more for writing: ATTACH '<site>' AS j_write (TYPE jira, SECRET j, READ_ONLY false, PROJECTS ['DEV'])` |
| 11 | deleting without the option | `'jw' does not allow deletes. To delete issues, attach the site once more: ATTACH '<site>' AS jw_delete (TYPE jira, SECRET j, READ_ONLY false, ALLOW_DELETE true, PROJECTS ['DEV'])` |
| 12 | a path that can destroy | `jira_request: POST /rest/api/3/project/DEV/archive can delete or replace records, or is not known to be harmless. It needs a catalog with ALLOW_DELETE: ATTACH '<site>' AS jw_delete (TYPE jira, SECRET j, READ_ONLY false, ALLOW_DELETE true, PROJECTS ['DEV'])` |
| 13 | `DELETE` without `WHERE` | `DELETE without WHERE would delete every issue you can see, and Jira cannot restore them; write WHERE true if you mean that` |
| 14 | status that cannot be reached | `SUP-7 cannot go from 'To Do' to 'Done' in one step. Its workflow allows now: 'In Progress'. Nothing was sent` |
| 15 | several ways to a status | `2 transitions lead SUP-7 to 'Done': 'Close' (31), 'Reject' (41). Choose one: SELECT * FROM jira_request('jw', 'POST', '/rest/api/3/issue/SUP-7/transitions', body := '{"transition": {"id": "31"}}')` |
| 16 | some rows rejected | `Jira rejected 1 of 4 changes; 3 were applied and stay applied (Jira has no rollback). First rejected: insert of row 3 ('Seal leaks above 8 bar'): Issue Type: Specify a valid issue type. See jira_last_commit()` |
| 17 | user name that is not unique, or unknown | `UPDATE issues.assignee: no active user is named 'Nobody Of That Name'. Write {'id': '<account id>'}; the ids are in the table users` (or `2 active users are named ...`) |
| 18 | formatting would be lost | `UPDATE issues.description: the text of DEV-4 has formatting (lists, links, mentions, ...) that plain text would delete. Nothing was staged. Attach with RICH_TEXT 'adf' to write the document, or SET jira_overwrite_formatting = true` |
| 19 | changed by somebody else meanwhile (row's `error_message`) | `not sent: since this statement read SUP-7, its status changed from 'In Progress' to 'Done'` (or `its description was changed`) |

The ATTACH in 10 to 12 repeats every option of the present one (`PROJECTS`, `RICH_TEXT`) in this order: a copied line must not widen what the user had
limited. 12 is about `jira_request`, which `PROJECTS` does not bind, but repeats it all the same.

Also with fixed texts: `status` in an INSERT (`INSERT issues.status: a new issue starts in the first status of its workflow. Leave status out and
UPDATE it after COMMIT`), an unknown secret, the used-up quota, a lost answer, a wrong ATTACH option, a search with `warnings`, issues that Jira could not deliver, an id with another name (§8). DuckDB's own
cast errors come before the extension is asked; the README explains them (§4).

## 13. Measurements still needed

On the test project, through `guard.py`. "First" is the slice that must not start without the answer. M-13, M-14, M-15 and M-21 need something from the user
(another login, an app, or a changed profile).

| # | First | Question | Request |
|---|---|---|---|
| M-2 | 1 | Ids per page, time per page; time and size of `bulkfetch` with 100, 200, 1000 issues, with and without rich text | the same on at least 1000 issues, 1, 2, 4 and 8 at a time |
| M-11 | 1 | Issues edited, deleted or moved to another project while paging in `ORDER BY created ASC, key ASC` | `search/jql` in pages of 10, changes in between: gaps, repetitions |
| M-12 | 1 | Does every answer name the user (`X-AACCOUNTID`)? | headers of `search/jql`, with a right and a wrong token |
| M-3 | 2 | `statusCategory` by id | `statusCategory IN (1, 2, 4)` against the values returned; `/jql/parse` |
| M-4 | 2 | Is `resolution IS EMPTY` true exactly where it is null? | search, before and after a transition to Done and back |
| M-16 | 2 | `sprint = <id>`: does it find past sprints? Is `sprint IN openSprints()` exactly "a sprint with state `active`"? | both against the field `sprint`, with a future, an active and a closed sprint |
| M-21 | 2 | Names in another language: do `/status`, `/issuetype`, `/priority/search`, `/resolution/search` and an issue show the same name? Is the id of every issue's status in `/status`? | the test user set to German, one translated status and resolution, and one status whose real name is another's translation; `status = "Fertig"`, `status = "Done"`, `status IN (<ids>)` |
| M-22 | 2 | Does `/users/search` list everybody an issue can show, with the same name: inactive, apps, customers of a service desk? | the list against `assignee`, `reporter`, `creator` of all test issues |
| M-23 | 2 | Does `/jql/parse` complain about every unknown value: account id, parent, select option, component, version? And what does `IN` with one unknown and one known value find? | one query per field |
| M-8 | 4 | How many comments and worklogs come inside an issue? | `bulkfetch` with `comment`, `worklog` on an issue with 120 and 25 |
| M-9 | 4 | What moves `updated`? | read it after: comment added, edited, deleted; worklog; link; sprint; attachment; version renamed |
| M-17 | 3 | How does paging of `/users/search` end, and what comes without the right? | `startAt` 0, 50 and behind the end |
| M-19 | 4 | Pages of the bulk changelog | `changelog/bulkfetch` with `maxResults=10` on an issue with 25 changes |
| M-20 | 3 | Sprints of a team-managed board (`simple`) | `/board/<id>/sprint` with sprints switched on and off |
| M-13 | 5 | Service account: Bearer at the gateway, `/_edge/tenant_info`, wrong token, scopes for the Agile API | `/myself`, `search/jql`, `/board` through the gateway |
| M-14 | 5 | Browser login: PKCE, rotation, `localhost` as redirect, and the gateway's answer to an expired token: the library renews after a 401, not after a 403 | one login by hand, one refresh |
| M-5 | 6 | The marker: properties of a create, of a comment and of a worklog; how long until a search shows the issue with it | `issue/bulk`, `/comment`, `/worklog` with `properties`; `search/jql` with `properties=["duckdb-jira"]` |
| M-6 | 6 | `notifyUsers=false` without the right: refused (status, text), parameter ignored, or edit ignored? The same for a worklog. With the right: are there really no mails? | `PUT /issue/<id>?notifyUsers=false` as a normal user, then read |
| M-7 | 6 | `returnIssue=true` | `PUT /issue/<id>?returnIssue=true`: status, body, are the values the stored ones |
| M-10 | 6 | Transitions with required fields; `transition` inside a create; `sprint` as a number in an edit | `GET transitions?expand=transitions.fields`; `issue/bulk` with `transition` |
| M-15 | 6 | Hidden issues and fields; edit and delete without the right | second user: search, `bulkfetch`, `/field`, `PUT`, `DELETE` |
| M-18 | 7 | A moved issue: id, `updated`, old key in JQL and `bulkfetch` | move by hand between two test projects |
| M-25 | 7 | From 11 January 2027 `WAS` and `CHANGED` look back one year by default *(doc)*. Is an older range an error, a warning, or silently shorter? | `status CHANGED AFTER "2025-01-01"` |
| M-1 | 8 | Can a page token go on with other `fields` and `maxResults`? | `search/jql` with `fields=[summary]`, 10; then its token with `fields=[id]`, 5000 |
| M-24 | 8 | Is `ORDER BY created DESC` right to the minute? (proposed Top-N) | the test issues, among them 100 of one minute |

If a measurement of slice 2 cannot be made in time, its filter is not sent, and the slice goes on. Only M-11 can change the design of a scan.
The second user with few rights (M-6, M-15) is set up when writing is built. Until then the reading part of `limited_user` is "mock-verified, site open"; the read-only
release does not wait for it.

## 14. Slices

Each slice: story red, then unit, mock and live tests, both DuckDB lines, loadable in a stock CLI, sanitizers.

**Stories grow.** A story file holds its final text from the start. Parts that need a later slice stand between the comment lines `#= from slice 3` (or
`#= only slice 1-2`) and `#= end`. `scripts/story_slice.py` copies the stories without them for the slice named in `test/sql/SLICE`. Whoever starts a slice raises the number, and the new parts are its
first red. After slice 7 the marks go.

| # | Slice | Stories | Unit and mock | Live |
|---|---|---|---|---|
| 0 | Build for both lines with `datazoo-http` and `duckdb-compat`; all headers of §15 with stubs; story runner; the contract guard as a **proxy on loopback**; spike S-1 | loads, version | guard as proxy | guard refuses a foreign project |
| 1 | `api_token`, `jira_ping`, ATTACH, fields, `issues` (ways A and C), `jira_describe`, `jira_refresh_metadata`, `jira_adf_text`, `RICH_TEXT 'adf'` for reading, `jira_conversion_failures`, `jira_request` GET | `first_five_minutes`, `quality_engineer` | blocks, bitmap, decoding of each kind; revoked login, dropped, 429, missing and repeated ids, `issueErrors`, `warnings`, `PROJECTS` on every way | M-2, M-11, M-12 |
| 2 | Filters, `jira_query`, way B, `jira_approximate_count` | `support_lead` | rows equal with pushdown on and off for random filters | M-3, M-4, M-16, M-21 to M-23 |
| 3 | `projects`, `users`, `versions`, `components`, `boards`, `sprints` | `scrum_master`, `limited_user` (reading) | paging, boards without sprints, 403 | M-17, M-20 |
| 4 | `comments`, `worklogs`, `changelog`; README as a test, community descriptor. **Read-only release** | `flow_analyst` | issues with more comments than fit; both changelogs | M-8, M-9, M-19 |
| 5 | Spike S-2; `service_account`, `oauth_client_credentials`, `oauth_authorization_code`, `jira_login` | logins in `mock/e2e` with a stock CLI | OAuth endpoints of the mock; §11 | M-13, M-14 |
| 6 | Writes, `jira_last_commit`, transitions, comments, worklogs, deletes, writing `jira_request`, `RICH_TEXT 'adf'` for writing | `team_writes`, `workflow_rules`, `bulk_import`, `limited_user` (writing) | flush as a pure state machine; workflows with no, one and several ways; both answers to a silent edit without the right; changes between staging and COMMIT; every row of the lost-answer table | M-5, M-6, M-7, M-10, M-15 |
| 7 | `jira_sync` (may come before 6) | `mirror_a_project`, `nightly_mirror` (with 6) | lag, clock change, moved, deleted, guard, two runs at once, a change during a load longer than the overlap, lost permission, `issueErrors` for a missing id | M-9, M-18, M-25 |
| 8 | Performance: first page with rows, block sizes, streams, parallel PUTs, Top-N if agreed; `docs/perf.md`; Claude Code skills | all, with async on and off | 100,000 and 1 million issues at 0, 50 and 200 ms | M-1, M-2, M-24 |
| 9 | Data Center | stories against the mock's Data Center mode | REST v2 | open until there is a token |

**Data Center, prepared from slice 1:** one interface `SiteApi` builds requests; nothing else knows a path. Differences: REST v2; `/search` with
`startAt` and `total`, without tokens or `bulkfetch`, so pages carry the fields and repeated ids are dropped; rich text is wiki text; a user's `id` is the user key; a wrong token is a
401 and bad JQL a 400, so the checks for silence are off; changes come with `expand=changelog`.

What the mock lacks, by the slice that needs it:

| Slice | Mock |
|---|---|
| 1 | fault `issue_errors` (these ids are left out of `issues` and listed in `issueErrors`, `times` times); a control that moves an issue to another project or renames a field between two requests |
| 2 | `statusCategory`, `openSprints()`, `/priority/search`, `/resolution/search`; `Compiler.resolve` must not know hidden projects (today `/jql/parse` accepts `project = HR` for the agent); a user language with translated names, and a name that is one status's translation and another's original |
| 3 | a third board (`simple`), more projects and users than one page, `/users/search` without the right |
| 4 | comments and worklogs in DEV (today only SUP has some, so `flow_analyst` would compare nothing with nothing); limits for comments inside an issue; paging of the bulk changelog |
| 6 | `returnIssue`, `properties` in creates, comments, worklogs and searches; `/mypermissions`; three answers to `notifyUsers=false` without the right; workflows per issue type with no, one and several ways |
| 5, 9 | gateway and OAuth; Data Center mode |

## 15. Work packages for slices 0 to 4

Rules for everybody:
- A package owns its files; nobody else changes them while it is open. To change an interface below, ask the coordinator first: the change goes into this document and the header in one commit.
- First the tests named here, seen red for the intended reason, then the code. Nothing is done with a skipped test.
- `CMakeLists.txt` collects `src/pure/*.cpp`, `src/ext/*.cpp` and `test/cpp/test_*.cpp` by itself, and package 0B registers every function and table once, with stubs. So a new
  file needs no change in a common one.
- **[S]** marks packages for a stronger model: concurrency, or a mistake would lose rows without an error. The others follow a pattern in ServiceNow, which is named.
- "Mock" packages are Python only, and all in `mock/mock_jira` and `mock/tests`: one implementer does them one after another, ahead of the slices.

### Order

| Wave | At the same time | Then |
|---|---|---|
| 0a | **0A** build · **0C** proxy and story tools · **0M** mock for slices 1 and 2 | |
| 0b | **0B** headers and stubs · **0D** spike S-1 · measurements M-2, M-11, M-12 through the proxy | slice 0 done |
| 1a | **1A** [S] · **1B** · **1C** [S] · **1F** · mock for slices 3 and 4 | |
| 1b | **1D** · **1E** [S] (against 1A to 1C) · measurements for slice 2 | **1G** [S] closes slice 1 |
| 2a | **2A** [S] · **2B** [S] · **2C** · **2F** | |
| 2b | **2D** [S] · **2E** | **2G** [S] closes slice 2 |
| 3 and 4 | **3A**, then **3B** · **3C**; beside them **4A** [S] · **4B** · **4C** | **4D** closes both and prepares the release |

Slices 3 and 4 share no file and can run side by side once slice 2 is closed. 3A can start with wave 2a, since it needs only slice 1.

### Slice 0

| Package | Files owned | Tests first | Notes |
|---|---|---|---|
| **0A** Build | `CMakeLists.txt`, `Makefile`, `extension_config.cmake`, `vcpkg.json`, `.gitmodules` and submodules, `src/ext/jira_extension.cpp`, `scripts/*.sh`, `test/sql/mock/load.test` | `load.test`: `LOAD`, `jira_version()` | Pattern: ServiceNow's files of the same name. The library is linked as `datazoo_http_duckdb`. The unit tests must still build without DuckDB: today's root `CMakeLists.txt` becomes `test/cpp/CMakeLists.txt`, `make unit_test` points there. Both lines: 2.0.1 and 1.5.6 |
| **0B** Interfaces | every header below, one stub `.cpp` per header, `src/include/jira_register.hpp`, `src/ext/jira_settings.cpp` | `test/sql/mock/settings.test`: each setting with its default and its limits | After 0A. A stub throws `NotImplementedException` naming the package; a table's stub adds nothing |
| **0C** Proxy, stories | `mock/contract/proxy.py`, `mock/contract/guard.py`, `mock/tests/test_proxy.py`, `test_contract_guard.py`, `scripts/story_slice.py`, `mock/tests/test_story_slice.py`, `test/sql/SLICE` | proxy: below | Python only |
| **0D** Spike S-1 | `src/ext/spike_*.cpp`, `test/sql/mock/spike_s1.test` | a virtual column `customfield_10035` that `SELECT *` leaves out and `WHERE` can use, through an attached catalog, on both lines | The result goes into `docs/decisions.md`; the code goes away |
| **0M** Mock | `mock/mock_jira/*`, `mock/tests/*` but the files of 0C | a pytest per line of the mock table in §14, slices 1 and 2 | One implementer, also for the later slices |

**The proxy** listens on loopback and sends to the site of `.env`.
- It replaces the login only if the token is the agreed placeholder `story-login`; any other login goes on unchanged, so the wrong-token story sees Jira's own answer. The SQL tests never see the token.
- `Guard` decides on every request. It parses the JQL with `mock_jira.jql_parse` and lets a search pass only if a term at the top level of its `AND`s is `project = X` or `project IN (id of X)`. Reads by id or key pass
  for issues that a passed search has listed; writes only for issues that a passed create has made. New reads: `/project/search` (for the error that lists projects; the names go to the test, not into a log), `/priority/search`, `/resolution/search`,
  `/users/search`, `/mypermissions`, `changelog/bulkfetch`, and comments and worklogs of listed issues.
- It puts the few issues there that the reading stories need, with the label of the run, and removes them. It logs method and path with numbers replaced, never content.
- Tests: a foreign project in an `OR`; `project = X` inside a `NOT` or an `OR`; an id nobody listed; the placeholder and a wrong token; nothing of an answer in the log.

### Interfaces

Namespaces are left out. `Request`, `Response`, `Origin`, `Policy`, `ExchangeParts`, `Authenticator`, `PagedScanOptions` are the library's (`datazoo::http`). "Pure" headers include no DuckDB header.

```cpp
// jira_columns.hpp (pure, exists; 1B): new kinds, because their types differ
//   STATUS {id,name,category}   ISSUE_TYPE {id,name,level}   SPRINT_LIST {id[],name[],state[]}
// BuildColumns leaves out statusCategory. FieldColumn stays.

// jira_ids.hpp (pure, 1A)
bool ParseIssueId(const std::string &text, uint64_t &id); // digits, no leading zero, at most 18
bool IsIssueKey(const std::string &text);
class IdSet { // compressed bitmap
public:
	bool Insert(uint64_t id); // false: was there already
	size_t Size() const;
	size_t Bytes() const;
};
struct ProjectScope { // PROJECTS of an ATTACH; empty: all projects
	std::vector<std::string> ids, keys;
	bool Allows(const std::string &project_id) const;
	std::string Condition() const; // "project IN (10000, 10001)", empty if all
};

// jira_page_cursor.hpp (pure, exists; 1A): a page without a token and without isLast = true is an error

// jira_answers.hpp (pure, 1A): what search/jql and bulkfetch bring. False with an error text.
struct ListedPage {
	TokenPage page;
	std::vector<std::string> ids;
	JsonDoc doc {nullptr, duckdb_yyjson::yyjson_doc_free};
	std::vector<duckdb_yyjson::yyjson_val *> issues; // for Listed and way B; NOT bound by PROJECTS: the reader checks that
};
bool ReadListedPage(const std::string &body, ListedPage &out, std::string &error); // "warnings" are an error

enum class Asked { IDS, KEYS };
struct FetchedPage {
	JsonDoc doc {nullptr, duckdb_yyjson::yyjson_doc_free};
	std::vector<duckdb_yyjson::yyjson_val *> issues; // each once, inside the scope, in the order asked for (KEYS: as they came)
	std::vector<std::string> again;                  // named in issueErrors: not gone
	std::string why;                                 // Jira's first message for them
	size_t gone = 0, outside = 0;                    // in neither list; of another project
};
//! `body` is moved from. A strange or repeated id is an error for IDS.
bool ReadFetchedPage(std::string &&body, const std::vector<std::string> &asked, Asked how, const ProjectScope &scope,
                     FetchedPage &out, std::string &error);

// jira_blocks.hpp (pure, 1A)
struct BlockRule { size_t first, most; };                                    // 1000/1000, 200/1000 or 100/100
BlockRule RuleFor(const std::vector<FieldColumn> &columns);
size_t NextBlock(const BlockRule &rule, size_t issues_seen, size_t bytes_seen); // aims at 8 MB
//! The work of one block: what is still to be asked for. Halves, and asks again in tenths and then alone.
class BlockPlan {
public:
	BlockPlan(std::vector<std::string> ids, size_t size);
	std::vector<std::string> Next();                 // empty: done
	bool Halve();                                    // false: a single issue is left
	bool Again(const std::vector<std::string> &ids); // false: asked for three times already (first, in a tenth, alone)
};

// jira_site_api.hpp (pure, 1C): the only place that knows paths. Reads are marked Repeat::SAFE.
enum class SiteList { STATUSES, ISSUE_TYPES, PRIORITIES, RESOLUTIONS, PROJECTS, USERS, BOARDS };
struct SearchRequest {
	std::string jql, token;
	std::vector<std::string> fields, reconcile;
	size_t max = 5000;
};
class SiteApi {
public:
	virtual ~SiteApi() = default;
	virtual Request Myself() const = 0;
	virtual Request Fields() const = 0;
	virtual Request List(SiteList what, size_t start_at) const = 0;
	virtual Request Search(const SearchRequest &search) const = 0;
	virtual Request Fetch(const std::vector<std::string> &ids_or_keys, const std::vector<std::string> &fields) const = 0;
	virtual Request CheckJql(const std::vector<std::string> &queries) const = 0;
	virtual Request Count(const std::string &jql) const = 0;
	virtual Request OfProject(const std::string &project_id, bool versions, size_t start_at) const = 0; // or components
	virtual Request Sprints(const std::string &board_id, size_t start_at) const = 0;
	virtual Request OfIssue(const std::string &issue_id, bool comments, size_t start_at) const = 0; // or worklogs
	virtual Request Changelogs(const std::vector<std::string> &issue_ids, const std::vector<std::string> &field_ids,
	                           const std::string &token) const = 0;
	virtual Request Raw(const std::string &method, const std::string &path, const std::string &body) const = 0;
};
std::unique_ptr<SiteApi> CloudApi(const Origin &origin);

// jira_request_rules.hpp (pure, 1F)
enum class Access { READ_ONLY, WRITABLE, ALLOW_DELETE };
std::string PathMistake(const std::string &path); // empty: may be used at all
bool MaySend(Access access, const std::string &method, const std::string &path);

// jira_site.hpp (1C): one login on one site, shared by all catalogs of the DuckDB instance that use it
struct Credentials { std::string secret_name, provider, email, token; Origin origin; };
struct Myself { std::string account_id, name, time_zone, locale; };
class Site {
public:
	const Credentials &Login() const;
	const SiteApi &Api() const;
	//! One request until it is answered, for metadata: cancellable, checks external access. An answer that is not 2xx throws
	//! jira_error's text with the advice for its kind.
	Response Send(ClientContext &context, const Request &request);
	Myself Me(ClientContext &context, bool fresh = false);          // kept for jira_metadata_ttl
	void ProveLogin(ClientContext &context);                        // asks /myself now; error 5
	void CheckAnswer(const Response &answer) const;                 // X-Seraph-LoginReason; any thread
	PagedScanOptions ScanOptions(ClientContext &context);           // parts, policy, login, redactor, owner, streams
};
shared_ptr<Site> SiteOf(ClientContext &context, const string &secret_name);
string FindSecret(ClientContext &context, const string &attach_path); // by host; none or several: an error

// jira_decode.hpp (1B)
enum class RichText { TEXT, ADF };
LogicalType TypeOf(FieldKind kind, RichText rich_text);
//! Writes one field of one issue. False: the value did not fit its type; it is NULL then and counted.
bool DecodeField(duckdb_yyjson::yyjson_val *value, FieldKind kind, RichText rich_text, Vector &out, idx_t row);

// jira_metadata.hpp (1D): immutable once published, replaced as a whole
struct Metadata {
	vector<FieldColumn> columns; // issues; "id" and "key" first
	vector<LogicalType> types;
	uint64_t generation = 0;
};
shared_ptr<const Metadata> MetadataOf(ClientContext &context, Site &site, RichText rich_text, bool fresh = false);

// jira_catalog.hpp (1D)
struct AttachOptions {
	Access access = Access::READ_ONLY;
	ProjectScope projects;
	RichText rich_text = RichText::TEXT;
};
struct Attached { shared_ptr<Site> site; AttachOptions options; string name; };
Attached AttachedAs(ClientContext &context, const string &catalog); // throws if it is no Jira catalog
//! ATTACH '<site>' AS <name> (TYPE jira, SECRET j, ...), with every option of the present one
string SuggestAttach(const Attached &present, const string &name, Access access);

// jira_register.hpp (0B): called once each by jira_extension.cpp
struct TableSpec {
	string name;
	vector<string> columns;
	vector<LogicalType> types;
	std::function<unique_ptr<FunctionData>(ClientContext &, const Attached &)> bind;
	std::function<TableFunction()> function;
};
void AddProjectTables(vector<TableSpec> &out);  // 3A projects, users
void AddReleaseTables(vector<TableSpec> &out);  // 3B versions, components
void AddBoardTables(vector<TableSpec> &out);    // 3C boards, sprints
void AddCommentTables(vector<TableSpec> &out);  // 4A comments, worklogs
void AddChangelogTable(vector<TableSpec> &out); // 4B
// and void Register<X>(ExtensionLoader &) for: Secrets, Settings, Catalog, Ping, Describe, Request, Query, Optimizer, TextFunctions

// jira_issue_scan.hpp (1E, 2D)
enum class Way { BY_ID, SEARCH, LIST_AND_FETCH };
struct IssueScanBind : public TableFunctionData {
	Attached attached;
	shared_ptr<const Metadata> metadata;
	Way way = Way::LIST_AND_FETCH;
	JqlParts jql;                         // the user's, in jira_query
	vector<string> conditions;            // Translation::jql of what is sent; PROJECTS is added by the scan
	vector<string> ids_or_keys;           // BY_ID
	Asked asked = Asked::IDS;
	bool nothing = false;                 // no row can match: no request
	bool keep_order = false;              // jira_query with ORDER BY
	idx_t limit = DConstants::INVALID_INDEX; // a hint
};
unique_ptr<IssueScanBind> BindIssues(ClientContext &context, const Attached &attached);
TableFunction IssueScan();

// jira_listing.hpp (1E): used by issues, comments, worklogs and changelog
//! Lists ids by search/jql and makes a range of each block. Repeated ids, warnings, loops and empty pages are dealt with here.
class IssueListing : public RangeListing {
public:
	struct Listed { std::string id, key, project_id, project_key; }; // key and project only if asked for: 100 per page then
	using MakeRange = std::function<std::unique_ptr<PageSource>(std::vector<Listed> block)>;
	IssueListing(shared_ptr<Site> site, SearchRequest first, ProjectScope scope, BlockRule rule, MakeRange make);
	bool SawEmptyPage() const; // the scan proves the login at its end
};
```

```cpp
// jira_filter.hpp (pure, exists; 2A)
enum class PredOp { EQ, LT, LE, GT, GE, IN, NOT_IN, IS_NOT_NULL, IS_NULL, HAS_ELEMENT, AND, OR, OTHER };
enum class FieldPart { VALUE, ID, KEY, NAME, CATEGORY, STATE };
struct SiteFacts { // whatever is empty is unknown, and what needs it is refused
	UtcOffsetAt offset_at;
	//! All ids that show `name`; false if there is none or the list is not certain (language, rights).
	std::function<bool(const std::string &field_id, const std::string &name, std::vector<std::string> &ids)> ids_of;
	std::function<bool(const std::string &key, std::string &id)> project_id;
	bool empty_resolution = false, open_sprints = false, past_sprints = false; // M-4, M-16
};
struct Translation {
	Pushed pushed = Pushed::REFUSED;
	std::string jql;
	bool check = false;   // ask /jql/parse before it is sent
	bool nothing = false; // no row can match
};
Translation Translate(const Pred &pred, const SiteFacts &facts);
//! Error 8 for a category that is none; empty if all is well. Looks into AND and OR.
std::string FindMistake(const Pred &pred, const std::string &column);

// jira_pushdown.hpp (2B)
//! A bound filter as Pred: struct members, IN, BETWEEN, list_contains, integer casts on ids; both DuckDB lines. OTHER for the rest.
Pred ToPred(const Expression &filter, const LogicalGet &get, const Metadata &metadata);
//! Error 9, before DuckDB's optimizer: NULL tests on list columns in filters that stand on the scan itself.
void CheckListNulls(LogicalOperator &plan);

// jira_names.hpp (2C)
class SiteNames { // per Site; lists younger than 60 s are used again
public:
	SiteFacts Facts(ClientContext &context, Site &site, const vector<Pred> &filters); // loads only the lists these need
	//! Which of the terms Jira can resolve; the verdicts are kept for jira_metadata_ttl.
	vector<bool> Check(ClientContext &context, Site &site, const vector<string> &terms);
	void Clear(); // jira_refresh_metadata
};

// jira_list_scan.hpp (3A): tables that are pages by startAt
struct ListTable {
	//! First requests, one range each: per project, per board, or one.
	std::function<vector<Request>(ClientContext &, const Attached &, const vector<string> &only)> starts;
	std::function<Request(const Request &before, size_t start_at)> next;
	string array;  // the member that holds the rows, empty: the answer is the array
	string filter; // the column whose =, IN choose `only`: project_key, board_id
	std::function<void(duckdb_yyjson::yyjson_val *row, DataChunk &out, idx_t at)> decode;
	bool skip_refused = false; // boards without sprints
};
TableFunction ListScan(shared_ptr<const ListTable> table);
```

### Slice 1

What 1A found, for the others:
- **1E:** for keys, `ReadFetchedPage` drops an issue that comes twice only within one answer. The scan needs one `IdSet` over all its answers: `OLD-1` and `NEW-7` can be in different blocks.
- **1E:** `TokenPageCursor` compares a page only with the one before. The listing fails if a page that is not empty brings no new id: pages that alternate would never end.
- **2D:** the rows of a search page are not checked against `PROJECTS`; way B does that itself.
- **2E:** issues that are asked for again come last. A block is put into the listed order after its last request, not after each.
- **1B:** numbers beyond 64 bits or a double are raw values of yyjson (`yyjson_is_raw`).
- `ProjectScope` throws if it has keys but no ids: 1D fills in both, or none.

| Package | Files owned | Tests first |
|---|---|---|
| **1A** Ids, answers, blocks **[S]** | `jira_ids`, `jira_answers`, `jira_blocks`, `jira_page_cursor` in `src/pure`; their tests in `test/cpp` | `IdSet` against `std::set` on random ids, and its size; a page without token and `isLast`; `warnings`; `issueErrors` beside missing ids; a strange, a repeated id; `OLD-1` that brings `NEW-7`, and both in one request; a row outside the scope; a block that is halved, asked in tenths, then alone: every id is brought, gone or an error, in every random order of answers |
| **1B** Values | `src/pure/jira_columns.cpp`, `src/pure/jira_filter.cpp` (only the new kinds), `src/ext/jira_decode.cpp`, `test/cpp/test_columns.cpp`, `test/sql/mock/decode.test`, `conversion_failures.test` | each kind with value, null, missing member, wrong type; no `status_category`; `level`; rich text both ways; a number beyond DOUBLE. Pattern: `sn_decode.cpp`. The SQL tests turn green with 1E |
| **1C** Login and requests **[S]** | `src/pure/jira_site_api.cpp`, `src/ext/jira_secret.cpp`, `jira_site.cpp`, `jira_ping.cpp`, `test/cpp/test_site_api.cpp`, `test/sql/mock/ping.test`, `secrets.test`, `requests.test` | errors 1 to 3, 5; secret by host, none, two; `duckdb_secrets()` shows no token; every request's method, path, body and `Repeat`; `Retry-After: 90` waits 90 s with `jira_max_retry_wait = 120` and fails at once with 60; revoked in between; `enable_external_access = false`; two catalogs share one governor. Pattern: `sn_secret.cpp`, `sn_ping.cpp`; the library replaces `sn_http.cpp` |
| **1D** Catalog and fields | `src/ext/jira_catalog.cpp`, `jira_metadata.cpp`, `jira_describe.cpp`, `test/sql/mock/attach.test`, `metadata.test` | errors 4, 6 (3 and 300 projects), 10; the suggested ATTACH repeats `PROJECTS` and `RICH_TEXT` and can be run; a renamed field after `jira_refresh_metadata`; two threads that load at once; CREATE, ALTER, DROP. Pattern: `sn_catalog.cpp`, `sn_meta.cpp` |
| **1E** Scan **[S]** | `src/ext/jira_issue_scan.cpp`, `jira_listing.cpp`, `test/sql/mock/scan.test`, `scan_faults.test`, `projects.test` | the row count and ids equal the mock's; `streams` 1, 4, 16; every fault of the mock at the first, a middle and the last request: an error or all rows, never fewer; token revoked in mid-scan; an issue moved out of `PROJECTS` between listing and fetching; `key = 'HR-1'` with `PROJECTS ['DEV']`; `LIMIT 1` stops; Ctrl-C; the number of requests for 0, 1, 81 issues. The simple `key`/`id` filters of way A are here, on `=` and `IN` with texts |
| **1F** Small functions | `src/pure/jira_request_rules.cpp`, `src/ext/jira_request.cpp`, `jira_text_functions.cpp`, `test/cpp/test_request_rules.cpp`, `test/data/jira_operations.txt`, `test/sql/mock/request.test`, `adf.test` | the 262 POSTs and PUTs of the API document (method and path only, with the expected list beside each) against each `Access`; `..`, `//`, `%2f`, control characters; error 12. Pattern: `sn_functions.cpp` |
| **1G** Closing **[S]** | the stories of slice 1, `docs/decisions.md`, `docs/architecture.md` | no new code but fixes with a red test: stories on both lines, stock CLI, sanitizers, live through the proxy, a review |

### Slice 2

| Package | Files owned | Tests first |
|---|---|---|
| **2A** Translation **[S]** | `src/pure/jira_filter.cpp`, `test/cpp/test_filter.cpp`, `docs/decisions.md` | the table of §4, a line per test; one unknown name in an `IN` refuses all of it; two statuses of one name; negated categories contain 1; `OR` with a refused part; `nothing` inside `AND` and `OR`; error 8 for `=`, `<>`, `IN`, inside `OR`; property: a term is never sent if a `SiteFacts` member it needs is empty |
| **2B** Expressions **[S]** | `src/ext/jira_pushdown.cpp`, `jira_optimizer.cpp`, `test/sql/mock/pushdown_shapes.test` | each way to write a filter, on both lines, through the JQL in `EXPLAIN`; `id = 10042`, `id IN (1, 2)`, `CAST(id AS DOUBLE)`; error 9 on a scan, none after `LEFT JOIN ... IS NOT NULL`, none in `SELECT labels IS NULL`; prepared statements and variables. Pattern: `sn_expression.hpp`, `sn_scan.cpp` (`ToPred`), `sn_optimizer.cpp` |
| **2C** Lists and checks | `src/ext/jira_names.cpp`, `test/sql/mock/names.test` | German user: translated status and resolution, collision; a status created after the list was read, 61 s later; `/jql/parse` asked once for two equal queries; a user who may not browse users. Until 2A is there the tests look at the mock's request log |
| **2D** Ways A and B, proofs **[S]** | `src/ext/jira_issue_scan.cpp`, `jira_listing.cpp`, `test/sql/mock/ways.test`, `explain.test`, `count.test` | which way for which query, and its requests; `LIMIT 3` with a filter that DuckDB narrows; an empty answer with a token revoked just before, and within the last minute; `EXPLAIN` with nothing sent, with and without `PROJECTS`; `count(*)` |
| **2E** `jira_query`, estimate | `src/ext/jira_query.cpp`, `test/sql/mock/query.test`, `approximate_count.test` | error 7 for field, value, operator, syntax; `ORDER BY created DESC` alone, an empty text, `a = 1) OR (b = 2`; the order kept over several blocks with 4 streams; `WHERE` and `PROJECTS` on top; `warnings` |
| **2F** Differential test | `scripts/gen_differential.py`, `test/sql/mock/pushdown_differential.test` | random filters over every column: the rows with `jira_pushdown` on equal those with it off. Written by somebody else than 2A and from §4 only. Pattern: ServiceNow's file of the same name |
| **2G** Closing **[S]** | as 1G | as 1G, with M-3, M-4, M-16, M-21 to M-23 in `docs/assumptions.md` and as contract tests |

2D waits for 2A to 2C. 2E needs only slice 1 and 2C, so it can start as soon as 2C has `Check`.

### Slices 3 and 4

| Package | Files owned | Tests first |
|---|---|---|
| **3A** Lists, `projects`, `users` | `src/ext/jira_list_scan.cpp`, `jira_project_tables.cpp`, `test/sql/mock/lists.test` | more rows than a page; a row that moves between pages is there once; paging ends at an empty page, not at a short one; 403; `PROJECTS`; `jira_describe` for these tables |
| **3B** `versions`, `components` | `src/ext/jira_release_tables.cpp`, `test/sql/mock/releases.test` | per project; `project_key =`, `IN` ask only these; dates |
| **3C** `boards`, `sprints` | `src/ext/jira_board_tables.cpp`, `test/sql/mock/boards.test` | a kanban board is skipped, another 400 is not; a sprint on two boards is one row; `board_id = 1` as a number |
| **4A** `comments`, `worklogs` **[S]** | `src/ext/jira_comment_tables.cpp`, `test/sql/mock/comments.test` | more than fit into the issue, also of a deleted issue in the middle; a comment added between the two requests is there once; `issueErrors`; `issue_key = 'HR-1'` with `PROJECTS`; the numbers of requests |
| **4B** `changelog` | `src/pure/jira_changelog.cpp`, `src/ext/jira_changelog_table.cpp`, `test/cpp/test_changelog.cpp`, `test/sql/mock/changelog.test` | both shapes of J-22; an issue whose history is spread over pages; `field_id` sent, `field` not; keys from the listing |
| **4C** README | `README.md`, `scripts/run_readme.py`, `run_readme_tests.sh` | every example and every row of the tables in §4 runs. Pattern: ServiceNow's scripts |
| **4D** Release **[S]** | the stories of slices 3 and 4, CI files, the community descriptor | as 1G; both lines in a stock CLI; live. The reading part of `limited_user` is "mock-verified, site open" |

## 16. Not built

Attachments as bytes, versions, sprints and boards as writable tables, issue links as a table (they are a JSON column), changing or deleting comments and worklogs, moving issues, Jira
Service Management. `jira_request` reaches most of them.
