# Design: `jira_sync`

Status: reviewed and revised 2026-12-25; the interfaces (package S1), the mock (S2), the decisions without DuckDB (S3), the internal connection (S4) what is asked of Jira besides the scans (S5), the store (S6), the report of the scans (S9) and the run for all five tables (S7, S8) are there. It replaces §9 of [duckdb-layer.md](duckdb-layer.md). The
model is `servicenow_sync` (`sn_sync.cpp` and `sn_internal.*` in duckdb-servicenow). J-x: [assumptions.md](../assumptions.md).
M-x: a measurement, §7. `jira_sync` never writes to Jira.

## In short

```sql
CALL jira_sync('j', 'issues', target := 'lake.main.issues', query := 'project = SUP', fields := ['summary', 'status']);
```

- One run brings one target table up to date, in one transaction, and commits on its own. Every run does three things:
  1. **reads what changed**: issues with `updated >= watermark - overlap`;
  2. **compares ids**: what is no longer listed is removed after two proofs; what is listed but not mirrored is fetched;
  3. every 7 days **reads everything again**, a safety net for a search that was far behind and for the little that Jira changes without moving `updated`.
- `issues`, `comments`, `worklogs`, `changelog` and `links` can be mirrored. The short lists cannot: one line of SQL copies them (§3).
- Jira is read first, into temporary tables. The transaction on the target starts only when everything is there and nothing speaks against it.
- What Jira merely did not answer is never taken for deleted, and never forgotten: it is read again by the next run.

## 1. Parity with `servicenow_sync`

| Feature | Jira | Why, or how |
|---|---|---|
| **Call**: `catalog, table, target :=` | same | `db.schema.table`, `db.table` or `table` |
| `query` | different | JQL, checked by Jira's strict parser before the target is touched (ServiceNow's is not checked). `ORDER BY` in it is refused. For the other tables it chooses their issues |
| `fields` | same | column names. Always mirrored: `id`; for `issues` also `key` and `updated`, for the others `issue_id`, for `links` also `linked_issue_id` |
| `deletes := 'auto'`, `'none'` | same words | `auto` compares ids; `none` keeps deleted issues, but still removes those that left the query |
| `'audit'`, `'reconcile'` | do not apply | no log of deletes to read; `auto` compares in every run already. Both are refused with that text |
| `overlap`, default 1 hour, not negative | same | a `note` below 10 minutes, as the search was seen 2 to 6 minutes behind (J-34) |
| `full := true` | same | drops the mirror and loads it anew, also with another binding; generation + 1. It has no guard, but one that would leave nothing needs `accept_empty` |
| `max_delete` | different | only for issues that are **gone** (§4). Those that left the query need no consent |
| – | **new**: `accept_missing_projects := ['SUP']`, `accept_empty := true` | a project that is no longer visible or not in `PROJECTS` any more, or a mirror that would end empty, needs its own consent. No number gives it. Projects by key, or by id where a key means two of them |
| `reconcile_every` | different | default `INTERVAL 0`: every run, as ids are cheap. NULL: only with a refresh |
| – | **new**: `refresh_every`, default 7 days | reads every row again and applies the differences, in place. NULL: never |
| **Output**: `run_id, target, mode, rows_read, inserted, updated, unchanged, left_query, deleted, restored, deletes_by, watermark, duration, conversion_failures, note` | same names, order and types | `mode` also `refresh`; `deletes_by` is `reconcile` or `none`. Counts are rows of the target; the guard counts issues |
| **State** `_servicenow.sync_state` | same, other columns | `_jira.sync_state`, §4 |
| `_servicenow.sync_runs` | same | `_jira.sync_runs` |
| – | **new**: `_jira.sync_issues` | which issues a mirror covers, and which are to be read again |
| **Safety**: refused inside `BEGIN` | same | text in `mirror_a_project.test` |
| Nothing happens in bind, `EXPLAIN`, `PREPARE` | same | and everything is *checked* when the run starts, because DuckDB 1.5 binds a macro with placeholders. ServiceNow checks the target in bind |
| Target in a catalog of the same service refused | same | |
| Bound to instance, user, table, query, fields | same, plus `PROJECTS` and `RICH_TEXT` | the user is the account id, so a new token changes nothing. `PROJECTS` can grow, and shrink with consent (P-4) |
| A foreign table is never adopted or dropped | same | |
| State found by the full name of the target | different | by schema and table: the state lies in the same database, which can have another name next time (`sn_sync.cpp:397` has the alias in the key) |
| An emptied target is loaded in full | different | whenever the target has not the number of rows that the last run left, the run is a refresh with a `note`. That also brings back single rows |
| Watermark capped by the server's clock, never lower | same, but a run that reads everything sets it anew, so a wrong one heals | the clock is `Date` of a fresh `/myself`, before any listing |
| Without a readable server clock | different | an error; ServiceNow takes the local clock (`sn_sync.cpp:447-449`), which can run ahead |
| Removal guard, max(5 %, 100 records) | different | max(5 %, 20 **issues**), never all; two proofs; the project must still be visible |
| Two runs at once: a claim in a short transaction; stale after 6 hours; setup retried after a race | different | the claim is renewed once an hour and stale after 3 hours without that; checked again before the commit |
| Failed run: target and state unchanged, claim released, row in `sync_runs` | same | |
| Refused run: no row in `sync_runs` | same | also no schema `_jira` after a refused first run. ServiceNow creates its own before its first request (`sn_sync.cpp:418`) |
| Ctrl-C | same, but not in the middle of a `COMMIT` | ServiceNow forwards it there (`:665`), so a run that did commit could be logged as failed |
| `max_execution_time` (2.0) | different | stops the run too; ServiceNow's watcher asks `IsInterrupted()`, which misses it (`sn_internal.hpp:86`, `datazoo-http/src/http_duckdb/query.cpp:63`) |
| DuckLake: no primary key, tested in the stock CLI only | same | two snapshots per run, one more per hour, more on the first. Parallel mirrors in one lake collide on `sync_state` (P-24) |
| A field added at the source | different | the column is added and the run becomes a refresh; ServiceNow reads the table once more for it. Same cost |
| A field gone | different | the old values stay in **every** row. In ServiceNow a record that is read again loses its value; here the refresh would wipe the whole column (P-22) |
| A changed type stops the run | same | |
| A renamed label | does not apply there | the mirror's column keeps its name (P-8) |
| External access off | same | `enable_external_access` is global; the first request comes before anything is created. ServiceNow has no test for this on a mirror; Jira gets one |
| Caller's settings copied | different | `jira_allow_insecure_loopback`, `jira_ca_cert_file`, `jira_max_retries`, `jira_max_retry_wait`, `jira_max_streams`, `jira_metadata_ttl`, and `TimeZone`, which nothing reads today. **`jira_pushdown` is always on** (P-1) |

## 2. Problems in §9, and what the review found

Line numbers are of main at 4989080. "§9" is `duckdb-layer.md:418-444`. P-10 (the lists) is gone with the lists.

### A row could be removed wrongly

| # | Problem | Evidence | Fix |
|---|---|---|---|
| **P-1** | Reading by id does not lag, but with `SET jira_pushdown = false` the same SQL becomes a search, which does. | `jira_issue_scan.cpp:382-395` | The internal connection has it on; the proofs are C++, not SQL |
| **P-3b** | **Child tables would lose rows on one proof.** All rows of a changed issue are replaced by what comes. An issue that Jira left out and one without comments look the same: no rows. | `page.gone` is a number that nobody reads (`jira_answers.cpp:283`); an issue that moved out of `PROJECTS` is dropped the same way (`:254`) | The scans write down the ids that did not come (`jira_unread.hpp`, package S9). These issues keep their rows and go through both proofs |
| **P-4** | The binding lacks `PROJECTS`. The same call through an ATTACH with fewer projects would remove the others' issues. | §9 lists "site, user, query and fields" | Bind the project *ids*, and `RICH_TEXT`, which changes types. Projects that are missing need `accept_missing_projects` (E26), not `full := true`, which has no guard; then their issues go, archived or not, and the binding is the smaller list. New ones: a refresh, and the binding grows. With no project in common, or between all projects and some, it is another mirror (E17) |
| **P-5** | "Checked against the query once more" asks the same lagging index again. | J-34 | With `reconcileIssues`, 50 at a time: right at once (J-75, J-76). `SearchRequest::reconcile` exists and nobody uses it |
| **P-5b** | A missing id is taken for a deletion. That `issueErrors` always names what could not be delivered is not checked. | J-35 | Two proofs: missing in `bulkfetch` *and* in the reconciled search. If they disagree, the issue stays |
| **P-6** | Lost permission looks like deletion, and one number for everything makes the guard useless: a query such as `sprint IN openSprints()` rightly loses most of its issues every two weeks, so its owner sets `max_delete := 1000` for good. | `sn_sync.cpp:611`; J-27 not checked | Issues that left the query are not guarded, but counted in `note`, after the query was parsed once more: a sprint or field that it names may be gone. The guard is for gone issues. A project that is not visible any more, or a mirror that would end empty through a loss, need a consent of their own. Losses are counted by project id, as a key can belong to a new project. Issue security stays undetectable; the docs say so |
| **P-6b** | The project of a removed row is not known in a mirror with `fields := ['summary']`. | §9: only `id`, `key`, `updated` are always mirrored | `project_id` in `_jira.sync_issues` |
| **P-6c** | The list of visible projects may contain some that the user only administers. | `/project/search` is asked without `action` (`jira_site_api.cpp:123`); J-77 not checked | `action=browse`, and archived ones too |
| **P-7** | The history of an issue could be wiped: `changelog/bulkfetch` names no errors at all. | `AcceptChanges` in `jira_changelog_table.cpp` notices only issues that were not asked for | History only grows. A change that comes is replaced as a whole; one that does not come stays as long as its issue. If Jira brings fewer changes than the mirror has, or none, the issue is asked for once more in the same run |
| **P-23** | An archived project vanishes from every search: the check of projects would stop the nightly run for all projects. | J-59; J-78 not checked | Issues of an archived project stay as they are, with a `note`; so does a single archived issue, if Jira tells that it is one (M-33) |

### A change could be missed

| # | Problem | Evidence | Fix |
|---|---|---|---|
| **P-2** | "Date of the first listing answer" cannot be had: scans do not hand out headers. | `ListedPage` in `jira_answers.hpp` | `Date` of the fresh `/myself` at the start. It is earlier than any listing, and never later than an `updated` that comes after it (J-74) |
| **P-3** | "In the mirror" is not known for child tables: an issue without comments has no row, so each run would read it again. | §9, "Comparison of ids" with "Child tables" | `_jira.sync_issues` |
| **P-3c** | An issue whose answer is missing once would not be read again, as the watermark passes it. | as P-3b, also for `issues` | `read_again` in `_jira.sync_issues`; the next run reads it whatever its `updated` says |
| **P-9** | `deletes := 'none'` also turns off the only thing that finds issues which left the query. | §9, two bullets | As ServiceNow: without a comparison, the mirrored issues of the *window* that the query did not bring are checked. The table in §3 says what waits for a refresh |
| **P-11** | A change that the index shows only after more than the overlap is missed: the id is there. | J-34: "a bound is unknown" | An issue that the proofs find although it was not listed is read again by its id in the same run. The rest: `refresh_every` |
| **P-12** | Child tables rely on `updated`. | J-47; now J-72, J-73 | Measured since: nearly everything moves it. See below |
| **P-14** | An issue that a lagging filter returned although it no longer matches is mirrored. | J-34 | None: the next comparison removes it. Documented |
| **P-22** | **The refresh would wipe the column of a removed or hidden field**, and one that comes back would stay empty, as its column exists already. | §9; ServiceNow reads nothing twice, so it cannot happen there | The column is left out of comparison and update. Its return counts as added and makes the run a refresh. N5 in every run: with `fields := ['points']` the name goes on meaning the old column, even if a new field is called that now |

### Two runs at once

| # | Problem | Evidence | Fix |
|---|---|---|---|
| **P-13** | Our transaction on the target begins after the reading, so after a claim that was taken over meanwhile: nothing in the database would stop the first run. | tried on DuckDB 1.5.6 and 2.0.1: such an UPDATE goes through | The state is updated `WHERE run_id = <mine>`; no row means that the run fails |
| **P-13b** | A load of 7 hours in an hourly job would be robbed of its claim, start anew and be robbed again. | `sn_sync.cpp:161` | A thread renews the claim once an hour, and stops the run early if it is lost |
| **P-24** | In one DuckLake, two mirrors that commit at the same time collide in `sync_state`, though they change different rows: one loses hours of reading. | tried with `ducklake` on 1.5.6 and 2.0.1: `Transaction conflict`; a DuckDB file does not have it | Everything is in temporary tables, so the apply is repeated, up to 5 times, with the claim checked each time. The claim itself is retried as well |
| **P-24b** | In a DuckLake two *first* runs on one target can both claim it: there is no primary key, and two transactions that each insert a row do not collide. | tried with `ducklake` on 2.0.1: both commit, two rows | Such a claim also sets the comment of `_jira.sync_state`; two transactions that alter a table do collide |

**ServiceNow is safe here** (an earlier version of this document said it is not). Its transaction on the target begins before the long reading (`sn_sync.cpp:572`, `count(*)`), so
the UPDATE of the state row at its end conflicts with the claim or the end of the other run. Tried with its own statements on 1.5.6 and 2.0.1, as a file and as a
DuckLake: one of the two runs always failed, and the target never had rows of both. In one case it is the *second* that fails: when the first load of all, into a DuckDB file, takes more than
6 hours. Then the first one also removes the second one's claim. That costs a run, not data. What is left to report there: the time limit of 2.0, and Ctrl-C during `COMMIT`.

### §9 and the code disagree

| # | §9 or design says | Code | Consequence |
|---|---|---|---|
| **P-8** | "Bound by field id" | Only columns of the ATTACHed table answer to `customfield_N`; `jira_query` has no such names (`jira_query.cpp:85-90`) | Read by the present label, `SELECT "new" AS "old"`. A *new* field whose name the mirror uses for another id gets `_<number>`; a user's old name in `fields` is found through the state |
| **P-15** | "Every run lists all ids of the query; that is cheap" | `SELECT id FROM j.issues` fetches every issue; ids alone are only listed for `count(*)` (`jira_issue_scan.cpp:449-459`, `:698`) | The sync lists ids itself, with `SearchPages` |
| **P-16** | The time bound is widened "with the zone read at the start" | `offset_at` is filled nowhere, so each bound is widened by all offsets (`jira_filter.cpp:336-346`) | Safe; an incremental search lists up to 26 hours more, which DuckDB drops. Leave it |
| **P-17** | Errors begin with `jira_sync: Jira cannot read this JQL` | `CheckJql` was private to `jira_query.cpp` | Exported (S1) |
| **P-18** | Ids of own writes are remembered (§8) | Not built (slice 6) | `nightly_mirror` needs them |
| **P-19** | "Slice 7 can come before slice 6" | 7 switched on the parts of slice 6 too | Done (S0): `test/sql/SLICE` is a list, and `nightly_mirror` has the mark `needs slices 6 7` |
| **P-21** | "a link ... may move only one" (`jira_changelog_table.cpp:82`) | Both ends move (J-63) | The code is on the safe side. S9 corrects the comment |

### What moves `updated`

Measured (J-47, J-63, J-72, J-73): an edit, a transition; a comment or worklog that is new, edited or deleted; a link that is new or removed, for both ends. **Not**: an edit that changes nothing, a
child that gets a parent or is edited (for the parent), and the deletion of the other end of a link.

| Table | Right after the next run | Only after the next refresh |
|---|---|---|
| `issues` | fields of the issue itself | names of statuses, sprints, versions, users, projects, and the project key inside `key`; `subtasks` and `issue_links`, which show *other* issues; `votes`, `watches`, sums over sub-tasks |
| `comments`, `worklogs` | everything known | renamed authors |
| `changelog` | entries of an issue whose `updated` moved | an entry in the parent's history when a child changes, if there is one (M-28) |
| `links` | new and removed ones; links to an issue that this mirror found **deleted** | links to a deleted issue that the mirror does not cover; key of a moved other end; a link to an issue that is visible again |

So for `links` a run reads again every mirrored issue that has a link to one it found deleted (`linked_issue_id`). Changed and restored issues do not need that any more.

`last_viewed` differs for each user and moves by looking at an issue. Without `fields` it is left out of a mirror; named, it is mirrored.

## 3. Tables

| Table | Key | Changed issues | Rows go |
|---|---|---|---|
| `issues` | `id` | the row is replaced, but for columns that are gone | with their issue |
| `comments`, `worklogs` | `id` | all rows of the issue are replaced | with their issue, or when it no longer has them |
| `links` | `issue_id, id` (a link has a row per end) | the same, and issues that link to a deleted one | the same |
| `changelog` | group `issue_id, id` (one row per field, no key of its own) | entries are added, or replaced as a whole | with their issue only (P-7) |

**What a run does**, by options and what happened in Jira:

| | New or changed | Left the query by a change of its own | Entered or left without one (`openSprints()`) | Deleted |
|---|---|---|---|---|
| `auto` (default) | next run | next run | next run | next run |
| `auto`, `reconcile_every := NULL` | next run | next run | refresh | refresh |
| `none` | next run | next run | refresh | never; `note` counts them |
| any, `refresh_every := NULL` too | next run | next run | with `NULL` or `none`: never | with `NULL` or `none`: never |

**Child tables, one run.** (1) `id, updated, project.id` of the changed issues; (2) the ids of all issues of the query; (3) the rows of changed, new and `read_again` issues,
`WHERE issue_id IN getvariable('...')`, 10,000 ids at a time. That is reading by id, without a search (`by_name.test`). A comment written between (1) and (3) moves
`updated` past the watermark and is read once more next time. Between (2) and (3) come the two proofs, as for `issues`. An issue that does not come in (3), though it was there a moment ago, keeps its rows and is
read again by the next run (N4). For `links`, (3) also reads the issues with a link to one that was found deleted.

**An incomplete history.** `changelog/bulkfetch` does not say which issues it left out (J-79). In (3) an issue without any change, or with fewer than the mirror has, is asked for once more, also in a first
load: one request per 1000 of them. If changes that the mirror has are still missing, the rows stay, the run says so (N11), and the next one reads the issue again. **What cannot be seen**: an issue left out twice whose new changes the mirror does not know, if it had none before; they
come when the issue changes again, or with the refresh.

**Lists** (`projects`, `users`, `statuses`, `versions`, `components`, `boards`, `sprints`) are read whole each time, so a mirror would save nothing. The refusal gives the line to
copy, `CREATE OR REPLACE TABLE lake.main.sprints AS FROM j.sprints`: a read that fails leaves the old table.

**Comments that this login may not see.** If Jira counts more comments of an issue than it shows, the table `comments` is an error (decisions, "Fewer rows than `total`"; J-52 open), and so is
its mirror. The way out, also in the docs: leave the issue out, `query := 'project = SUP AND key != SUP-7'`.

**Cost** in requests, by the limits of J-2, J-24, J-43 and J-66, for 100,000 issues and pages of 5000 ids (250 seen, J-2):

| | Ids | Full or refresh | A night with 500 changed issues |
|---|---|---|---|
| `issues`, up to 100 simple fields | 20 | 100 | 1 |
| `issues`, all fields | 20 | 1000 | 5 |
| `comments`, `worklogs` | 20 | 1000, and more for issues with over 20 | 5 |
| `links` | 20 | 1000 | 5, and the neighbours of deleted ones |
| `changelog` | 20 | 100 per page of changes, and 100 for the keys | 2 |

To this come 3 to 6 requests at the start (`/myself`, fields, projects, `/jql/parse`).

## 4. One run

1. **Options**, then Jira: the login of now, `/myself` (proof and clock), fields read fresh, `/jql/parse`. A mistake ends here; the target database is untouched.
2. **Claim**, in its own transaction: state tables if missing; foreign table, running claim, other binding. From here on a thread renews the claim.
3. **Read** into temporary tables. No transaction on the target is open. Issues that were asked for and did not come go to step 4.
   Then, if ids are compared, the list of all ids (an id that the mirror has not is read by id, as are the waiting ones). Without a comparison, `ListIssueIds` over all projects for `updated` in the window (12 hours
   earlier, as JQL reads a time in the user's zone): a mirrored issue in it that did not come may have left the query or `PROJECTS`, and goes to step 4 too.
4. **Judge** the mirrored issues that were not listed or did not come. `bulkfetch` for their project, without the limit of `PROJECTS`; then the reconciled search for the query within `PROJECTS`.

   | `bulkfetch` | Search | Fate |
   |---|---|---|
   | not, or outside of `PROJECTS` | has it not | if its project was taken out of `PROJECTS` with consent: **dropped**, before any other line; removed also if it is archived, and with `deletes := 'none'`; counted in `left_query`, N10 |
   | brings it, archived, or its project is | any | stays as it is, `note` |
   | brings it | has it | **belongs here**: read again by its id now; if it still does not come, `read_again` |
   | brings it | has it not | **left the query** or `PROJECTS`: removed, `note`. Without a query and inside of `PROJECTS`: a contradiction |
   | not | has it | **contradiction**: stays, `read_again`, `note` |
   | not | not | **gone**, if its project is not archived; else as in the first row |

   The visible projects are read after both proofs: one that was hidden while they ran is then seen as such. Every answer must name the user who began the run (J-45). One for somebody
   else or for nobody ends the run, even if `/myself` works again afterwards, as issues could be missing in it. Only if `/myself` itself came without that header, which a proxy may take
   away, is it enough to ask `/myself` again after the last answer of each step. An issue that was once in `issueErrors` and is then left out ends the run too: it was there a moment ago.

   An issue that belongs here is read again by its id in the same run; if it still does not come, it waits for the next one (`read_again`, N4).

5. **Consent.** Before it `/jql/parse` once more, in every run with a query, not only if issues left: a query that broke while it ran also hides changes. The names of the fields are read again too; if they changed, the run ends (E28). For the gone ones, in this order: is their project still visible (`accept_missing_projects`); would all issues of the mirror be gone (`accept_empty`); are they more than
   max(5 %, 20) or `max_delete`. Issues of an accepted project do not count for the limit, and the 5 % are of the issues that stay in `PROJECTS`. `accept_empty` is also needed if the mirror would *end* empty and at least
   one issue is gone or dropped, though others left the query; not if all of them left, nor if new ones come. It is enough then: no number besides. With `deletes := 'none'` nothing is removed as gone, and only dropped issues are checked. A row that is missing from an issue that came needs no
   consent.
6. **Apply** in one transaction: DDL, delete, insert, `sync_issues`, state (`WHERE run_id = <mine>`), row in `sync_runs`. `COMMIT` is not interrupted. After a conflict: again, up to 5 times.
7. On any error: roll back, release the claim if it is still ours, log.

Watermark: `max(old, least(max(updated) read, Date of /myself))`, where only what the window brought counts, not issues that were read by their ids. If nothing was read it stays. A refresh and a full run read everything, so they
leave out `old`. If they find no issue there is none, and the next run reads without a lower bound (S7: not `updated >= NULL`, which finds nothing).

A run is a **refresh** if `refresh_every` has passed since the last one, a column was added or came back, a project was added to `PROJECTS`, or the target has not the number of rows that the last run left. It is **full** if there is no state,
no target, or `full := true`. A run with a dropped project compares ids, whatever `reconcile_every` and `deletes` say: its issues would stay otherwise.

**State**, in the database of the target:

| Table | Columns |
|---|---|
| `_jira.sync_state` | `target` (schema and table; primary key where the database has them), `site, "user", "table", query, fields, projects, rich_text, columns` (JSON: name, field id, type, gone), `project_keys` (JSON: id, key), `generation, watermark, last_reconcile, last_refresh, target_rows, running_since, alive_at, run_id` |
| `_jira.sync_issues` | `target, issue_id, project_id, read_again` |
| `_jira.sync_runs` | `run_id, target, started, finished, mode, committed, rows_read, inserted, updated, unchanged, left_query, deleted, restored, deletes_by, watermark, error, note` |

A row of `sync_state` whose `columns` are NULL is the claim of a first run; nothing is mirrored yet. In `sync_issues` an issue without a `project_id` has never come and only waits to be read again.
`restored` counts new rows of issues whose `updated` is older than the window of the run; they are not in `inserted`.
`deletes_by` is `reconcile` if ids were compared, else `none`: so for a full run and with `deletes := 'none'`.
`parent`, `subtasks` and `issue_links` show other issues. If those change, `updated` of this one stays, and the mirror has the new values only after a refresh.

"Mirrored" means: in the target for `issues`, in `sync_issues` for the others. `full` clears the target's rows in `sync_issues` first.

## 5. Texts

Errors begin with `jira_sync: `. In the examples the mirror is `lake.main.issues`. Tests assert them in full.

**Refused; nothing was created or changed, and there is no row in `sync_runs`:**

| # | When | Text |
|---|---|---|
| E1 | NULL | `the catalog and the table must not be NULL` |
| E2 | no target | `name the target table: target := 'mydb.main.issues'` |
| E3 | four parts, or an empty one | `the target is database.schema.table, not 'a.b.c.d'` |
| E4 | unknown database | `the database 'lake' of the target is not attached` |
| E5 | target in Jira | `the target must be a table in a DuckDB database, not in the Jira catalog 'j'` |
| E5b | temporary target | `the target must not be temporary: the next run could not find it` |
| E6 | a list | `'sprints' is a short list that is read whole each time, so there is nothing to keep up to date. Copy it: CREATE OR REPLACE TABLE lake.main.sprints AS FROM j.sprints` |
| E7 | another table | `there is no table 'isues' to mirror; choose issues, comments, worklogs, changelog or links` |
| E8 | `deletes` | `deletes is 'auto' or 'none', not 'some'`; for `audit`: `...not 'audit': Jira has no list of deleted issues that every user can read, and 'auto' compares the ids instead`; for `reconcile`: `...not 'reconcile': 'auto' compares the ids already, as often as reconcile_every says` |
| E9 | negative | `overlap must not be negative` · `reconcile_every must not be negative; NULL compares the ids only when everything is read again` · `refresh_every must not be negative; NULL never reads everything again` · `max_delete must not be negative` |
| E10 | `fields := []`, or NULL in it | `fields must name columns; leave it out for all of them` |
| E11 | in a transaction | `jira_sync commits on its own; run it outside BEGIN ... COMMIT` |
| E12 | `ORDER BY` | `query must not have an ORDER BY: a table has no order` |
| E13 | JQL | `Jira cannot read this JQL: Field 'prority' does not exist or you do not have permission to view it. A search would give a wrong result, without an error` |
| E14 | field | `issues has no column 'sumary'` |
| E15 | no `Date` | `Jira's answer has no readable Date header, and without Jira's clock a run could miss changes. A proxy may have removed it` |
| E16 | foreign table | `lake.main.issues exists and is not a mirror (it is not in lake._jira.sync_state); choose another target, or drop it yourself` |
| E17 | another binding | `lake.main.issues mirrors <then>, not <now>; use another target, or full := true to load it anew`, with `the fields project, summary, not summary` · `issues of acme.atlassian.net, not comments of acme.atlassian.net` · `issues as user <account id>, not as <account id>` · `the query 'project = SUP', not 'project = DEV'` · `the projects DEV, SUP, not OPS` (none in common, or all and some) · `rich text as 'text', not 'adf'`; `all` for no fields or projects, `no query` for none |
| E18 | changed type | `issues.points is VARCHAR in Jira now, DOUBLE in lake.main.issues; full := true loads it anew` |
| E19 | claimed | `another run on lake.main.issues is in progress (run 5f0c..., since 2027-01-05 02:00:00+00). If it was killed, it is given up 3 hours after its last sign of life, or now: UPDATE lake._jira.sync_state SET running_since = NULL WHERE target = 'main.issues'` |
| E20 | claimed at the same moment | `another run claimed lake.main.issues at the same moment; try again when it ends` |
| E26 | `PROJECTS` without a mirrored project | `lake.main.issues also mirrors project OLD, which is not in PROJECTS any more. Put it back, or remove its issues from the mirror: accept_missing_projects := ['OLD']`; `OLD (10001)` if another project has the key now |

**Failed; the target is as it was, and `sync_runs` has the text:**

| # | When | Text |
|---|---|---|
| E21 | too many | `31 of the 400 issues in lake.main.issues are gone from Jira: deleted, or hidden from the user of secret 'j' (DEV: 30, SUP: 1). A run removes up to 20 by itself. Check what the user may see; if they were deleted: max_delete := 31`; with others that left: `... Besides, 12 issues left the query; they need no consent`. With `max_delete := 25`: `max_delete allows 25.` instead of `A run removes ...` |
| E22 | project gone | `the user of secret 'j' does not see project SUP any more, which has 40 issues in lake.main.issues. If the project was deleted: accept_missing_projects := ['SUP']`; if two of them have the same key, `SUP (10001)` and the ids in the line to copy |
| E23 | all gone | `all 40 issues in lake.main.issues are gone from Jira: deleted, or hidden from the user of secret 'j'. If they were deleted: accept_empty := true`; with others: `nothing of the 40 issues in lake.main.issues would stay: 1 is gone from Jira (deleted, or hidden from the user of secret 'j'), 39 left the query. If that is right: accept_empty := true`, also `2 are in projects that are not in PROJECTS any more` |
| E24 | `full` finds nothing | `full := true found no issue and would empty lake.main.issues, which has 40. If that is right: accept_empty := true` |
| E27 | a column of the mirror was dropped by hand | `lake.main.issues has no column 'points' any more; full := true loads it anew`, unless the run is a refresh, which fills it |
| E25 | claim lost | `another run has taken over lake.main.issues, as this one gave no sign of life for 3 hours` |
| E28 | a field was renamed during the run | `fields were renamed in Jira while they were read. Run the statement again` |

E13 can also come here, when the query was broken during the run. Errors of the scans and of the database come with their own texts.

**Notes**, joined by `; `, in the order N6 or N7, N5, N10, N1, N2, N8, N3, N4, N11, N9. At most 5 ids or keys are named, then `and 7 more`:

| # | Text |
|---|---|
| N1 | `12 issues left the query` |
| N2 | `3 issues are gone from Jira and were kept (deletes := 'none')` |
| N3 | `Jira gave two answers about 2 issues (10007, 10012); they stay, and the next run reads them again`; for an issue that the mirror has not yet: `it is missing here, and the next run reads it again` |
| N4 | `Jira left out 1 issue without saying why (10007); it stays, and the next run reads it again`; `it is missing here, and ...` as N3 |
| N5 | `root_cause is not in Jira any more, or hidden: the column keeps its values`, in every run; `..., though another field is called root_cause now (root_cause_10099 in this mirror)` or `(not in this mirror)` |
| N6 | `added root_cause: everything was read again` · `added project NEW: everything was read again` |
| N7 | `lake.main.issues had 38 rows, not the 40 of the last run: everything was read again` |
| N8 | `project OLD is archived: its 12 issues stay as they are` · `3 archived issues stay as they are` |
| N9 | `overlap is less than 10 minutes: Jira's search was seen 2 to 6 minutes behind` |
| N10 | `project OLD is not in PROJECTS any more: its 12 issues were removed` |
| N11 | `Jira brought less of the history of 1 issue (10007) than the mirror has; the changes stay, and the next run reads it again` |

## 6. Modules

| Header (`src/include`) | What | Source |
|---|---|---|
| `jira_sync_options.hpp` | the options, the target, E1 to E10 | `src/pure`, built in S1 |
| `jira_sync_plan.hpp` | decisions: binding, columns, kind of run, clock, watermark, fate, consent | `src/pure`, S3 |
| `jira_internal.hpp` | SQL on a connection of its own | `src/ext`, S4 |
| `jira_sync_source.hpp` | what is asked of Jira besides the scans | `src/ext`, S5 |
| `jira_sync_store.hpp` | claim, apply, release; asks Jira nothing. Names of the temporary tables between reading and applying | `src/ext`, S6 |
| `jira_sync.hpp` | one run | `src/ext/jira_sync_run.cpp`, S7; `jira_sync_children.cpp`, S8 |
| `jira_unread.hpp` | issues that a scan asked for and did not get | `src/ext`, S9 |
| `jira_jql_check.hpp` | `CheckJql`, from `jira_query.cpp` | S1 |
| – | the table function: bind, checks, output row | `src/ext/jira_sync.cpp`, S1 |

**Taken over from ServiceNow**, by copying: `Internal` (its watcher asks `QueryCanceller::Stopped()`), setup with retries and `IsRaceLoss`, the release after a failure. New as pure functions:
watermark, guard, clock. Not taken: `ReadAudit`, `Present`, `InList`, `_sn_fill`. Shared code would have to live in `datazoo-http`, which knows no SQL, or in `duckdb-compat`, which only
bridges versions; if a third extension needs a mirror, `Internal` and `SyncStore` are the parts to move.

**DuckDB 1.5.6 and 2.0**

| Difference | Where it matters |
|---|---|
| Named parameters, bind names, rows of a result, catalog lookup | all in `duckdb_compat` |
| 1.5 binds a macro's body at `CREATE` with placeholders | all checks when the run starts |
| 1.5 plans `IN getvariable(...)` as `contains` | handled by the scans; a test counts the requests on both lines |
| 2.0 has `max_execution_time` | the watcher; a test on 2.0 only |
| Waiting requests: DuckDB's async pool on 2.0, threads of the scan on 1.5 | the run holds the caller's thread meanwhile: test with `SET threads = 1` on both |

**Shared with the writes** (`writes.md`, on another branch)

1. **Remembered ids.** `jira_sync` adds them to the ids that are read as changed, and to those that are judged even if they are listed. The writes own the interface (their package 6). Until then the sync calls nothing.
2. **`jira_site_api`**: their package 5 and our S5 both add requests; whoever is second rebases.
3. `jira_register.hpp`, `jira_extension.cpp`, `docs/{decisions,reference,errors}.md`: separate lines and sections.
4. **The mock.** Their part is being built; ours (S2) comes after it.
5. **Gone or only refused?** The same question for a DELETE: `FetchExisting` can serve both.

## 7. What the mock lacks, and measurements

**Mock (S2).** Now measured, so the mock's rule and no longer an option: editing and deleting a comment or worklog and removing a link (both ends; `delete_link` moves nothing today) move `updated`; deleting the other end does not.

| Needed | For |
|---|---|
| `edit_comment`, `delete_comment`, `edit_worklog`, `delete_worklog` | J-72 |
| `edit_silently`: a value changes, `updated` does not; `rename_status`, `rename_sprint` | refresh |
| `set_updated: {"SUP-1": "<time>"}`, also in the future | watermark, window |
| `clock_offset`, and an answer without `Date` | P-2 |
| `freeze_index` / `thaw_index` instead of seconds, and `unlist: ["SUP-1"]`: exists, but no search finds it unless it is reconciled | P-5, P-11, without sleeping |
| `hide_projects`, `hide_issues` for the logged-in user, at run time; `action=browse` of `/project/search` | P-6 |
| `omit: [ids]`, for `issue/bulkfetch` and `changelog/bulkfetch` separately, how many times | P-3b, P-5b, P-7 |
| `archive_project`, `archive_issue` | P-23 |
| `hide_field`, `show_field` | P-22 |

**Measurements**, on the test project through `guard.py`:

| # | Question | State |
|---|---|---|
| **M-26** | Does editing or deleting a comment or worklog move `updated`? | **done**: yes, all four (J-72) |
| **M-27** | Removing a link, deleting its other end | **done**: yes, both ends; no (J-73) |
| **M-28** | Does a child write into its parent's history, though `updated` stays? | **half done**: `updated` stays (J-47). The history was not read: `PUT /rest/api/3/issue/<child>` `{"fields": {"parent": {"key": "<epic>"}}}`, then `POST /rest/api/3/changelog/bulkfetch` `{"issueIdsOrKeys": ["<epic>", "<child>"]}` |
| **M-29** | `Date` against `updated` | **done**, 8 of 8 (J-74) |
| **M-30** | The two proofs right after a deletion | **done**, 4 of 4 (J-75) |
| **M-31** | Does a reconciled search see at once that an issue left the query? | **done** with 20 issues, not 50 (J-76) |
| **M-18** | A moved issue: id, `updated`, history | open, needs a second project: move by hand, then `bulkfetch` with the id and with the old key |
| **M-32** | Lost permission: what do `bulkfetch`, search and `/project/search?action=browse` say? | open, needs a second user: take the right to browse, then the requests of M-30. Again with the right to administer the project left (J-27, J-35, J-77) |
| **M-33** | An archived issue and an archived project | open, needs an administrator and a plan that has archiving: `bulkfetch` with `"fields": ["project", "archiveddate"]`, a search with `reconcileIssues`, `GET /rest/api/3/project/search?status=live&status=archived&action=browse` (J-78) |

Not needed: M-25 (`WAS`, `CHANGED` look back one year): the sync writes neither, and a warning in the answer to a user's query is an error already.

## 8. Rule, and the test that fails without it

| Rule | Test | Package |
|---|---|---|
| P-1 pushdown on | `test_internal.cpp`: caller has it off, the connection on; a read by id sends no search | S4 |
| P-2 clock | `test_sync_plan.cpp`: `NextWatermark` with a record of 2030, nothing read, a clock behind the old watermark, a refresh that heals it. `sync_safety.test`: no `Date`, E15, no schema `_jira` | S3, S7 |
| P-3 issues without rows | `sync_children.test`: second run, `restored = 0`, and no request for them | S8 |
| P-3b, P-3c one proof is not enough | `sync_unread.test`: `omit` once for an issue with comments, in a normal run and in a refresh, for all five tables: rows stay; the next run has the change | S9, S7, S8 |
| P-4 binding | `sync_safety.test`: another user, other `RICH_TEXT`, other `PROJECTS`: E17, nothing changed. Fewer `PROJECTS`: E26, nothing changed; with consent the rows go, also of an archived project and with `reconcile_every := NULL`, N10, and the next run needs none. More: `refresh`, N6. `test_sync_plan.cpp`: `SameMirror`, `FateOf` | S3, S7 |
| P-5 reconciled search | `test_sync_source.cpp`: unlisted, and with a frozen index. `sync_deletes.test`: `unlist` an issue: it stays, and an edit of it arrives in the same run (P-11) | S5, S7 |
| P-5b two proofs | `test_sync_source.cpp`: an issue missing in one proof only; `issueErrors`; cut answers; a login revoked between two blocks; an answer for another user or nobody. `sync_deletes.test`: `omit` for all requests: N3, nothing removed. `test_sync_plan.cpp`: `FateOf` for all combinations | S3, S7 |
| P-6 what left needs no consent | `sync_deletes.test`: 39 of 40 issues leave the query: removed, N1. The query breaks during the run: E13, nothing removed. 39 leave and one is deleted: E23; with new issues in the same run: removed | S3, S7 |
| P-6c projects to browse | `test_sync_source.cpp`: `administer_only`, hidden, archived, deleted; `test_site_api.cpp` | S5 |
| P-6 gone issues | 21 of 40 deleted: E21; `max_delete := 21` removes them. A hidden project: E22, also with `max_delete := 1000`. All gone: E23, also with `max_delete := 1000` | S3, S7 |
| guard counts issues | `sync_children.test`: one deleted issue with 60 comments goes without consent; 60 deleted comments of a living one too | S8 |
| P-7 history grows | `sync_children.test`: `omit` in `changelog/bulkfetch`: asked twice, rows stay | S8 |
| P-8 names | `sync_schema.test`: renamed label, a new field with the old name, `fields` with the old name | S3, S7 |
| P-9, the table in §3 | `sync_modes.test`: each cell | S7 |
| P-11 refresh | `sync_refresh.test`: `edit_silently`: stays old, then right when `refresh_every` has passed | S7 |
| P-12 links | `sync_children.test`: the other end is deleted: the link goes in the same run, though `updated` stays | S8 |
| P-13 lost claim | `test_sync_store.cpp`: `run_id` changed before `Apply`: E25, target unchanged; two claims at once: one wins | S6 |
| P-13b renewal | `test_sync_store.cpp` with a short interval: `alive_at` moves while a query runs; a lost claim interrupts it | S6 |
| P-22 field gone and back | `sync_schema.test`: gone, refresh: values are there; back: every row filled; N5 in both runs, and with a new field of that name | S3, S7 |
| P-23 archived | `sync_deletes.test`: archived project: rows stay, N8, the other projects are updated | S7 |
| P-24, P-24b conflict | `test_sync_store.cpp` with a forced conflict, and its hidden tests `[ducklake]`; `stock_ducklake.sh`: two mirrors at once in one lake, ten times | S6, S10 |
| rows of the target | `sync_basic.test`: a row deleted by hand comes back, N7 | S7 |
| `COMMIT` is not interrupted | `test_internal.cpp`: `RunToTheEnd` under an interrupt | S4 |
| other alias | `sync_basic.test`: the file attached under another name: `incremental` | S6, S7 |
| external access off | `test_sync.py`: no request, no schema `_jira` | S10 |
| every text of §5 | the test of its row; E1 to E10 in `sync_options.test` | S1, S7 |

## 9. Work packages

**[S]** marks the delicate ones: a mistake loses rows without an error. The others are well defined.

| Package | Files owned | First red test | After |
|---|---|---|---|
| **S0** Story marks | done | | |
| **S1** Interfaces | the headers of §6 with stubs, `jira_sync_options.cpp`, `jira_sync.cpp`, `test_sync_options.cpp`, `sync_options.test` | E1 to E10 | S0 |
| **S2** Mock | `mock/mock_jira/{changes,control,faults,search,issues,metadata}.py`, `mock/tests/test_sync_support.py` | one pytest per line of §7 | the writes' part of the mock |
| **S3** Plan **[S]** | `src/pure/jira_sync_plan.cpp`, `test/cpp/test_sync_plan.cpp` | `NextWatermark`, `FateOf`, `CheckLosses`, `PlanColumns` | S1 |
| **S4** Internal connection | `src/ext/jira_internal.cpp`, `test/duckdb/test_internal.cpp` | pushdown on | S1 |
| **S5** Source **[S]** | `src/ext/jira_sync_source.cpp`, `test/duckdb/test_sync_source.cpp`, `jira_site_api.{hpp,cpp}` (projects to browse) | an unlisted issue is found by `FindReconciled`; `issue_errors` throws; 5001 ids; a login revoked between two pages | S1, S2 |
| **S6** Store **[S]** | `src/ext/jira_sync_store.cpp`, `test/duckdb/test_sync_store.cpp` | two claims at once | S3, S4 |
| **S7** `issues` **[S]** | `src/ext/jira_sync_run.cpp`, `test/sql/mock/sync_{basic,deletes,safety,schema,modes,concurrent,requests,refresh}.test` | `sync_basic.test`: full, nothing changed, one edited, one new, one deleted; the mirror equals the table after each | S3 to S6, S9 |
| **S8** Child tables **[S]** | `src/ext/jira_sync_children.cpp`, `test/sql/mock/sync_{children,unread}.test` | an issue without comments is not read again by the second run | S7 |
| **S9** What a scan did not get **[S]** | `src/ext/jira_unread.cpp`, `jira_answers.{hpp,cpp}`, `jira_issue_fetch.{hpp,cpp}`, `jira_issue_scan.cpp`, `jira_{comment_tables,link_table,changelog_table}.cpp`, their tests | `test_answers.cpp`: a page names the ids that are missing. `test_scan.cpp`: `UnreadIssues` after a scan of comments | S1, S2 |
| **S10** DuckLake, cancelling, sandbox | `scripts/stock_ducklake.sh`, `mock/e2e/test_sync.py`, its lines in `Makefile` | two snapshots for a run; Ctrl-C in a load: target as before, claim free | S7 |
| **S11** Docs | `docs/mirror.md`, `README.md`, `docs/{reference,errors,decisions,architecture}.md`, `scripts/run_readme_tests.sh` | the nightly script of the guide runs twice, in two processes | S8 |
| **S12** Contract tests | `mock/contract/test_sync_contract.py`, `guard.py`, `docs/assumptions.md` | J-72 to J-76 | S2; a real site |
| **S13** Closing **[S]** | the story, fixes with a red test | `mirror_a_project` on both lines, in a stock CLI and live; sanitizers with `sync_basic` and `sync_concurrent`; a review | all |

**At the same time**, without a common file: S3, S4 · when the mock is there also S5, S9, S12 · then S6 · then S7 · then S8 and S10 · then S11 · then S13. `nightly_mirror` closes with the writes.
S9 and the writes' package 6 both touch `jira_issue_scan.cpp`: one after the other.

## 10. Decisions

**Open, for the user**

**D-2. When is `jira_sync` released?** The first release is planned as read-only and without it. (Outdated: the first release has `jira_sync` and writing.)
- (a) **as planned: first release now, the mirror in the next one, before the writes.** **Recommended**: nothing waits, and `mirror_a_project` proves it live
- (b) the first release waits for the mirror
- (c) mirror and writes together, so that `nightly_mirror` passes in full before anybody uses it

**D-3. What may be set up on the test site?** M-18 needs a second test project, M-32 a second user with few rights; both need an administrator.
- (a) **a second project now, the user when the writes need it anyway**. **Recommended**: moves are common, and lost permission is guarded by two proofs, the check of projects and the limit
- (b) both now
- (c) neither: moves and lost permission stay "mock-verified, site open"

**D-5. May ATTACH name an archived project?** Today `/project/search` lists live projects only (J-59), so `PROJECTS ['DEV', 'OLD']` fails in a new process once OLD is archived. Then P-23 and N8 protect only a mirror
of all projects: the others must leave OLD out, and lose its rows with their consent.
- (a) **yes: ATTACH also asks for archived projects, by `status=live&status=archived`.** **Recommended**, in S7, but after M-33: it must show that `project IN (...)` with an archived one is no error for the
  other projects. If it is one, the scans leave it out of the condition. The docs say that a scan finds nothing of it (J-78)
- (b) no: the error of ATTACH says that the project is archived, and the rows go

**Tasks from this**
- S7, in `UnknownProject` (`jira_catalog.cpp`): the error of ATTACH ends with `If it was deleted, leave it out of PROJECTS; a mirror then asks for accept_missing_projects`. It stays an error: a scan that drops a project in
  silence shows fewer rows. A test in two processes: the project is deleted between two nights.
- S11: the same in `docs/mirror.md` and `docs/errors.md`.

**Settled** by the lead, 2026-12-25

- D-1: everything is read again every 7 days, for all tables. A safety net since M-26 and M-27.
- D-4: the guard is max(5 %, 20 issues), never all.
- No mirror of the short lists.
- An archived project or issue: rows stay, with a note, unless its project is taken out of `PROJECTS` with consent.
- `PROJECTS` can grow, and shrink with `accept_missing_projects`; `full := true` is not offered for that.
- A mirror that would end empty through a loss needs `accept_empty`. One that is empty because every issue left the query does not.
- Losses are counted by project id. N5 comes in every run. A run that reads everything ignores the old watermark.

**Chosen here**

- An added field turns the run into a refresh.
- Each table has its own call. One for a whole project would leave tables of different age after a failure; ServiceNow has none either.
- Rows of a deleted issue go, in the other tables too. Who wants to keep them uses `deletes := 'none'`.
- No soft deletes, no history of the mirror itself: DuckLake's snapshots do that.
- A claim is stale after 3 hours, not 6: it is renewed, so a killed run is given up sooner.
- A consent such as `accept_missing_projects := ['SUP']` that stays in a script does harm only for a project with that key, so one that is not needed is no error. If a project that gets the key later is hidden, it is excused too: the docs advise to take the consent out again.
- A mirror holds what its login may see, without Jira's rights: the docs repeat ServiceNow's warning.
