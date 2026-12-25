# Design: `jira_sync`

Status: proposed 2026-12-25, not built, not reviewed. It replaces §9 of [duckdb-layer.md](duckdb-layer.md) once the decisions of §8 are made. The
model is `servicenow_sync` (`sn_sync.cpp` and `sn_internal.*` in duckdb-servicenow). J-x: [assumptions.md](../assumptions.md).
M-x: a measurement; the ones used here for the first time are M-26 to M-32, requests in §7. `jira_sync` never writes to Jira.

## In short

```sql
CALL jira_sync('j', 'issues', target := 'lake.main.issues', query := 'project = SUP', fields := ['summary', 'status']);
```

- One run brings one target table up to date, in one transaction, and commits on its own. Every run does three things:
  1. **reads what changed**: issues with `updated >= watermark - overlap`;
  2. **compares ids**: what is no longer listed is confirmed twice and removed; what is listed but not mirrored is fetched;
  3. now and then **reads everything again** (`refresh_every`), because Jira changes some values without moving `updated`.
- `issues`, `comments`, `worklogs`, `changelog` and `links` follow the issues. The seven small lists are read whole on each run.
- Jira is read first, into temporary tables. The transaction on the target starts only when everything is there and the guard has agreed.

## 1. Parity with `servicenow_sync`

| Feature | Jira | Why, or how |
|---|---|---|
| **Call**: `catalog, table, target :=` | same | `db.schema.table`, `db.table` or `table`; names ignore case |
| `query` | different | JQL, checked by Jira's strict parser before the target is touched (ServiceNow's is not checked). `ORDER BY` in it is refused. Also for child tables: it chooses their issues |
| `fields` | same | column names. Missing in §9 for child tables; a mirror always has `id`, for `issues` also `key` and `updated`, for child tables `issue_id` |
| `deletes := 'auto'` | different | compares ids; there is no log of deletes to read |
| `'audit'` | does not apply | refused: `deletes is 'auto', 'reconcile' or 'none', not 'audit': Jira has no list of deleted issues that a normal user can read` |
| `'reconcile'`, `'none'` | same | `none` keeps deleted issues, but still removes those that left the query (see P-9) |
| `overlap`, default 1 hour, not negative | same | |
| `full := true` | same | drops the mirror and loads it anew, also with another binding; generation + 1 |
| `max_delete` | same | also allows a removal that a check of §2 (P-6, P-6c) stopped |
| `reconcile_every` | different | default `INTERVAL 0`: every run, as ids are cheap. NULL: `auto` never compares |
| – | **new**: `refresh_every` | reads every row again and applies the differences, in place and guarded. NULL: never. Default: decision D-1 |
| **Output**: `run_id, target, mode, rows_read, inserted, updated, unchanged, left_query, deleted, restored, deletes_by, watermark, duration, conversion_failures, note` | same names and order | `mode` also `refresh`; `deletes_by` is `reconcile` or `none`; `watermark` is NULL for lists. All counts are rows of the target |
| **State** `_servicenow.sync_state` | same, more columns | `_jira.sync_state`: see §4. No `audit_cursor`; new: `projects`, `rich_text`, `columns` (field ids), `last_refresh`, `target_rows` |
| `_servicenow.sync_runs` | same | `_jira.sync_runs` |
| – | **new**: `_jira.sync_issues` | which issues a mirror covers (P-3) |
| **Safety**: refused inside `BEGIN` | same | fixed text in `mirror_a_project.test` |
| Nothing happens in bind, `EXPLAIN`, `PREPARE` | same | options are checked at the start of the run, because DuckDB 1.5 binds a macro with placeholders |
| Target in a catalog of the same service refused | same | any catalog of type `jira` |
| Bound to instance, user, table, query, fields | same, plus `PROJECTS` and `RICH_TEXT` | missing in §9 (P-4). The user is the account id, so a new token changes nothing |
| A foreign table is never adopted or dropped | same | |
| An emptied target is loaded in full | different | a child table may be rightly empty, so it is compared with `target_rows` of the last run |
| Watermark capped by the server's clock, never lower | same | the clock is read in another way (P-2) |
| Without a readable server clock | different | ServiceNow takes the local clock (`sn_sync.cpp:447-449`). A local clock that runs ahead would let a long load lose changes, so here it is an error |
| Removal guard, max(5 %, 100), all removals together | same, plus: removing *all* rows, a project that is no longer visible, a second proof (P-5, P-5b, P-6) | |
| Two runs at once: claim in a short transaction of its own, stale after 6 hours, setup retried after a race | same, plus a check before the commit that the claim is still ours | a first load can outlive the claim (P-13) |
| Failed run: target and state unchanged, claim released, row in `sync_runs`; a refused run leaves none | same | also no schema `_jira` after a refused first run. ServiceNow creates it before its first request (`sn_sync.cpp:418`) |
| DuckLake: two snapshots, no primary key, tested in the stock CLI only | same | whether DuckDB's test runner also crashes with `ducklake` here is not checked |
| A field added at the source | different | the column is added and the run becomes a `refresh`; ServiceNow reads the table once more for it. Same cost |
| A field gone: the column stays, NULL from now on, `note` | same | |
| A changed type stops the run | same | |
| A renamed label | does not apply there | the mirror's column keeps its name (P-8) |
| External access off | same | `enable_external_access` is global, so the internal connection sees it; the first request comes before anything is created. ServiceNow has no test for this on a mirror; Jira gets one |
| Cancelling (Ctrl-C) | same, plus `max_execution_time` on 2.0 | ServiceNow's watcher asks `IsInterrupted()`, which misses the time limit (`sn_internal.hpp:86`, `datazoo-http/src/http_duckdb/query.cpp:63-65`) |
| Caller's settings copied | different | all `jira_*` settings that reads use, **but `jira_pushdown` is always on** (P-1) |
| Chunks of 100 ids that fit a URL, `read_once` note | does not apply | Jira's searches are POSTs |

## 2. Problems in §9

Line numbers are of main at 4989080. "§9" is `duckdb-layer.md:418-444`.

### A row could be removed wrongly

| # | Problem | Evidence | Fix |
|---|---|---|---|
| **P-1** | The check "does it still exist" relies on reading by id, which does not lag. With `SET jira_pushdown = false` the same SQL becomes a search, which does lag. | `jira_issue_scan.cpp:382-395`: `ReadById` only if pushdown is on | The internal connection never takes over `jira_pushdown`; the check itself is C++, not SQL |
| **P-5** | "Checked against the query once more" repeats the question to the same lagging index and gets the same wrong answer. | J-34: once more than 2 minutes behind | Ask with `reconcileIssues`, 50 ids at a time: these are seen at once (J-17, J-19, tested). `SearchRequest::reconcile` exists (`jira_site_api.hpp`) and nobody uses it yet |
| **P-5b** | A missing id is taken for a deletion. That `issueErrors` always names what could not be delivered comes from the API document only. | J-24 tested, **J-35 not checked** | Two proofs: missing in `bulkfetch` *and* in the reconciled search. If they disagree, the row stays and `note` says so |
| **P-6** | Lost permission looks like deletion. The guard starts at 100 rows, so a mirror of 90 issues can lose all but one without a word. | `sn_sync.cpp:611`; J-27 not checked | §9's check of projects, plus D-4. Issue-level security stays undetectable; the docs say so |
| **P-6b** | §9 wants the project of each row to be removed, but a mirror with `fields := ['summary']` does not have it. | §9: "`id`, `key` and `updated` are always mirrored" | `project_id` in `_jira.sync_issues` |
| **P-6c** | §9 has no way out when a project was really deleted: "the run stops". | §9 | `max_delete := n` given by the user allows it; the text says so |
| **P-7** | The history of an issue could be wiped: `changelog/bulkfetch` has no list of errors, so an issue it left out looks like one without history. | `jira_changelog_table.cpp`, `AcceptChanges`: only unexpected issues are noticed | History only grows. A change entry (`issue_id`, `id`) that comes is replaced as a whole; one that does not come stays as long as its issue does |
| **P-10** | Versions and components of an archived project are missing without an error, so archiving would delete them from a mirror. | `jira_release_tables.cpp:16`; decisions, "Versions, components, boards and sprints" | Lists: rows whose project is archived now are kept, with a note |
| **P-4** | Binding lacks `PROJECTS`. The same call through an ATTACH with fewer projects would remove the others' issues, up to the guard. | §9 lists "site, user, query and fields" | Bind the project *ids*, and `RICH_TEXT` (it changes types) |

### A change could be missed

| # | Problem | Evidence | Fix |
|---|---|---|---|
| **P-3** | "In the mirror" is not known for child tables: an issue without comments has no row, so each run would count it as `restored` and read it again. | §9, "Comparison of ids", with "Child tables: for each changed issue all its rows are replaced" | `_jira.sync_issues (target, issue_id, project_id)` |
| **P-2** | "Date of the first listing answer" cannot be had: scans do not hand out headers. | `ListedPage` in `jira_answers.hpp` | `Date` of the fresh `/myself` at the start of the run. It is earlier than any listing, so it is safe |
| **P-11** | A change that the index shows only after more than the overlap is missed for good: the id is there, so the comparison is content. | J-34: "a bound is unknown" | `refresh_every` |
| **P-12** | Child tables rely on `updated`, but only additions are measured. See below. | J-47 | `refresh_every`; for `links` also the rule for other ends |
| **P-9** | `deletes := 'none'` "turns off" the only thing that finds issues which left the query, though §9 also says that such an issue leaves the mirror. | §9, two bullets | As ServiceNow: without a comparison, the mirrored issues of the *window* that the query did not bring are checked. What leaves or enters without a change of its own waits for a comparison |
| **P-13** | A run of more than 6 hours loses its claim; a second one starts, and the first can commit over it. | `kStaleClaim`, `sn_sync.cpp:161`; its last UPDATE does not ask for its own `run_id` (`:655`) | The apply transaction updates the state `WHERE run_id = <mine>` and fails if that is no row |
| **P-14** | An issue that a lagging filter returned although it no longer matches is mirrored. | J-34 | None needed: the next comparison removes it. Documented |

### §9 and today's code disagree

| # | §9 or design says | Code | Consequence |
|---|---|---|---|
| **P-15** | "Every run lists all ids of the query; that is cheap" | In SQL it is not: `SELECT id FROM j.issues` takes way C and fetches every issue; ids alone are only listed for `count(*)` (`jira_issue_scan.cpp:449-459`, `:698`) | The sync lists ids itself, with `SearchPages` (`jira_listing.hpp`). Page size: 5000 asked, 250 seen (J-2) |
| **P-16** | The time bound is widened "with the zone read at the start of the run" | The zone is not used: `offset_at` is filled nowhere in `src/ext`, so each bound is widened by all offsets (`jira_filter.cpp:336-346`) | Safe, also for a clock change or a changed profile. An incremental search lists up to 26 hours more; DuckDB drops these, and child tables are read only for the rest. Leave it |
| **P-8** | "Bound by field id ... does not rename the mirror's column" | Only columns of the ATTACHed table answer to `customfield_N`; `jira_query` has no such names (`jira_query.cpp:85-90`) | Read by the present label, `SELECT "new" AS "old"`, from `Metadata`. Two cases are new: a *new* field whose name the mirror already uses for another id gets `_<number>`; a user's old name in `fields` is found through the state |
| **P-17** | Errors begin with `jira_sync: Jira cannot read this JQL` (story) | `CheckJql` takes the name but is private to `jira_query.cpp:25` | Export it |
| **P-18** | `jira_last_commit`-style remembered ids make a changed issue visible at once (§8) | Not built (slice 6) | Until then `nightly_mirror` cannot be certain on a real site: its second night runs seconds after an insert and a delete, and a deleted issue can still be listed (J-34). See "Shared with the writes" |
| **P-19** | "Slice 7 can come before slice 6" (§9, §14) | `#= from slice 6` is also kept for 7 (`story_slice.py`, `slice_ >= int(mark[1])`), and `nightly_mirror.test` writes to Jira but is marked "from slice 7" only | `test/sql/SLICE` becomes a list, `1 2 3 4 7`; a new mark `#= needs slices 6 7` for `nightly_mirror`. Package S0 |
| **P-20** | Only the tables of §9 | `statuses` and `links` came later; the lists are not mentioned at all | §3 |
| **P-21** | "a link ... may move only one" (`jira_changelog_table.cpp:82`) | Measured since: both ends move (J-63) | The code is on the safe side. Correct the comment |

### What J-47 means

Measured: an edit, a transition, a **new** comment, a **new** worklog and a **new** link (both ends, J-63) move `updated`. An edit without a change does not, and
nothing that happens to a child moves its parent. Everything else is unknown.

| Table | Certain at the next run | Only at the next refresh, unless M-26 to M-28 show more |
|---|---|---|
| `issues` | fields of the issue itself | names of statuses, sprints, versions, users, projects; the project key inside `key`; `subtasks`, and `issue_links` (status and summary of the *other* issue); `votes`, `watches`, sums over sub-tasks; attachments |
| `comments`, `worklogs` | new ones | **edited and deleted ones** |
| `changelog` | entries of an issue whose `updated` moved | an entry written into the parent's history when a child changes, if Jira writes one |
| `links` | new ones | **removed ones**, and links whose other end was deleted or renamed by a move |

For `links` most of this can be closed inside the mirror: a run reads again not only the changed issues, but also every mirrored issue that **links to a changed,
removed or restored one** (`linked_issue_id`). That misses only what happens to issues outside of the mirror. Nothing similar is possible for comments: no
request names the comments that changed, except one per issue. `/worklog/updated` and `/worklog/deleted` exist *(doc)* but were rejected in
`duckdb-layer.md` §6, as they cover the whole site.

`last_viewed` differs for each user and moves by looking at an issue. Without `fields` it is left out of a mirror; named, it is mirrored.

## 3. Tables

| Table | Key | Changed issues or rows | Removed |
|---|---|---|---|
| `issues` | `id` | window on `updated` | by comparison of ids |
| `comments`, `worklogs` | `id` | all rows of each changed issue are replaced | with their issue; or when a changed issue no longer has them |
| `links` | `issue_id, id` (a link has a row per end) | the same, plus issues that link to a changed or removed one | the same |
| `changelog` | group `issue_id, id` (one row per field, no key of its own) | entries of changed issues are added or replaced as a whole | with their issue only (P-7) |
| `projects`, `users`, `statuses`, `versions`, `components`, `boards`, `sprints` | `id` | read whole on every run, differences applied | when missing from the list, guarded |

**Child tables, one run.** (1) `id, updated, project.id` of the changed issues; (2) the ids of all issues of the query; (3) the rows of changed, restored and (for
links) neighbouring issues, `WHERE issue_id IN getvariable('...')`, 10,000 ids at a time. That is reading by id, without a search (`by_name.test`). A comment that is
written between (1) and (3) moves `updated` past the watermark and is read once more next time. An issue that vanishes in between loses its rows now or at the
next comparison.

**Lists.** `query`, `overlap`, `reconcile_every` and `refresh_every` are errors: `jira_sync: 'projects' is a list that every run reads whole; leave out overlap`. `mode` is `full`, then
`refresh`. `deletes := 'none'` keeps rows that are gone. `users` needs the right to browse users and holds personal data, which the docs say. A list that
fails is an error, as in the tables themselves. A row that another one pushed out of sight (decisions, "Lists that are paged by a number") would be removed and come back next time.

**Cost**, by the limits of J-2, J-24, J-43 and J-66, for 100,000 issues and pages of 5000 ids:

| | Ids | Full or refresh | Each night, 500 changed issues |
|---|---|---|---|
| `issues`, up to 100 simple fields | 20 | 100 | 1 |
| `issues`, all fields | 20 | 1000 | 5 |
| `comments`, `worklogs` | 20 | 1000, and more for issues with over 20 | 5 |
| `links` | 20 | 1000 | 5, and the neighbours |
| `changelog` | 20 | 100 per page of changes, and 100 for the keys | 2 |

To this come about 6 requests for the start of a run (`/myself`, fields, projects, `/jql/parse`).

## 4. Modules

### One run

1. **Options**, then the site: login of now, `/myself` (login proof and clock), fields read fresh, `/jql/parse`. A mistake ends here; the target database is untouched.
2. **Claim**: state tables, then the claim in its own transaction, which also compares the binding.
3. **Read** into temporary tables: `_jira_rows` (the target's columns), `_jira_changed (issue_id, project_id, updated)`, `_jira_ids`. No transaction on the target is open.
4. **Removals**: candidates = mirrored, not listed, not read in this run. `bulkfetch` for their project, without the limit of `PROJECTS`; then the reconciled search
   for the query. Matches: keep. Exists, but does not match (or is outside `PROJECTS`): `left_query`. Exists, and there is neither query nor `PROJECTS`: keep. Missing in both:
   `deleted`. If `bulkfetch` already shows more than the guard allows, the run stops before the slow search and says "up to n".
5. **Guard**, then **apply** in one transaction: DDL, delete, insert, `sync_issues`, state (`WHERE run_id = <mine>`), row in `sync_runs`.
6. On any error: roll back, release the claim if it is still ours, log.

ServiceNow reads inside the target's transaction. Reading first keeps that transaction short; the claim protects the target meanwhile.

Watermark: `max(old, least(max(updated) read, Date of /myself))`. If nothing was read it stays.

### Files

```cpp
// src/include/jira_sync_plan.hpp, src/pure/jira_sync_plan.cpp: decisions without DuckDB, tested by Catch2
struct SyncOptions { std::string deletes = "auto"; int64_t overlap_us, reconcile_us, refresh_us;
                     bool reconcile_scheduled = true, refresh_scheduled, full = false; int64_t max_delete = -1; };
struct Binding { std::string site, user, table, query; std::vector<std::string> project_ids; bool adf;
                 std::vector<BoundColumn> columns; bool all_fields; };          // BoundColumn {name, field_id, type}
enum class TableShape { ISSUES, REPLACED_CHILDREN, GROWING_CHILDREN, LINKS, LIST };
bool CheckOptions(const SyncOptions &, TableShape, std::string &error);
bool SameMirror(const Binding &then, const Binding &now, const std::string &target, std::string &error); // the stories' texts
struct ColumnPlan { std::vector<BoundColumn> read, added; std::vector<std::string> gone; std::string error; };
ColumnPlan PlanColumns(const Binding &then, const std::vector<BoundColumn> &available, const std::vector<std::string> &wanted);
struct RunKind { bool full, refresh, compare; };
RunKind WhatToDo(const SyncOptions &, const SyncTimes &state, int64_t now_us, bool columns_added);
bool ParseHttpDate(const std::string &header, int64_t &utc_us);
int64_t NextWatermark(int64_t old, int64_t newest_read, int64_t server_now);     // NONE for no value
enum class Fate { KEEP, LEFT, DELETED, CONTRADICTION };
Fate FateOf(bool fetched, bool matches, bool in_scope, bool restricted);        // step 4
bool GuardAllows(int64_t remove, int64_t rows_before, int64_t max_delete, int64_t &limit);

// src/include/jira_internal.hpp, src/ext/jira_internal.cpp: SQL on a connection of its own
class Internal { public: explicit Internal(ClientContext &caller);              // copies settings, pushdown on
	Rows Run(const string &sql, bool forward_interrupt = true); Value One(const string &sql);
	bool TableExists(...); vector<pair<string, string>> TableColumns(...); };
string Quote(const string &); string Literal(const string &);

// src/include/jira_sync_source.hpp, src/ext/jira_sync_source.cpp: what is asked of Jira besides SQL
struct SiteNow { Myself me; int64_t server_us; shared_ptr<const Metadata> metadata; };
SiteNow BeginSync(ClientContext &, const Attached &, const string &query);       // step 1
using IdSink = std::function<void(const std::vector<std::string> &ids)>;
void ListIssueIds(ClientContext &, const Attached &, const JqlParts &query, const IdSink &);     // SearchPages, ids alone
struct Existing { std::map<string, string> project_of; };                       // id -> project id, of those that exist
Existing FetchExisting(ClientContext &, Site &, const vector<string> &ids);      // IssueFetch; issueErrors throw
std::set<string> StillMatching(ClientContext &, const Attached &, const JqlParts &query, const vector<string> &ids);

// src/include/jira_sync_store.hpp, src/ext/jira_sync_store.cpp: the target database; no request
class SyncStore { public: SyncStore(Internal &, Target); void Prepare(); Claimed Claim(const Binding &, bool full, const string &run_id);
	RunCounts Apply(const ApplyPlan &);                                           // one transaction
	void Release(const string &run_id, const string &error); };

// src/ext/jira_sync.cpp: the function, the order of the steps, the SELECT of each table
void RegisterSync(ExtensionLoader &loader);                                      // jira_register.hpp
// src/ext/jira_query.cpp: CheckJql moves out of its anonymous namespace, declared in jira_jql_check.hpp
```

`_jira.sync_state`: `target` (primary key where the database has them), `site, "user", "table", query, projects, rich_text, fields, columns` (JSON: name, field id, type), `generation, watermark,
last_reconcile, last_refresh, target_rows, running_since, run_id`. Texts that a user can read (`fields`) hold names; what is compared are the ids in `columns`.

### What is taken over

| From ServiceNow | How |
|---|---|
| `Internal`, `Quote`, `Literal`, `TableExists`, `TableColumns` | copy; the watcher asks `QueryCanceller(caller).Stopped()` instead of `IsInterrupted()` |
| Setup with retries, `IsRaceLoss`, the claim, release after a failure, target parsing, the output row | copy into `SyncStore` and `jira_sync.cpp`, with the `run_id` check of P-13 |
| `Minus`, `Least`, `Greatest`, the guard, the clock | rewrite as pure functions with tests |
| `ReadAudit`, `Present`, `InList`, `_sn_fill` | not taken |

**Copy, do not share yet.** Common code would have to live in `datazoo-http`, which knows no SQL, or in `duckdb-compat`, which is header-only and only bridges versions. About 200
lines are really equal, and moving them means changing a released extension for no gain of its users. If a third extension needs a mirror, `Internal` and `SyncStore` are the parts to move:
their interfaces above name neither Jira nor issues, except for `sync_issues`. The two fixes for ServiceNow (P-13, the time limit) should be reported there now.

### DuckDB 1.5.6 and 2.0

| Difference | Where it matters |
|---|---|
| Named parameters, bind names, cardinality, rows of a result, catalog lookup | all in `duckdb_compat` already (`AddNamedParameter`, `AssignBindNames`, `FetchRows`, `GetEntry`) |
| 1.5 binds a macro's body at `CREATE` with placeholders | options are checked when the run starts |
| 1.5 plans `IN getvariable(...)` as `contains` | handled by the scans (decisions, "Comments and worklogs"); a test counts the requests on both lines |
| 2.0 has `max_execution_time`, which `IsInterrupted()` misses | the watcher; a test on 2.0 only |
| Waiting requests: DuckDB's async pool on 2.0, threads of the scan on 1.5 | the run holds the caller's thread while an internal query runs: test with `SET threads = 1` on both |
| `ducklake` is a separate binary for each version | the CLI script runs once per line |

### Shared with the writes

1. **Remembered ids.** The writes keep the ids that they changed for 10 minutes per login (`duckdb-layer.md` §8). `jira_sync` must see them: added to the ids that are read as
   changed, and to the candidates of step 4 even if they are listed. One interface on the `Site`, owned by the writes: `std::vector<std::string> RecentIssues() const`. Until it exists the sync calls nothing.
   `nightly_mirror` needs it.
2. **`CheckJql`** exported from `jira_query.cpp`; `jira_register.hpp` and `jira_extension.cpp` get one line from each side.
3. **Story marks and `test/sql/SLICE`** (P-19), and the two stories that need both.
4. **The mock**: `changes.py` and `control.py`. One implementer for both designs, or the sync's part first.
5. **Measurements**: M-9 (rest) and M-18 serve both. Numbers: the sync takes M-26 to M-32 and J-72 to J-81; the writes should start behind them.
6. `docs/decisions.md`, `docs/reference.md`, `docs/errors.md`: a section each.

## 5. What the mock lacks

It has: moves, edits, deletes, new comments, worklogs and links, removed links, renamed fields and projects, `index_lag`, `reconcileIssues`, `issue_errors`, revoked logins, changes in the
middle of a scan (`do`). `Date` comes from its HTTP server; one mock test should pin that.

| Needed | For |
|---|---|
| `edit_comment`, `delete_comment`, `edit_worklog`, `delete_worklog`, and a setting `moves_updated`: which of these, `delete_link` and the deletion of a linked issue move `updated` (default: none, the worst case) | P-12 |
| `rename_status`, `rename_sprint`, `rename_version` | refresh |
| `set_updated: {"SUP-1": "<time>"}`, also in the future or years ago | watermark, window |
| `clock_offset`, and an answer without `Date` | P-2 |
| `freeze_index` / `thaw_index` instead of seconds of `index_lag`, and `unlist: ["SUP-1"]`: exists, but no search finds it unless it is reconciled | P-5, P-11, without sleeping |
| `hide_projects` and `hide_issues` for the logged-in user, at run time (today `hidden_projects` is fixed per user, `auth.py`) | P-6 |
| `omit: [ids]` for `issue/bulkfetch` and `changelog/bulkfetch`: left out of the answer without an entry in `issueErrors` | P-5b, P-7 |
| `archive_project` | P-10 |

## 6. Work packages

The rules of `duckdb-layer.md` §15 hold: a package owns its files, tests are seen red first. **[S]** marks the delicate ones: a mistake loses rows without an error. The others are well defined.

| Package | Files owned | First red test | After |
|---|---|---|---|
| **S0** Story marks | `scripts/story_slice.py`, `mock/tests/test_story_slice.py`, `test/sql/SLICE`, the marks in `test/sql/stories/*` | `test_story_slice.py`: slices `1 2 3 4 7` keep `mirror_a_project` and leave out `nightly_mirror` and every part of slice 6 | – |
| **S1** Interfaces | all headers of §4 with stubs, `jira_register.hpp`, `jira_extension.cpp`, `jira_query.cpp` (only `CheckJql`), `src/ext/jira_sync.cpp` up to bind, `test/sql/mock/sync_options.test` | `sync_options.test`: no target, a target in a Jira catalog, inside `BEGIN`, a macro | S0 |
| **S2** Mock | `mock/mock_jira/{changes,control,faults,search,issues}.py`, `mock/tests/test_sync_support.py` | one pytest per line of §5 | – |
| **S3** Plan **[S]** | `src/pure/jira_sync_plan.cpp`, `test/cpp/test_sync_plan.cpp` | `NextWatermark`: a record of 2030, nothing read, a clock behind the old watermark; then every pair of `FateOf`; a renamed label beside a new field with the old name | S1 |
| **S4** Internal connection | `src/ext/jira_internal.cpp`, `test/duckdb/test_internal.cpp` | a caller with `jira_pushdown = false`: the connection has it on; the caller's interrupt ends a running query | S1 |
| **S5** Source **[S]** | `src/ext/jira_sync_source.cpp`, `test/duckdb/test_sync_source.cpp` | an issue that is unlisted but exists is found by `StillMatching`; one of `issue_errors` throws; 5001 ids; a login revoked between two pages | S1, S2 |
| **S6** Store **[S]** | `src/ext/jira_sync_store.cpp`, `test/duckdb/test_sync_store.cpp` | two claims at once: one wins; a claim taken over by another run: `Apply` fails and changes nothing; a foreign table stays | S1, S4 |
| **S7** `issues` **[S]** | `src/ext/jira_sync.cpp`, `test/sql/mock/sync_{basic,deletes,safety,schema,concurrent,requests,refresh}.test` | `sync_basic.test`: full, nothing changed, one edited, one new, one deleted; the mirror equals the table after each | S3 to S6 |
| **S8** Child tables **[S]** | `src/ext/jira_sync_children.cpp`, `test/sql/mock/sync_children.test` | an issue without comments is not `restored` on the second run; then an edited comment that does not move `updated` is there after a refresh; a removed link; a changelog that Jira left out stays | S7 |
| **S9** Lists | `src/ext/jira_sync_lists.cpp`, `test/sql/mock/sync_lists.test` | a renamed sprint is `updated = 1`; `overlap` is an error; an archived project keeps its versions | S7 |
| **S10** DuckLake, cancelling, sandbox | `scripts/stock_ducklake.sh`, `mock/e2e/test_sync.py`, its lines in `Makefile` | two snapshots for each run; Ctrl-C in the middle of a load: target as before, claim free; external access off: no request and no schema `_jira` | S7 |
| **S11** Docs | `docs/mirror.md`, `README.md`, `docs/{reference,errors,decisions,architecture}.md`, `scripts/run_readme_tests.sh` | the nightly script of the guide runs twice, in two processes | S8, S9 |
| **S12** Contract tests | `mock/contract/test_sync_contract.py`, `docs/assumptions.md` | the requests of §7 | S2; a real site |
| **S13** Closing **[S]** | the story, fixes with a red test | `mirror_a_project` on both lines, in a stock CLI and live; sanitizers with `sync_basic` and `sync_concurrent`; a review | all |

At the same time, without a common file: **S0, S2** · then S1 · then **S3, S4, S5, S12** (S6 when S4 is there) · then S7 · then **S8, S9, S10** · then S11 and S13. S7 calls one function each of S8 and S9, whose stubs
come with S1. `nightly_mirror` closes with the writes.

## 7. Measurements

On the test project, through `guard.py`, with issues of the run. "Moves" means: read `GET /issue/<id>?fields=updated` before and after. The guard must first allow
the PUT and DELETE requests marked ⚑.

| # | Before | Question | Requests |
|---|---|---|---|
| **M-26** (rest of M-9) | S8, D-1 | Does editing or deleting a comment or worklog move `updated`? | ⚑ `PUT /rest/api/3/issue/<id>/comment/<cid>` with a new `body`; ⚑ `DELETE` of it; ⚑ `PUT /rest/api/3/issue/<id>/worklog/<wid>?notifyUsers=false` with `{"timeSpentSeconds": 120}`; ⚑ `DELETE` of it with `?notifyUsers=false` |
| **M-27** | S8 | Does removing a link, or deleting its other end, move `updated` of what remains? | `POST /rest/api/3/issueLink`; ⚑ `DELETE /rest/api/3/issueLink/<lid>`; a second link, then `DELETE /rest/api/3/issue/<other>` |
| **M-28** | S8 | Does a child write into its parent's history, though `updated` stays? | ⚑ `PUT /rest/api/3/issue/<child>` with `{"fields": {"parent": {"key": "<epic>"}}}`; `POST /rest/api/3/changelog/bulkfetch` with both ids |
| **M-29** | S5 | Is `Date` on every answer, and how far is it from Jira's own clock? | `GET /rest/api/3/myself`, `PUT` an edit, read `updated`: `Date` before ≤ `updated` ≤ `Date` after, 20 times |
| **M-30** | S5 | The two proofs of a deletion. | delete an issue; at once `POST /rest/api/3/issue/bulkfetch` `{"issueIdsOrKeys": [id], "fields": ["project"]}` and `POST /rest/api/3/search/jql` `{"jql": "project = <P> AND id IN (<id>, <living>)", "fields": ["id"], "reconcileIssues": [id, living]}` |
| **M-31** | S5 | Does a reconciled search see at once that an edited issue left the query, with 50 ids? | 50 issues, remove a label from 25; `{"jql": "labels = \"<run>\" AND id IN (<50 ids>)", "reconcileIssues": [<50 ids>], "maxResults": 5000, "fields": ["id"]}` |
| **M-18** (open) | closing | A moved issue: id, `updated`, history | by hand between two test projects, then `bulkfetch` with the id and with the old key |
| **M-32** | closing | Lost permission: what do `bulkfetch`, search and `/project/search` say? | second user: remove the right to browse the project, then the requests of M-30 (also J-27, J-35) |

Not needed after all: **M-25** (`WAS`, `CHANGED` look back one year). The sync writes neither; a user's `query` may, and a warning in the answer is an error already. Not worth a site: a page of 5000 ids, as
the code takes what comes. An archived project (J-59) needs an administrator; until then P-10 is "mock-verified, site open".

M-26 decides most: if all four move `updated`, the refresh of comments and worklogs is only a safety net.

## 8. Decisions

### For the user

**D-1. How often does a mirror read everything again by itself?** Without it, edited and deleted comments, removed links and renamed statuses can stay wrong for ever.
- (a) **every 7 days** (`refresh_every := INTERVAL 7 DAY`), as ServiceNow compares its ids. For 100,000 issues about 100 to 1000 requests a week and table. **Recommended.**
- (b) every day: a mirror is at most a day behind, at the price of a full load each night
- (c) never, unless asked for: cheapest; the docs must then say that comments and links are not reliable
- (d) by table: every day for `comments`, `worklogs`, `links`, every 7 days for the others

**D-2. When is `jira_sync` released?** The first release is planned as read-only and without it.
- (a) **as planned: first release now, the mirror in the next one, before the writes.** **Recommended**: nothing waits, and `mirror_a_project` proves it live
- (b) the first release waits for the mirror
- (c) mirror and writes together, so that `nightly_mirror` passes in full before anybody uses it

**D-3. What may be set up on the test site?** M-18 needs a second test project, M-32 a second user with few rights; both need an administrator.
- (a) **a second project now, the user when the writes need it anyway** (M-6, M-15). **Recommended**: moves are common, and lost permission is guarded by the second proof, the check of projects and the limit
- (b) both now
- (c) neither: moves and lost permission stay "mock-verified, site open"

**D-4. How careful is the guard with small mirrors?** max(5 %, 100 rows) lets a mirror of 90 issues lose 89.
- (a) as ServiceNow, plus "never all rows"
- (b) **max(5 %, 20 rows)**, plus "never all rows": a nightly job stops more often after a clean-up and names the `max_delete` to write. **Recommended**, since small projects are the rule in Jira
- (c) 5 % without a minimum: safest, and tiresome for small projects

### Chosen here, to be objected to in the review

- `deletes` keeps ServiceNow's words; `reconcile_every` defaults to every run.
- An added field turns the run into a refresh. A refresh moves the watermark by the same rule as any other run.
- All twelve tables can be mirrored, each by its own call. No call for a whole project: one failure would leave tables of different age, and ServiceNow has none either.
- Rows of a deleted issue go, in child tables too. Who wants to keep them uses `deletes := 'none'`.
- No soft deletes, no history of the mirror itself: DuckLake's snapshots do that.
- `query` with `ORDER BY` is refused rather than ignored.
- `overlap := INTERVAL 0` is allowed, as in ServiceNow; the docs advise against less than 10 minutes (J-34).
- A claim is stale after 6 hours, as in ServiceNow, now without harm (P-13).
- A mirror holds what its login may see, without Jira's rights: the docs repeat ServiceNow's warning.
