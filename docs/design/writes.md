# Writes: review of the design, and the plan to build them (slice 6)

[duckdb-layer.md](duckdb-layer.md) §8 says what writing does. This document compares it with the ServiceNow extension, corrects it where
the code or [assumptions.md](../assumptions.md) say otherwise, and cuts the work into packages. Where the two differ, this one holds.
No code exists yet. Line numbers are those of commit 4989080; `sn:` is the ServiceNow repository, `lib:` is `datazoo-http` at 95b07d9.

The rules that decide everything else: writes go one after the other in the order they were staged; a write whose answer was lost is never sent again;
what is not certain is `unknown`, not `applied`.

## 1. Parity with ServiceNow

| ServiceNow | Jira | |
|---|---|---|
| INSERT, UPDATE, DELETE staged per statement, sent at COMMIT; ROLLBACK sends nothing | same | |
| a transaction does not see its own changes | same | |
| only named columns are sent, NULL clears | same | |
| `servicenow_last_commit()` | same, `jira_last_commit()` | has `key`, `summary`, `may_have_mailed`; no route, import or IRE columns |
| outcomes `applied`, `rejected`, `unknown`, `skipped`; one text for COMMIT | same | texts in §2, P-10 |
| verification `matched`, `different`, `unverifiable` | same | read with `returnIssue`, `bulkfetch` or the created row |
| strict writes | same, but **missing from the design**: only the setting exists (`jira_settings.cpp:93`), no text, no story | P-10 |
| most rows to write, most to delete, per transaction | same, 1,000 and 100 instead of 10,000 and 1,000; **texts missing** | P-10 |
| 256 MB of staged values at most | **missing from the design** | same limit, P-10 |
| the same record twice in one UPDATE is refused; in a DELETE it counts once | UPDATE is in the design, **the DELETE rule and the text are not** | P-10 |
| DELETE needs `ALLOW_DELETE` and a `WHERE`, also with `USING`, prepared, and without the optimizer | same; the design names only the simple case | check before the optimizer, `sn_write.cpp:880-1003` |
| `RETURNING`, `MERGE`, `ON CONFLICT`, `DEFAULT VALUES` refused | same; `DEFAULT VALUES` is **missing** | P-15 |
| bulk update from a local table (`UPDATE ... FROM`) | works, with **one PUT per row**: no bulk edit (§8). The join is not sent to Jira, so repeat the keys: `WHERE key IN (...)`. README | not in the design |
| 50 changes in one Batch API call, order inside it free | different: 50 creates per request, everything else one request each | slower; M-W7 measures how much |
| two transactions at once | same: each sends its own changes, each connection has its own log, no conflict check. Different: status and rich text are compared before they are written | test **missing** |
| one writing database per transaction (DuckDB's rule) | same | |
| external access switched off before COMMIT | same: "nothing was sent", all `skipped`, the log is written | test **missing** |
| cancelled during COMMIT | better: the library waits for the answer of a write that is out (`lib:src/http/exchange.cpp:286-287`), so Ctrl-C takes effect between two requests and makes nothing `unknown`. It can take as long as the time-out | **missing from the design** |
| a new record and its child in one transaction (ids made by the client) | does not apply: Jira gives id and key at COMMIT | two transactions |
| display values resolved while staging | same for users and named values | |
| reference, choice and journal rules, currency, import sets, IRE, `WRITE_ROUTES`, `servicenow_batch_size` | does not apply | |
| – | only in Jira: transitions, comments and worklogs, mails, the marker, rich text guard, own writes seen at once | |

## 2. Problems in §8 and what to do

**Lost, doubled or misjudged writes**

**P-1. COMMIT cannot use `Site::Ask`.** It reads the secret again for each request (`jira_site.cpp:310`, `:272-277`). DuckDB takes the transaction away
before it commits (`duckdb/src/transaction/transaction_context.cpp:67-69`), and a secret is read through the active transaction (`jira_secret.cpp:92`), which then is an internal error
(`transaction_context.hpp:32-35`). It also turns every failure into an exception (`jira_site.cpp:338-343`), so whether the request was sent is lost.
*Fix:* `Site::Write` (§3) uses the login captured while staging, reads no secret, and returns the library's `Outcome` unchanged. The secret is compared once
per statement while staging; two statements of one transaction with different logins are an error.
Proven for 2.0.1 by reading, not by running; package 7 starts with a test on both lines.

**P-2. A revoked token can look like a successful delete.** §8 settles a lost delete by "gone is `applied`" (line 403). With a wrong token Jira answers as
if the issue did not exist (J-13), so `bulkfetch` leaves it out.
*Fix:* "gone" counts only in an answer that `Site::Proven` accepts (J-45 was measured for `bulkfetch`), and if the issue's project is still visible. Otherwise `unknown`.
COMMIT starts with `/myself`: a dead login is found before anything is sent.

**P-3. A 404 or 401 for a write is not defined**, and what a wrong token gives for PUT, POST and DELETE is not measured (M-W4). *Fix, until measured:* after
a 401, 403 or 404 without the right `X-AACCOUNTID`, `/myself` is asked once. Login dead: this change is `rejected`, the flush stops, the rest is `skipped`, and the text is error 5.
Login good: it is the answer for this row, and the flush goes on.

**P-4. Which key belongs to which row rests on their order.** `ParseBulkCreate` gives the created issues to the rows without an error, in order (`jira_bulk_create.cpp:43-61`).
J-18 confirms positions only for the *failed* rows. If the order were ever different, `jira_last_commit()` would give wrong keys to a user who joins on `seq`.
*Fix:* the `bulkfetch` that verifies also asks for the marker, and its `row` decides. If a marker is missing, order plus an equal summary is accepted;
otherwise the row is `applied`, `unverifiable`, and says so. Needs M-W1: J-49 measured `properties` with a single create, not with `issue/bulk`.

**P-5. 30 seconds do not settle a lost create.** The search was once 2 to 6 minutes behind (J-34), and 50 creates take 16 to 23 s, so Jira may still be busy when the search starts.
"Not found" therefore proves nothing, and the row must never become `rejected` (ServiceNow does that, as it can read by id: `sn:docs/design/writes.md` §5.2).
*Fix:* stay with `unknown`, and give the user the way to look later: `error_message` names the commit id and the query. See decision D-2.

**P-6. The second send for silent edits is a risk we do not need.** §8 (lines 384-386) compares `updated` before and after, and sends again if nothing moved. It rests on
M-6, and a colleague's edit in between can mislead it.
*Fix:* ask `/mypermissions` once per project and COMMIT. A user without the right to administer gets no `notifyUsers=false` from the start: for him Jira has no silent way, so this is
what the user decided ("sent anyway"), with one request. The resend stays only after a clear refusal (4xx). If `/mypermissions` fails, the edit is sent silently, verified,
never sent again, and `may_have_mailed` is NULL.

**P-7. A change after a failed one.** §8 does not say what happens to a transition whose edit of the same row was rejected. Sending it would close an issue without its new text.
*Fix:* as ServiceNow (`sn_flush.cpp:267-294`): once a change of an issue did not end `applied`, later ones of that issue are `skipped`; other issues go on.

**P-8. Answers that §8 does not define.** *Fix:*

| Answer to a change | Row | Flush |
|---|---|---|
| 2xx, readable | `applied`, verified | goes on |
| 2xx, body unreadable: PUT | `applied`, `unverifiable` | goes on |
| 2xx, body unreadable: create, comment, worklog | `unknown`, settled by the marker | stops |
| 400, 409, 413, 422 and other 4xx | `rejected` with Jira's words | goes on |
| 401, 403, 404 | P-3 | P-3 |
| 429 | did not run: repeated by the library up to `jira_max_retries` | |
| 429 still, or a pause longer than `jira_max_retry_wait` | `skipped` | stops |
| 3xx, or HTML instead of JSON | `unknown`: a proxy answered, and it is not known what Jira saw | stops |
| 5xx, no answer (`Sent::MAYBE`, `YES`) | `unknown`, then settled | stops |
| no connection (`Sent::NO`) | `skipped` | stops |
| 5xx for one element of a bulk create | `unknown` for that row, settled by the marker | stops after this answer |

`ParseBulkCreate` calls every 4xx without a list of errors `REJECTED` for all rows (`jira_bulk_create.cpp:86`). For 401 and 429 the executor must decide before it asks that function.
Settling needs a canceller of its own with a deadline of 30 s; with the query's own it would end at once after Ctrl-C.

**P-9. An issue can leave `PROJECTS` before COMMIT.** It is checked while staging only (§11, "checked again while staging"). *Fix:* before the first change of an
issue, `project` is read again, 100 issues per `bulkfetch`, together with status and rich text where §8 needs them. Outside: `rejected`, "not sent: SUP-7 is now in project HR". That is one
more request per 100 changes, and for a delete there is no way back. Between that read and a write late in the block time passes; status and rich text are therefore read again right before their own change, as §8 says.

**Contradictions and gaps**

**P-10. Texts that §12 lacks.** *Fix:*

| Case | Text |
|---|---|
| too many changes | `This transaction would send 1200 changes to Jira; jira_max_write_rows allows 1000. Narrow the statement, or SET jira_max_write_rows = 1200` |
| too many deletes | `This transaction would delete 140 issues in Jira; jira_max_delete_rows allows 100. Narrow the WHERE clause, or SET jira_max_delete_rows = 140` |
| too much text | `This transaction would send more than 256 MB of values to Jira: COMMIT it in parts` |
| a row twice | `UPDATE would change DEV-7 twice: make the join match one row per issue` |
| strict | `Jira stored 3 of 50 changes differently than sent; all 50 stay applied, do not run them again. See jira_last_commit()` |
| unknown | `The outcome of 1 change is unknown (<cause>): check the issue before retrying. Of the others, 2 were applied and stay applied. See jira_last_commit()` |
| login or network, nothing sent | `COMMIT could not reach Jira, so nothing was sent: <why>. Of 2 changes, 2 were skipped (not sent). See jira_last_commit()` |
| cancelled | `COMMIT was cancelled. Of 3 changes, 1 was applied and stays applied (Jira has no rollback) and 2 were skipped (not sent). See jira_last_commit()` |

The stories write `1 of 1 changes` (`limited_user.test:79`, `workflow_rules.test:87`), ServiceNow `1 change`. Keep the stories' form after "of", and singular elsewhere.
Our texts end without a full stop; Jira's own message brings or lacks one, so exactly one is put between it and `See`.
Changes are named `insert of row 3 ('<summary>')`, `update of SUP-2`, `transition of SUP-7`, `delete of SUP-2`, `comment on DEV-7`, `worklog on DEV-7`.

**P-11. "Already in that status".** Line 368 decides it at COMMIT, "not while staging". But staging looks for a transition (line 361), and a workflow need not have one to the present status: error 14 would come first.
*Fix:* staging accepts it without looking for a way. At COMMIT the issue is read: still there is `applied` with nothing sent, `may_have_mailed` false; changed is `rejected` (error 19).

**P-12. Labels in Jira's messages.** `DescribeError` writes `Issue Type (issuetype): ...` (`jira_error.cpp:125`). Story and error 16 want `Issue Type: Specify a valid issue type` (`bulk_import.test:69`).
*Fix:* the id in brackets for custom fields only, where labels can repeat.

**P-13. One row, two changes.** An UPDATE of status and other columns gives an edit and a transition. *Fix:* `seq` counts changes, so both have a number; the caps count changes too.
For an INSERT `seq` is the row number, as `bulk_import` uses it. The statement itself returns the number of rows.
Which column goes where: everything goes with the edit, as that is silent and answers with the stored values. With the transition go only `resolution` and fields that the transition requires. The guard allows only `resolution` there (`guard.py:321-325`).

**P-14. Own writes in other tables.** §8 speaks of the scan of `issues`. `comments`, `worklogs`, `changelog` and `links` list their issues through the same `ReadBlocks`
(`jira_issue_scan.cpp:655`), and `team_writes` reads them right after a write. *Fix:* the remembered ids are added in `ReadBlocks`, once for all. No filter is lost: DuckDB checks all of them again.
Way `SEARCH` and `COUNT` (`:450-459`) must ask first whether ids are remembered.

**P-15. Statements that die inside DuckDB.** `DELETE ... RETURNING customfield_x` (2.0.1) and `RETURNING rowid` (both lines) are internal errors before `PlanDelete` runs (`duckdb-layer.md:666`).
UPDATE and DELETE on `comments` and `worklogs` give DuckDB's words, as `FixedSiteTable` has no row id (`jira_catalog.cpp:173`).
*Fix:* a spike in package 9: does `pre_optimize_function` run early enough to see `return_chunk`? If not, the parser or binder hook, or a documented DuckDB error. The text for the others: `Jira comments can only be inserted here; change or delete one with jira_request`.

**P-16. When is a transition verified?** The answer is 204 without a body (J-23). *Fix:* read in blocks after the last change, and before the next change of the same issue. If only the read fails, the row is `applied`, `unverifiable`.

**P-17. `jira_request` and lost answers.** It sends at once, outside the transaction; ROLLBACK does not take it back, and it does not count for the caps. The README has to say so. It throws `Jira did not answer ...` after a write that may have
arrived, and advises about repeats. *Fix:* for a write with `Sent::MAYBE` or `YES`: `... The change may have been made: look before you run it again`. It also needs `BodyRemoves` (`duckdb-layer.md:665`), and must remember the issue in its path.

**P-18. Names of users.** `/users/search` lists everybody and is 403 without the right to browse users (J-42; the 403 is not checked). *Fix:* the list is read once per statement and only if a name was written; a 403 advises
`{'id': '<account id>'}`.

**Facts that §8 uses and assumptions.md does not have:** that `notifyUsers=false` is silent, refused or ignored (M-6); that Jira refuses to delete an issue with other sub-tasks, and what happens to
the stories of a deleted epic; that a sprint set to NULL leaves closed sprints; that a list is refused for a sprint (J-61 says "not checked"); transitions with fields (M-10); hidden issues (J-27); that write answers carry
`X-AACCOUNTID`. M-W1 to M-W8 measure them.

**Out of date:** M-5 and M-7 are answered (J-48, J-49), and with them "without M-7 ..." and "Until M-5 ..." in §8 go. `returnIssue` and `properties` are in the mock (§4). L-2 is not needed (§3).

## 3. Modules

Pure code is tested with Catch2 and has no DuckDB header. `CMakeLists.txt` collects files by pattern, so new files touch no shared list.

| File | Holds |
|---|---|
| `src/include/jira_change.hpp` | the types all others share |
| `src/pure/jira_flush.cpp` | the state machine: what is sent next, what an answer means, what COMMIT says |
| `src/pure/jira_encode.cpp` | a value and its `FieldKind` to Jira's JSON; bodies of create, edit, comment, worklog, with marker |
| `src/pure/jira_verify.cpp` | sent against stored |
| `src/pure/jira_transitions.cpp` | which transition, and errors 14 and 15 |
| `src/ext/jira_write.cpp` | plans, sinks, staging, caps |
| `src/ext/jira_commit.cpp` | transaction manager, executor, settling |
| `src/ext/jira_last_commit.cpp` | the log and its function |
| `src/ext/jira_recent.cpp` | ids changed in the last 10 minutes, per login (`LoginState`, `jira_site.cpp:208`) |

```cpp
// jira_change.hpp
enum class ChangeOp { INSERT, UPDATE, TRANSITION, DELETE, COMMENT, WORKLOG };
enum class Outcome { PENDING, APPLIED, REJECTED, UNKNOWN, SKIPPED };
enum class Verification { NONE, MATCHED, DIFFERENT, UNVERIFIABLE };
enum class Mailed { NO, YES, NOT_KNOWN };

struct SentField { std::string id, label; FieldKind kind; std::string json; };   // json: as it goes to Jira
struct Seen { std::string project_id, status_id, status_name; std::map<std::string, std::string> rich_text; };

struct Change {
	size_t seq, statement;                  // creates of one statement share a request
	ChangeOp op;
	std::string issue_id, key, summary;     // id empty: not created yet
	std::vector<SentField> fields;
	std::string transition_id, to_status;
	Seen staged;                            // what the statement read
	// result
	Outcome status; Verification verification; Mailed mailed;
	int http_status; std::string error_message, error_detail;
};

// jira_flush.hpp: decides; sends nothing
struct Step {
	enum Kind { READ, WAYS, SEND, READ_BACK, FIND_CREATED, DONE } kind;   // WAYS: transitions of one issue
	std::vector<size_t> changes;            // READ, READ_BACK: at most 100; SEND: one, or up to 50 creates
};
struct Reply {
	enum Kind { ANSWERED, NOT_SENT, LOST } kind;   // from the library's Sent
	int http_status; std::string body, cause;
	bool proven;                            // the answer, or /myself after it, named our user
};
class Flush {
public:
	Flush(std::vector<Change> changes, std::string commit_id, FlushOptions options);
	Step Next();
	void Done(const Step &step, const Reply &reply);
	void MayStaySilent(const std::string &project_id, bool administers, bool known);
	void NotStarted(const std::string &why);
	void Cancel();                          // between two requests
	const std::vector<Change> &Changes() const;
	std::string ErrorText(bool strict) const;      // empty: COMMIT succeeds
};

// jira_encode.hpp, jira_verify.hpp, jira_transitions.hpp
bool EncodeField(const FieldMeta &field, const WrittenValue &value, SentField &out, std::string &mistake);
std::string Marker(const std::string &commit_id, size_t row);
bool ReadMarker(const std::string &json, std::string &commit_id, size_t &row);
Verification Compare(const std::vector<SentField> &sent, const std::string &issue_json, std::vector<std::string> &different);
struct Way { std::string id, name, to_id, to_name; std::vector<std::string> required, on_screen; };
struct Choice { const Way *way; std::string mistake; };          // mistake: error 14 or 15
Choice ChooseWay(const std::vector<Way> &ways, const Change &change, const std::string &catalog);

// additions to what exists
bool IsPlainText(const std::string &adf);                        // jira_adf: paragraphs, text, hard breaks, no marks
std::string BodyRemoves(const std::string &path, const std::string &body);   // jira_request_rules: what it would remove
Request Create/Edit/Delete/Transitions/Transit/Comment/Worklog/MyPermissions(...) const;    // jira_site_api
datazoo::http::Outcome Site::Write(ClientContext &, const Request &, const datazoo::http::Canceller &);   // P-1
void Site::Remember(const std::vector<std::string> &issue_ids);  std::vector<std::string> Site::Recent();
```

Rich text is compared as text: `AdfToText(stored)` with `AdfToText(TextToAdf(sent))`, as `TextToAdf` drops control characters.

**Reused as it is:** `ParseBulkCreate`, `CreateBatches`, `ParseError`, `TextToAdf`, `MaySend`, `SuggestAttach`, the settings, `SiteNames`, `Proven`, and `issues`' row id, which is the issue id.
`BindUpdateConstraints` is already empty (`jira_catalog.cpp:101`), without which a list column would turn an UPDATE into delete and insert.
**Copied from ServiceNow and adapted, not shared:** sinks that buffer per statement and append in `Finalize`, the transaction manager that never lets an exception out, the log per connection, the DELETE check (`sn_write.cpp:720-840`, `:880-1003`).

**`datazoo-http`: no change needed.**
- *L-1 is covered.* `Policy::judge` can answer `throttled = false`. On our side, `RetryPolicy` still remembers every pause for the whole site (`jira_retry.cpp:39-45`): it must leave out `RateLimit-Reason: jira-per-issue-on-write`.
- *L-2 does not exist and is not needed.* There is only `TransportConfig::read_timeout` (`lib:httplib_transport.hpp:29`). §10 rejects a second transport because it "splits the pool", but a write never uses the pool: it gets a connection of its own (`lib:src/http/exchange.cpp:279-283`).
  So `Wire::TransportOf` (`jira_site.cpp:85`) takes the time-out into its key, and writes use one of 180 s.
- The library repeats a write only after a 429 or if it surely was not sent; never after 502 to 504 or a lost answer.

**DuckDB 1.5.6 and 2.0.1** (from `sn_write.cpp`; hidden in `duckdb_compat` where it has a helper):

| | 1.5.6 | 2.0.1 |
|---|---|---|
| `ON CONFLICT` | arrives in `PlanInsert` as `action_type` | arrives as `MERGE` |
| which columns an INSERT names | `column_index_map` | empty entries in `bound_defaults` |
| a cast in a `WHERE` | an expression class | a function |
| `enable_optimizer` | field of the configuration | a setting |
| `max_execution_time` during COMMIT | does not exist | interrupts between two requests |

**A writable ATTACH while this is being built.** `main` publishes binaries. So until the last package a writable ATTACH works only for a loopback address with `jira_allow_insecure_loopback`; for a real site it stays refused.
The mock and the contract proxy are both on loopback, so every test can run.

## 4. What the mock still lacks

There already: `returnIssue`, `properties`, `expand=properties`, `deleteSubtasks`, dropped answers before and after the change, changes made in between (`do`), `index_lag`, revoked logins.

1. **Workflows per issue type.** All statuses are reachable from everywhere, under the status' own name (`issues.py:146-164`). Needed in SUP: Bug To Do → In Progress → Done by Close (31) or Reject (41), and back to To Do; Task anywhere. A transition that is not open now: 400.
2. **`fields` in a transition**: ignored today, and the resolution is always `Done`. Needed: `resolution`, a required field, `expand=transitions.fields`, and `expand=transitions` in `bulkfetch`.
3. **`/mypermissions`**, with `projectKey` and `permissions`: the route does not exist, and the parameters are unknown (`app.py:17`). The admin administers, the agent does not.
4. **`notifyUsers=false` without the right**: ignored today. Three answers by a control: refused, parameter ignored, edit ignored. And a record of the mails (`GET /__mock/mails`), so that a test can compare `may_have_mailed` with the truth.
5. **Faults:** a 5xx, a 429 with `jira-per-issue-on-write`, and HTML *after* the change was made (today such a fault replaces the request); a 5xx for one element of `issue/bulk`; created issues in another order (P-4).
6. **`update` in an edit** (`comment`, `worklog`, `issuelinks`, `attachment`), to show what `BodyRemoves` stops.
7. **The guard** must let the measurements of §6 pass (`expand` of `bulkfetch`; sub-tasks of the run). Each new behaviour gets its assumption and, once measured, its contract test.

## 5. Packages

One implementer each. "Delicate" means: review by a second person, table-driven tests for every row of P-8 and of the lost-answer table.

| # | Package | Files it owns | First red test | After | |
|---|---|---|---|---|---|
| 0 | Types and headers of §3 with stubs; correct §8, §10, §12 to §14 of `duckdb-layer.md` by §2 | `jira_change.hpp`, new headers | the build | – | defined |
| 1 | Mock: §4 | `mock/` | `test_workflow.py`: a SUP bug cannot go from To Do to Done | – | defined |
| 2 | Values: `EncodeField`, marker, `Compare`, `IsPlainText` | `jira_encode`, `jira_verify`, `jira_adf` | `test_encode.cpp`: `{'id': ['12']}` for a sprint is `12`; two ids are a mistake | 0 | defined |
| 3 | **Flush** | `jira_flush` | `test_flush.cpp`: a create whose answer is lost is never given out a second time | 0 | **delicate** |
| 4 | **Choice of a transition** | `jira_transitions` | `test_transitions.cpp`: two ways to Done give error 15 | 0 | **delicate** |
| 5 | Requests and small rules: new `SiteApi` methods, `BodyRemoves`, labels (P-12), pause per issue (L-1) | `jira_site_api`, `jira_request_rules`, `jira_error`, `jira_retry` | `test_retry.cpp`: a 429 for one issue does not pause the site | 0 | defined |
| 6 | Own writes seen at once | `jira_recent`, `jira_issue_scan`, `jira_query` | mock SQL with `index_lag`: an issue changed by `jira_mock` and remembered is found | 7 | defined |
| 7 | **`Site::Write`**, 180 s, login captured | `jira_site`, `test/duckdb/test_site.cpp` | a write during `CommitTransaction` on both lines, with the secret dropped after staging | 5 | **delicate** |
| 8 | Transaction manager, executor, settling, log; INSERT of issues as the first way through | `jira_commit`, `jira_last_commit`, `jira_write`, `jira_catalog` | `write_basic.test`: INSERT, COMMIT, `jira_last_commit()` | 1, 2, 3, 7 | **delicate** |
| 9 | UPDATE and DELETE; caps, guards, `RETURNING` (P-15), names of users, rich text guard | `jira_write`, `jira_optimizer`, `jira_names` | `write_guards.test`: `DELETE` without `WHERE`, also with `USING` | 8 | defined, but the spike |
| 10 | **Transitions** from staging to verification | `jira_write`, `jira_commit` | `write_transitions.test`: a bug that cannot jump (error 14). The story `workflow_rules` also needs 12 | 4, 9 | **delicate** |
| 11 | INSERT into `comments`, `worklogs` | `jira_child_write.cpp` (new), a hook in `jira_catalog` | `write_children.test` | 9 | defined |
| 12 | Writing `jira_request` | `jira_request`, `test/sql/pending` | the two pending tests, moved | 5, 6, 8 | defined |
| 13 | Faults, cancel, two transactions, external access; sanitizers; both lines | tests, fixes | `write_outcomes.test`: each row of P-8 | 10, 11, 12 | **delicate** |
| 14 | Live: contract tests, stories on the site, README; then a writable ATTACH for real sites | `mock/contract`, README, `attach.test` | `team_writes` on the site | 13, §6 | defined |

**At the same time:** 0 and 1; then 2, 3, 4, 5 (no file in common); then 7; then 6 and 8. 9, 10 share files and go one after the other; 11 and 12 can run beside 10.
Packages 0 to 7 change nothing a user can see, so they can be merged one by one.

**Shared with `jira_sync`** (designed separately, `docs/design/sync.md`):
- `test/sql/SLICE` holds one number (now 4) and means "all up to it". Sync is slice 7: 7 would switch on the unfinished parts of slice 6. `scripts/story_slice.py` should take a set (`4 7`); whoever comes first does it.
- `jira_site_api`, `jira_site` (`LoginState`), `jira_settings.cpp`, `jira_register.hpp`, `docs/decisions.md`, mock files. Package 5 should be merged before sync adds its own requests.
- The remembered ids: a sync of changed issues must see them too, or it relies on its overlap of one hour. Same for "gone only if the login is proven" (P-2): one function for both.
- `nightly_mirror` needs both.

## 6. Measurements before a package starts

On the test project through the proxy, on issues of the run. `$P` is the project, `<...>` an id of the run. "Before" names the package that must not *end* without the answer; the mock takes the assumption in brackets until then.

| # | Before | Requests | Question |
|---|---|---|---|
| M-W1 | 3 | `POST /rest/api/3/issue/bulk` with 3 issues, the second without a summary, each `"properties": [{"key": "duckdb-jira", "value": {"commit": "<uuid>", "row": n}}]`; then `POST /issue/bulkfetch` `{"issueIdsOrKeys": [...], "fields": ["summary"], "properties": ["duckdb-jira"]}`. Again with 50 good ones | Are properties taken in bulk? Are the created issues in order? (yes, yes) |
| M-W2 | 4 | `GET /issue/<id>/transitions?expand=transitions.fields`; `POST /issue/bulkfetch` `{"issueIdsOrKeys": [...], "fields": ["status"], "expand": ["transitions"]}`; `POST /issue/<id>/transitions` `{"transition": {"id": "<done>"}, "fields": {"resolution": {"name": "Won't Do"}}}`; the same transition again | Required fields and screens; can 100 issues be read at once (else one request per row while staging)? What if it is not open any more, or the resolution is not on the screen? |
| M-W3 | 3 | issue with a sub-task: `DELETE /issue/<parent>`; then with `?deleteSubtasks=true`; `DELETE` of an epic with a story, then `GET` the story; `DELETE /issue/<gone>` | Status and text (400); what becomes of the story (stays, no parent); 404 |
| M-W4 | 3 | with a wrong token: `PUT /issue/<id>?notifyUsers=false`, `POST /issue/<id>/comment`, `POST /issue/<id>/transitions`, `DELETE /issue/<id>`, `POST /issue/bulk`; the same with the right one | Status, body, `X-AACCOUNTID`, `X-Seraph-LoginReason` (401 or 404, no header; P-3) |
| M-W5 | 2 | `PUT /issue/<id>?notifyUsers=false&returnIssue=true` `{"fields": {"<sprint field>": null}}`, then `[<id>]`, then `<id>` | Do closed sprints stay? Is a list refused? |
| M-W6 | 8 | `GET /mypermissions?projectKey=$P&permissions=ADMINISTER_PROJECTS,ADMINISTER` | The shape; are both right for `notifyUsers`? |
| M-W7 | 13 | 20 times each, one after the other: `PUT` with `returnIssue`, `POST .../comment`, `POST .../transitions`, `DELETE` | Seconds per change: what 1,000 changes take, for the README |
| M-W8 (= M-6, M-15) | 14 | as a **second user** without administration: `PUT /issue/<id>?notifyUsers=false` and `POST .../worklog?notifyUsers=false`, then read; `DELETE /issue/<id>`; `bulkfetch` of an issue he may not see | Refused, ignored or not done? Texts of 403; hidden issues. Needs decision D-1 |

## 7. Decisions for the user

**D-1. A second Jira user with few rights.** What Jira does with a silent edit by a user who does not administer the project is known only from the documentation. The same goes for refused deletes and hidden issues. Most users of the extension will be such users.
1. *Set one up before the release (recommended).* One free account, invited to the test project without administration, with its own token in `.env`. It takes the user some minutes.
2. Release writes as "mock-verified, site open" for such users, and say so in the README. P-6 keeps it safe: they never depend on the unknown behaviour of an edit; a worklog follows the same rule.
3. Hold writes back until such a user exists.

**D-2. A create whose answer was lost and that is not found within 30 seconds.** It stays `unknown` in every case; the question is how the user finds out later.
1. *Text and log name the commit id, and the README shows the query that looks for it (recommended).* No new function.
2. A function `jira_find_commit('<commit id>')` that looks again. More comfortable, one more thing to learn and to test. It can come later without breaking anything.
3. COMMIT waits longer, up to 6 minutes. Fewer open cases, but a COMMIT that seems to hang, and still no proof.

**Settled by default** (say so if one is wrong):
- P-6 changes how the decision on mails is carried out, not the decision: no change is refused, and silence is asked for wherever Jira grants it.
- Most rows 1,000, most deletes 100, 256 MB; the caps count changes, and `jira_request` does not count.
- An issue with sub-tasks outside the statement is not deleted; `deleteSubtasks` is never sent.
- A delete of an issue that is already gone is `rejected` with Jira's words, not `applied`: somebody else did it.
- After an unclear answer the flush stops; after a clear refusal of one row it goes on.
- UPDATE and DELETE of comments and worklogs are not part of this slice; `jira_request` can do them.
- No conflict check between two transactions, except status and rich text.
- Changes are not sent in parallel.
