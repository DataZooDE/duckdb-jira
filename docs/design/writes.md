# Writes: review of the design, and the plan to build them (slice 6)

[duckdb-layer.md](duckdb-layer.md) §8 says what writing does. This document compares it with the ServiceNow extension, corrects it where
the code or [assumptions.md](../assumptions.md) say otherwise, and cuts the work into packages. Where the two differ, this one holds.
All packages are built; the text below is the plan as written before them. Line numbers are those of commit 4989080; `sn:` is the ServiceNow repository, `lib:` is `datazoo-http` at 95b07d9.

The rules that decide everything else: writes go one after the other in the order they were staged; a write whose answer was lost is never sent again;
what is not certain is `unknown`, not `applied`.

## 1. Parity with ServiceNow

| ServiceNow | Jira | |
|---|---|---|
| INSERT, UPDATE, DELETE staged per statement, sent at COMMIT; ROLLBACK sends nothing | same | |
| a transaction does not see its own changes | same | |
| only named columns are sent, NULL clears | same | |
| `servicenow_last_commit()` | same, `jira_last_commit()` | has `commit_id`, `key`, `summary`, `may_have_mailed`; no route, import or IRE columns |
| outcomes `applied`, `rejected`, `unknown`, `skipped`; one text for COMMIT | same | texts in §2, P-10 |
| verification `matched`, `different`, `unverifiable` | same | read with `returnIssue`, `bulkfetch` or the created row |
| strict writes | same, but **missing from the design**: only the setting exists (`jira_settings.cpp:93`), no text, no story | P-10 |
| most rows to write, most to delete, per transaction | same, 1,000 and 100 instead of 10,000 and 1,000; **texts missing** | P-10 |
| 256 MB of staged values at most | **missing from the design** | same limit, P-10 |
| the same record twice in one UPDATE is refused; in a DELETE it counts once | UPDATE is in the design, **the DELETE rule and the text are not** | P-10 |
| DELETE needs `ALLOW_DELETE` and a `WHERE`, also with `USING`, prepared, and without the optimizer | same; the design names only the simple case | check before the optimizer, `sn_write.cpp:880-1003` |
| `RETURNING`, `MERGE`, `ON CONFLICT`, `DEFAULT VALUES` refused | same; `DEFAULT VALUES` is **missing** | P-15 |
| bulk update from a local table (`UPDATE ... FROM`) | works, with **one PUT per row**: no bulk edit (§8). The join is not sent to Jira, so repeat the keys: `WHERE key IN (...)`. README, story `bulk_update` | not in the design |
| 50 changes in one Batch API call, order inside it free | different: 50 creates per request, everything else one request each | slower: about half a second per change (J-127) |
| two transactions at once | same: each sends its own changes, each connection has its own log, no conflict check. Different: status and rich text are compared before they are written | test **missing** |
| one writing database per transaction (DuckDB's rule) | same | |
| external access switched off before COMMIT | same: "nothing was sent", all `skipped`, the log is written | test **missing** |
| cancelled during COMMIT | better: the library waits for the answer of a write that is out (`lib:src/http/exchange.cpp:286-287`), so Ctrl-C takes effect between two requests and makes nothing `unknown`. It can take as long as the time-out | **missing from the design** |
| a new record and its child in one transaction (ids made by the client) | does not apply: Jira gives id and key at COMMIT | two transactions |
| display values resolved while staging | same for users and named values | |
| reference, choice and journal rules, currency, import sets, IRE, `WRITE_ROUTES`, `servicenow_batch_size` | does not apply | |
| – | only in Jira: `jira_transition`, transitions, comments and worklogs, mails, the marker, rich text guard, own writes seen at once | |

## 2. Problems in §8 and what to do

This section holds after two reviews (correctness, use) and the measurements of 2026-12-25 (J-120 to J-127).

### Lost, doubled or misjudged writes

**P-1. COMMIT cannot use `Site::Ask`.** It reads the secret again for each request (`jira_site.cpp:310`, `:272-277`). DuckDB takes the transaction away
before it commits (`duckdb/src/transaction/transaction_context.cpp:67-69`), and a secret is read through the active transaction (`jira_secret.cpp:92`), which then is an internal error
(`transaction_context.hpp:32-35`). It also turns every failure into an exception (`jira_site.cpp:338-343`), so whether the request was sent is lost.
*Fix:* `SiteWriter` (§3) uses the login of the staging and reads no secret. It is made once, before the first request: external access, limits, CA file. What throws there is "nothing was sent". Later, what fails before the request goes
out is `NOT_SENT`, all else `LOST`; nothing throws. The secret is compared once per statement while staging; two logins in one transaction are an error.
A COMMIT goes on after `DROP SECRET`: ROLLBACK is the way to stop. Tested on 2.0.1 inside `CommitTransaction` (`test_site_write.cpp`); 1.5.6 follows with all packages.
Bodies are repaired (half surrogates) before anybody reads them, as `Site::CheckAnswer` does, and every text of the site is redacted after its JSON was decoded.

**P-2. A revoked token can look like a successful delete.** §8 settles a lost delete by "gone is `applied`" (line 403). A wrong token sees nothing (J-13).
*Fix:* "gone" counts only in an answer that names our account, and if the issue's project is still visible (`GET /project/<id>`). Otherwise `unknown`. An issue that is
still there stays `unknown` too: the request may still be running.

**P-3. Who was asked.** Every answer to our login names it in `X-AACCOUNTID`, also to a write; with a wrong token it never does, and a 404 has the same words as for a deleted issue (J-124). *Fix:*

| The answer | Login | What follows |
|---|---|---|
| names our account | proven | it is about this row: 404 is `rejected`, the flush goes on. No question to `/myself` |
| `X-Seraph-LoginReason` other than `OK`, or a 401 | dead | 2xx: `applied`, and the row says that Jira took it from nobody (a project can be open to anonymous users). Any other status: `skipped`, as Jira refused the login and not the row. The flush stops |
| neither, or another account | not known | `/myself` once. It answers with our account: a proxy cuts headers, so as proven. It says 401: dead. No answer: `unknown`, stop. Another account: `unknown`, stop |

COMMIT starts with `/myself`, so a dead login is normally found before anything is sent.

**P-4. Which key belongs to which row rests on their order.** `ParseBulkCreate` gives the created issues to the rows without an error, in order (`jira_bulk_create.cpp:43-61`).
Measured: they came in that order (J-120). It is still not promised, and a wrong key in `jira_last_commit()` would be silent.
*Fix:* the `bulkfetch` that verifies asks for the marker too, at no extra cost, and its `row` decides. Without a marker: order plus an equal summary; else `applied`, `unverifiable`, and the row says so.

**P-5. 30 seconds do not settle a lost create.** The search was once 2 to 6 minutes behind (J-34), and 50 creates take about 20 s.
*Fix:* not found stays `unknown`, never `rejected`. The marker's `row` is `seq`, which is unique in the COMMIT (two INSERTs would both have a row 1). Only issues that this login created since the COMMIT began count; two with the same
marker stay `unknown` (whether a clone copies properties is not measured, M-W9).
The text and the log name the commit id. JQL cannot search for the marker: a property is searchable only if an app has declared it, and an unresolved condition finds nothing without an error (J-6). So the README has this query, tested with a dropped answer (`test/sql/pending/write_lost_create.test`):

```sql
SELECT i->>'$.key' AS key, i->>'$.fields.summary' AS summary, i->>'$.properties."duckdb-jira".row' AS seq
FROM (SELECT unnest(from_json(body->'$.issues', '["json"]')) AS i
      FROM jira_request('j', 'POST', '/rest/api/3/search/jql', body := '{"jql": "creator = currentUser() AND created >= \"-60m\" ORDER BY created DESC",
        "fields": ["summary"], "properties": ["duckdb-jira"], "maxResults": 100}'))
WHERE i->>'$.properties."duckdb-jira".commit' = '<commit_id of jira_last_commit()>';
```

**P-6. No second send for silent edits.** §8 (lines 384-386) compares `updated` and sends again if nothing moved. A colleague's edit can mislead that, and a passing 409 repeated without the parameter would mail everybody.
*Fix:* `/mypermissions` once per project and COMMIT (J-126). With the right to administer: `notifyUsers=false`. Without it, or if the question fails: without the parameter from the start, `may_have_mailed` true. There is no resend at all.
This is how the user's decision is carried out: silence where Jira grants it, and no change refused for its sake.
An accepted edit after which **no** sent field has its value and `updated` did not move is `rejected`: `Jira accepted the edit but changed nothing`. `updated` is not in the answer of `returnIssue` (J-48), so only in this case the issue is read once more;
the value from before is that of the READ, read again if this COMMIT has changed the issue since. If it cannot be compared: `applied`, `different`.

**P-7. A change after a failed one.** Once a change of an issue did not end `applied`, later ones of that issue are `skipped`; other issues go on (as `sn_flush.cpp:267-294`). New issues have no id and are never
found by it: one failed create must not skip the others.

**P-8. Answers that §8 does not define.** *Fix,* read from the top, the first row that fits:

| Answer to a change | Row | Flush |
|---|---|---|
| surely not sent, also after the retries, or stopped by the user in a pause | `skipped` | stops |
| 5xx, or no answer | `unknown`, then settled | stops |
| 3xx; HTML or another type than JSON with any status but 204 | `unknown`, then settled: a proxy spoke, and it is not known what Jira saw | stops |
| 429, retries used up or a pause longer than `jira_max_retry_wait` | `skipped` | stops |
| does not name our account | P-3 | P-3 |
| 204 for a DELETE or transition; 201 or 200 that can be read for the others | `applied`, verified | goes on |
| any other 2xx, or a body that cannot be read | `unknown`, then settled | stops |
| 400, 403, 404, 409, 413, 422 with a body in Jira's error form | `rejected` with Jira's words | goes on |
| any other 4xx, such as a gateway's 408 or 499 | `unknown`, then settled: Jira may still be creating | stops |
| 5xx for one element of a bulk create | `unknown` for that row, then settled | stops after this answer |

`ParseBulkCreate` calls every 4xx without a list of errors `REJECTED` (`jira_bulk_create.cpp:86`): it gets the same rule, in package 3.
Settling has its own deadline of 30 s, as with the query's canceller it would end at once after Ctrl-C. A second Ctrl-C ends it.

**P-9. Reads get old.** `PROJECTS` is checked while staging; an issue can move before COMMIT, and a pause of the site can last minutes. *Fix:* before the first change of an issue, READ asks for `project` and `updated`, 100 issues at a time. Right before each
DELETE `project` is read again, and right before a transition or an edit of rich text also status and text. For these three a 429 is not repeated by the library: it comes back, everything is read again, then the change is sent
(`Step::look_again`). Nor does such a change wait for more than a second for a pause that another request caused: it is `NOT_SENT` with the time that is left. Outside `PROJECTS`: `rejected`, `not sent: SUP-7 is now in project HR`. A deleted issue cannot be brought back, so 100 deletes cost 100 reads more.
*Added in package 9:* a delete also compares `updated`, once at the start of the COMMIT, before the first change of any issue: later our own changes would have moved it. Changed since: `rejected`, `not sent: since this statement read SUP-7, it was changed`.

**P-19. The second change of an issue is not a colleague's.** Both statements saw the issue as it was before the transaction. Comparing with that would reject `description = 'a'` then `'b'`, and To Do → In Progress → Done.
*Fix:* the flush keeps what it expects of each issue: for a field that an earlier change of this COMMIT touched, the stored value after it; for every other, what this change's statement saw. The first red tests are
these two, and Done then back to To Do.
While staging, the status that an earlier statement staged counts as the present one. The ways from there cannot be known yet, so the transition is chosen at COMMIT; errors 14 and 15 are then the row's message.

**P-20. A READ that fails** was not defined. Nothing is sent without one. *Fix:* the issue is left out and the login proven: `rejected`, `not sent: SUP-7 is gone, or this login may no longer see it`. In `issueErrors`, or no
usable answer after the retries: `skipped`, stop.

### Contradictions and gaps

**P-10. Texts that §12 lacks.** *Fix:*

| Case | Text |
|---|---|
| too many changes | `This transaction would send 1600 changes to Jira (800 rows; a new status is a change of its own); jira_max_write_rows allows 1000. Narrow the statement, or SET jira_max_write_rows = 1600`. The bracket only if the numbers differ |
| too many deletes | `This transaction would delete 140 issues in Jira; jira_max_delete_rows allows 100. Narrow the WHERE clause, or SET jira_max_delete_rows = 140` |
| too much text | `This transaction would send more than 256 MB of values to Jira: COMMIT it in parts` |
| a row twice | `UPDATE would change DEV-7 twice: make the join match one row per issue` |
| strict | `Jira stored 3 of 50 changes differently than sent; all 50 stay applied, do not run them again. See jira_last_commit()` |
| unknown | `The outcome of 1 change is unknown (<cause>): check the issue before you run it again. Of the others, 2 were applied and stay applied and 5 were skipped (not sent). See jira_last_commit()` |
| unknown, creates among them | `The outcome of 50 changes is unknown (<cause>). They may exist in Jira: do not run them again before you have looked for commit <commit id>. Of the others, ... See jira_last_commit()` |
| only skipped | `2 of 5 changes were skipped (not sent); 3 were applied and stay applied (Jira has no rollback). First skipped: <change>: <why>. See jira_last_commit()` |
| only held back | `1 of 1 changes was not sent; none was applied. First: transition of SUP-7: since this statement read SUP-7, its status changed from 'In Progress' to 'Done'. See jira_last_commit()` |
| rejected and held back | `Jira rejected 1 of 5 changes; 3 were applied and stay applied (Jira has no rollback) and 1 was not sent. First rejected: ...` |
| login dead on the way | `Jira no longer accepts the login of secret 'j'. Check its EMAIL and API_TOKEN, then send only the skipped changes again. Of 50 changes, 20 were applied and stay applied (Jira has no rollback) and 30 were skipped (not sent). See jira_last_commit()` |
| login dead at the start | `Jira did not accept the login of secret 'j', so nothing was sent. Check its EMAIL and API_TOKEN, then run the transaction again. Of 2 changes, 2 were skipped (not sent). See jira_last_commit()` |
| nothing could be sent | `COMMIT could not reach Jira, so nothing was sent: <why>. Of 2 changes, 2 were skipped (not sent). See jira_last_commit()` |
| cancelled | `COMMIT was cancelled. Of 3 changes, 1 was applied and stays applied (Jira has no rollback) and 2 were skipped (not sent). See jira_last_commit()` |
| `RETURNING` | INSERT: as `team_writes` has it. UPDATE, DELETE: `RETURNING is not supported on Jira. After COMMIT see jira_last_commit()` |
| `MERGE`, `ON CONFLICT` | `MERGE and ON CONFLICT are not supported on Jira. UPDATE the issues that exist (UPDATE ... FROM), then INSERT the others (WHERE NOT EXISTS ...)` |
| `DEFAULT VALUES`, or a column missing | `INSERT INTO issues needs project, issue_type and summary; summary is missing`, or a NULL in one of them in row 3: `... summary is NULL in row 3` |

The worst outcome comes first: unknown, login, not started, cancelled, rejected, held back, skipped, strict. The stories' `1 of 1 changes` stays; elsewhere singular.
Our texts end without a full stop; between Jira's message and `See` stands exactly one.
Changes are named `insert of row 3 ('<summary>')`, where 3 is `seq`, `update of SUP-2`, `transition of SUP-7`, `delete of SUP-2`, `comment on DEV-7`, `worklog on DEV-7`.
`held back` is `rejected` in the log, with `http_status` NULL and a message that begins with `not sent: `; COMMIT must not say that Jira rejected what Jira never saw.

**P-11. "Already in that status"** is decided at COMMIT (line 368), but staging looks for a transition (line 361), and a workflow need not have one to the present status.
*Fix:* staging accepts it without looking for a way. At COMMIT: still there is `applied`, nothing sent for the status, `may_have_mailed` false. Other fields of the same row are sent (P-13).
Jira would take the same transition a second time (J-122); it is not sent, as it would mail for nothing.

**P-12. Labels in Jira's messages.** `DescribeError` writes `Issue Type (issuetype): ...` (`jira_error.cpp:125`); story and error 16 want `Issue Type: ...`. *Fix:* the id in brackets for custom fields only.
This words the errors of today's version too, so package 5 is not invisible to users.

**P-13. One row, up to three changes.** An UPDATE that names a status and other columns becomes, in this order:
1. an edit of the other columns, which is silent and answers with the stored values;
2. the transition, with `resolution` if it is on that transition's screen, and with columns of this UPDATE that the screen requires;
3. an edit of `resolution`, if it is not on the screen or no transition is needed. Measured: with a transition without a screen Jira refuses it with 400 and the status stays; as an edit after it, it is stored (J-121, J-122).

Two rules from package 4 for whoever stages (packages 9 and 10):
statuses of team-managed projects are their own, so two projects can each have a "Done". If only a name was written, it is matched among the issue's own transitions and its present status
(`Wish::to_id` stays empty), never through the site-wide list. And a field set to NULL counts as having no value, or clearing a required field would pass staging.
A field that is only on the transition's screen and not editable otherwise is refused by Jira as an edit; whether such fields exist here is part of M-W9.
So nothing is dropped. *Known limit:* this was measured in a team-managed project. Where a site does not allow `resolution` in edits, step 3 is `rejected` with Jira's words after the status has changed; COMMIT fails and says so (M-W9).
`resolution` without `status` is a plain edit. `seq` counts changes, unique in the COMMIT, and the caps count changes. README: join on `seq` only after a single INSERT with ORDER BY.

**Where the ways are read.** `bulkfetch` with `expand=transitions` gives those of 100 issues in one request, but without their fields (J-121). The fields belong to the transition of a workflow, so they are the same for all issues of one project, type and
transition id. While staging: one `bulkfetch` per 100 issues; then, only for a chosen way that may have a screen, `GET /issue/<id>/transitions?expand=transitions.fields` of **one** issue per (project, type, transition), kept for the statement. 100 bugs of one project cost
2 requests, 1 where the transitions have no screen, instead of 100. That the fields do not differ within such a group is assumed; if they do, Jira refuses the transition and nothing is lost.
A required field without a default is an error while staging only if the UPDATE does not set it **and** the issue has no value for it (else every screen that shows the summary would refuse). That costs one more `bulkfetch`, only where such a field exists:
`SUP-7 cannot go to 'Done': 'Close' (31) needs Root cause, which this UPDATE does not set. Nothing was sent`.

**Several ways.** Error 15 offered one `jira_request` for one issue, sent at once and without the resolution; 300 bugs would be 300 statements. *Fix:* a setting `jira_transition` (name or id), read by the statement and used only where several ways exist:
`2 transitions lead SUP-7 to 'Done': 'Close' (31), 'Reject' (41). Nothing was sent. Choose one: SET jira_transition = 'Close', then run the UPDATE again`. If it names none of them, `; jira_transition is 'Foo'` follows the list.

**P-14. Own writes in other tables.** `comments`, `worklogs`, `changelog` and `links` list their issues through the same `ReadBlocks` (`jira_issue_scan.cpp:655`) as `issues`. *Fix:* the remembered ids are added there, once for all; DuckDB checks all filters again.
Ways `SEARCH` and `COUNT` ask first whether ids are remembered; they keep their search, leave these ids out of it and read them beside it. The stories pass without all this, as the mock's search does not lag by default: the write stories run a second time with `index_lag` 60.

**P-15. Statements that die inside DuckDB.** `DELETE ... RETURNING customfield_x` (2.0.1) and `RETURNING rowid` (both lines) are internal errors before `PlanDelete` runs (decisions.md, "Virtual columns").
*Fix:* a spike in package 9: does `pre_optimize_function` run early enough to see `return_chunk`? *Result:* it does, but not with `PRAGMA disable_optimizer`. `post_bind_function` of the same `PlannerExtension` runs right after a statement is bound,
on both lines, also for PREPARE and EXPLAIN and without the optimizer: there all refusals that need no data are made (decisions.md). UPDATE and DELETE of `comments` and `worklogs`: `Jira comments can only be inserted here. Change one with jira_request: PUT /rest/api/3/issue/<key>/comment/<id>, or DELETE it there in a catalog with ALLOW_DELETE` (links have a text of their own).

**P-16. When is a transition verified?** The answer is 204 without a body (J-23). *Fix:* read in blocks after the last change, and before the next change of the same issue. If only that read fails: `applied`, `unverifiable`.

**P-17. `jira_request`** sends at once, outside the transaction; ROLLBACK does not take it back and the caps do not count it (README). After a write without an answer it says: `... The change may have been made: look before you run it again`. It remembers the issue in its path.
Its body can delete: `BodyMistake` refuses, without `ALLOW_DELETE`, an `update` that does anything but `add` to `comment`, `worklog`, `issuelinks` or `attachment`, these four in `fields`, and a body that names a key twice at any level, as Jira may read the other one than we do.
`remove` for other fields, such as a label, is a normal edit and stays allowed.

As built (package 13):
- A change is every call that a read-only catalog does not send. It goes through `SiteWriter`; a read goes as before. `ALLOW_DELETE` catalogs send every body as it is.
- **One call written is one request per execution.** `EXPLAIN` and `PREPARE` send nothing, every `EXECUTE` sends once. A scan that DuckDB starts again, as in a recursive CTE, gets the answer of the first. The function cannot be serialized, so DuckDB
  neither copies it into the places of a CTE (which stays materialized) nor merges two calls that say the same. Without these, both were seen to send twice or four times.
- **The reverse holds too:** what DuckDB never runs, such as under `LIMIT 0` or `WHERE false`, is not sent; and a statement that fails after the call has started has still sent it.
- The answer is returned as `http_status, headers, body`. An error says `The change may have been made: look before you run it again` unless Jira surely refused it: 400, 403, 404, 409, 413 or 422 in JSON, 401, 429, or a refused login, none of these as a page of a proxy (P-8).
  Then there is no advice to try again. Without an answer: `Jira did not answer <method> <path>: <cause>. ...`; surely not sent: `jira_request: <method> <path> was not sent, so nothing changed: <cause>`.
- A body that would delete: `jira_request: PUT <path>: <what>. It needs a catalog with ALLOW_DELETE: ATTACH ...`, also for a read-only catalog, so that the copied line works.
- Remembered is the issue in `/rest/api/<2, 3, latest>/issue/<id or key>...` and `/rest/agile/1.0/issue/...`, after a success or an open outcome; the id if an edit answers with the issue. An issue made by `POST /issue` is in no path and is not remembered.
- *Still to do with package 15:* README and reference.md say what a writable catalog sends, that `ROLLBACK` does not take it back and that the caps do not count it.

**P-18. Names of users.** `/users/search` lists everybody and is 403 without the right to browse users (J-42; the 403 is not checked). *Fix:* read once per statement and only if a name was written; a 403 advises `{'id': '<account id>'}`: `UPDATE issues.assignee: secret 'j' may not list the users, so 'X' cannot be looked up. Write {'id': '<account id>'}; it is in assignee.id and reporter.id of the issues of that user`.
Only active users count: `no active user is named 'X'. Write ...`, `2 active users are named 'X'. Write ...`.

**P-21. Values.** `SET assignee = {'id': (SELECT ...)}` gives `{'id': NULL}` if the subquery finds nothing, and would clear the field. All of this is refused while staging, by `EncodeField` and `ColumnMistake`:

| Written | Text after `UPDATE issues.` |
|---|---|
| a struct with neither id nor name, or an empty text in it | `assignee: the struct has neither id nor name (a subquery that finds nothing gives NULL). Check the lookup, or set assignee = NULL to clear the field` |
| a NULL inside a list | `labels: the list holds a NULL. Take it out: list_filter(<list>, x -> x IS NOT NULL)` |
| lists of different length after `list_append(components.name, 'API')` | `components: id has 1 value and name has 2. Write one of them: {'name': ['Pump', 'API']}` |
| `sprint = {'name': ['Sprint 12']}`, or two ids | `sprint: write the id of one sprint, {'id': ['12']}; the ids are in the table sprints` |
| `created`, `resolved`, `key` and what else Jira sets | `created: Jira sets this column itself` |
| `project` of an issue | `project: moving an issue is not supported; move it in Jira` |

NULL clears; for a list column it sends an empty list. Refusing read-only columns matters twice: one of them would hide all other errors of the request (J-25).

**P-22. A comment can reach a customer.** In a service desk project (`projects.type` is `service_desk`) Jira shows a new comment to the customer and mails it, unless it has the property `sd.public.comment` (J-129, from documentation, **not checked**).
*Fix:* `INSERT INTO comments` for such a project is refused while staging, also if the project's type cannot be found:
`INSERT comments: SUP-2 is in a service desk, where a new comment is shown to the customer. Nothing was staged. To write an internal one: SELECT * FROM jira_request('jw', 'POST', '/rest/api/3/issue/SUP-2/comment', body := '{"body": {"type": "doc", "version": 1, "content": [{"type": "paragraph", "content": [{"type": "text", "text": "..."}]}]}, "properties": [{"key": "sd.public.comment", "value": {"internal": true}}]}')`.

**`jira_last_commit()`** is `commit_id, seq, site, table_name, op, id, key, summary, status, verification, may_have_mailed, http_status, error_message, error_detail`. `op` is `insert`, `update`, `transition` or `delete`. For comments and worklogs `op` is `insert`, `table_name`
tells them apart, `id` is that of the new comment or worklog, and `key` that of its issue. The README says what to do:

| status | what to do |
|---|---|
| `applied`, `matched` | nothing |
| `applied`, `different` or `unverifiable` | look at the issue; do not run it again |
| `rejected` | correct it, and send that row again |
| `skipped` | send it again unchanged |
| `unknown` | look first (P-5) |

A row to send again is one `WHERE status IN ('rejected', 'skipped')`. `may_have_mailed` is NULL where nobody can know: the outcome is unknown.

### What package 3 added to these rules

- **Whoever stages** gives a new issue the id of its project in `seen.project_id`: without it a lost create is not looked for, and stays `unknown`. Its `transition_id` stays empty where the ways could not be known; the flush
  then takes along what the screen requires from the other fields of the same UPDATE.
- **The status after our own transition is the one it leads to** (P-19 says "the stored value"). If the issue is somewhere else afterwards, the transition is `different` and a later one of that issue is held back: a rule of the
  workflow and a colleague look the same, and a colleague is not overwritten.
- **An answer that is not clear is `unknown` before the login is looked at**: a 408 that names nobody can have come after the change, also if the token is dead a second later. HTML with a 429 or 401 is not clear either (P-8, from the top).
- **Every lost change is looked for until the 30 s are over**, not only creates: an edit that is not to be seen yet may still be running.
- **Order at the end:** first what was lost is settled, then transitions and new issues are read back. After a cancel or with a dead login nothing is read back: `applied`, `unverifiable`.
- COMMIT succeeds if everything was `applied`, also if it was cancelled or the login died after the last change.
- *Known limits:* an edit that Jira accepted and ignored is `applied`, `different` if somebody else changed the issue in the same second, as `updated` moved. A lost delete is `applied` if somebody moved the issue at
  that moment to where this login cannot see it.

## 3. Modules

The headers are there, with stubs that throw (package 0); **they are the interface, and this section does not repeat them**. Pure code is tested with Catch2 and has no DuckDB header. `CMakeLists.txt` collects files by pattern.

| Header | Holds |
|---|---|
| `jira_change.hpp` | `StagedChange` and the types that all others share |
| `jira_flush.hpp` | the state machine: `Next` gives a `Step`, `Done` takes the `Reply`; what COMMIT says |
| `jira_encode.hpp` | a value and its `FieldKind` to Jira's JSON; the bodies; the marker |
| `jira_verify.hpp` | sent against stored |
| `jira_transitions.hpp` | the ways, which one, and which field goes with what |
| `jira_write_api.hpp` | the requests. Apart from `SiteApi`, so that the sync can add its own there |
| `jira_recent.hpp` | ids changed in the last 10 minutes, per login (`LoginState`, `jira_site.cpp:208`) |
| `jira_site_write.hpp` | `SiteWriter`: requests during a COMMIT |
| `jira_write.hpp` | the transaction with what is staged, the log, `FlushStaged` |
| `jira_adf.hpp`, `jira_request_rules.hpp` | new: `IsPlainText`, `BodyMistake` |

The executor (`src/ext/jira_commit.cpp`) is a loop without decisions: ask `Next`, wait, build the request, send it with `SiteWriter`, report `Done`. An exception on the way calls `GiveUp`, and the log is still written.
The flush has no clock: it is told the time, so that the 30 s of settling are tested without waiting.

**Reused:** `ParseError`, `TextToAdf`, `ReadFetchedPage`, `MaySend`, `SuggestAttach`, the settings, `SiteNames`, `issues`' row id, which is the issue id. `BindUpdateConstraints` is already empty (`jira_catalog.cpp:101`), without which a list column
would turn an UPDATE into delete and insert. `ParseBulkCreate` changes (P-8).
**Copied from ServiceNow and adapted:** sinks that buffer per statement and append in `Finalize`, the transaction manager that lets no exception out, the log per connection, the DELETE check (`sn_write.cpp:720-840`, `:880-1003`).
Rich text is compared as text: `AdfToText(stored)` with `AdfToText(TextToAdf(sent))`, as `TextToAdf` drops control characters.

**`datazoo-http`: no change needed.**
- *L-1 is covered.* `Policy::judge` can answer `throttled = false`. On our side, `RetryPolicy` still remembers every pause for the whole site (`jira_retry.cpp:39-45`): it must leave out `RateLimit-Reason: jira-per-issue-on-write`.
- *L-2 does not exist and is not needed.* There is only `TransportConfig::read_timeout` (`lib:httplib_transport.hpp:29`). §10 rejects a second transport because it "splits the pool", but a write never uses the pool: it gets a connection of its own (`lib:src/http/exchange.cpp:279-283`).
  So `Wire::TransportOf` (`jira_site.cpp:85`) takes the time-out into its key, and writes use one of 180 s.
- The library repeats a write only after a 429 or if it surely was not sent; never after 502 to 504 or a lost answer (`exchange.cpp:179-197`).

**DuckDB 1.5.6 and 2.0.1** (from `sn_write.cpp`; hidden in `duckdb_compat` where it has a helper):

| | 1.5.6 | 2.0.1 |
|---|---|---|
| `ON CONFLICT` | arrives in `PlanInsert` as `action_type` | arrives as `MERGE` |
| which columns an INSERT names | `column_index_map` | empty entries in `bound_defaults` |
| a cast in a `WHERE` | an expression class | a function |
| `enable_optimizer` | field of the configuration | a setting |
| `max_execution_time` during COMMIT | does not exist | interrupts between two requests |

**A writable ATTACH while this is being built.** `main` publishes binaries. So until the last package a writable ATTACH works only for a loopback address with `jira_allow_insecure_loopback`; for a real site it stays refused. (Over since commit a46acae.) The check is in ATTACH and is the
first commit of package 8. The mock and the contract proxy are on loopback, so every test can run. A user's own tunnel from loopback to a real site would pass; that takes intent and is accepted.

## 4. What the mock still lacks

An agent builds this now in a checkout of its own (`workflow.py`, `payload.py`); the list is what the packages rely on.

1. **Workflows per issue type.** In SUP: Bug To Do → In Progress → Done by Close (31) or Reject (41), and back to To Do; all other types anywhere. A transition that is not open now: 400.
2. **`fields` in a transition**: refused with J-121's text if there is no screen; one way with a screen that has `resolution` and a required field. `expand=transitions.fields`; `expand=transitions` in `bulkfetch`, without fields.
3. **`resolution` in an edit** is stored (J-122). Today `fields.py:63` refuses it, and `workflow_rules` needs it.
4. **`/mypermissions`**, with `projectKey` or `projectId` and `permissions`. The admin administers, the agent does not. A way to make it fail.
5. **`notifyUsers=false` without the right**: three answers by a control (refused, parameter ignored, edit ignored), and a record of the mails (`GET /__mock/mails`), so that `may_have_mailed` can be compared with the truth.
6. **Faults:** a 5xx, a 408, a 429 with `jira-per-issue-on-write`, and HTML with 200, each *after* the change was made (today a fault replaces the request); a 5xx for one element of `issue/bulk`; created issues in another order; an edit that is accepted and changes nothing.
7. **A wrong token** as measured (J-124): 404 for writes, 400 with a list for `issue/bulk`, no `X-AACCOUNTID`. And a project open to nobody in particular, where a write without a login works.
8. **`update` in an edit**, **a project of type `service_desk`** (all are `software`, `render.py:84`), and an error for a link's end.
9. **The guard** must let M-W9 pass. Assigning a user is refused there (`guard.py:238-243`), so that stays "mock-verified".

## 5. Packages

One implementer each. "Delicate": reviewed by a second person, table-driven tests.

| # | Package | Files it owns | First red test | After | |
|---|---|---|---|---|---|
| 0 | Types, headers, stubs; corrections of `duckdb-layer.md`, stories, assumptions | – | – | – | **done** |
| 1 | Mock: §4 | `mock/` | `test_workflow.py` | – | done |
| 2 | Values, marker, comparison | `jira_encode`, `jira_verify`, `jira_adf` | `test_encode.cpp`: a struct without id and name is a mistake, not `null` | 0 | done |
| 3 | **Flush**, and `ParseBulkCreate` (P-4, P-8) | `jira_flush`, `jira_bulk_create` | `test_flush.cpp`: a create whose answer is lost is never given out again; then the three of P-19 | 2, 4 | done |
| 4 | **Ways** and which field goes where | `jira_transitions` | `test_transitions.cpp`: two ways are error 15, with `jira_transition` one is taken | 0 | done |
| 5 | Requests and small rules: `BodyMistake`, labels (P-12), pause for one issue (L-1) | `jira_write_api`, `jira_request_rules`, `jira_error`, `jira_retry` | `test_retry.cpp`: a 429 for one issue does not pause the site | 0 | done |
| 6 | Own writes seen at once. **Done** on 2.0.1, mock-verified (decisions.md) | `jira_issue_scan`, `jira_query`, `jira_listing` | `test/duckdb/test_recent_scan.cpp`: a remembered issue is found although the search lags | 7 | done |
| 7 | **`SiteWriter`**, 180 s, login of the staging; `RecentIssues` in `LoginState`. **Done** on 2.0.1 | `jira_site`, `jira_site_write`, `jira_recent`, `test_site.cpp`, `test_site_write.cpp` | a request during `CommitTransaction` on both lines, with the secret dropped after staging | 5 | **delicate** |
| 8 | First the ATTACH gate; then transaction manager, executor, settling, log, INSERT of issues. **Done** on 2.0.1 | `jira_commit`, `jira_last_commit`, `jira_write`, `jira_catalog`, `test_commit.cpp` | `write_basic.test`: ROLLBACK sends nothing; COMMIT sends exactly one request | 1, 3, 7 | **delicate** |
| 9 | UPDATE and DELETE; caps, guards, `RETURNING` spike, names of users, rich text guard. **Done** on 2.0.1, mock-verified; 1.5.6 follows with all packages | `jira_issue_change`, `jira_write`, `jira_catalog`, `jira_names`, `jira_flush` | `write_basic.test`: an UPDATE sends only the column it names | 8 | done |
| 10 | **Transitions** from staging to verification, `jira_transition`. **Done** on 2.0.1, mock-verified; 1.5.6 follows with all packages | `jira_issue_change`, `jira_write`, `jira_issue_fetch`, `jira_settings` | `write_transitions.test`: a bug that cannot jump (error 14) | 9 | done |
| 11 | INSERT into `comments` and `worklogs`, service desk (P-22) | `jira_child_write.cpp` (new), `jira_commit`, `jira_catalog` | `write_children.test`: a lost comment is found by its marker | 10 | done |
| 12 | INSERT into `links` | `jira_link_write.cpp` (new), `jira_flush`, `jira_write_api`, `jira_commit`, `jira_catalog` | `write_links.test`: `DEV-4 blocks DEV-6` reads back from both ends | 11 | done |
| 13 | Writing `jira_request`. **Done** on 2.0.1, mock-verified | `jira_request`, `jira_request_rules`, `request_write.test` | the pending tests, moved | 5, 8 | done |
| 14 | Faults, cancel, two transactions, own writes with a slow search, writes with `jira_sync`, documentation. **Done** on 2.0.1, mock-verified; sanitizers, mutants and 1.5.6 follow with all packages | `jira_flush`, `jira_write_children`, `test_commit_faults.cpp` (new) | `test_commit_faults`: each fault at each request of a COMMIT | 6, 12, 13 | done |
| 15 | Live: contract tests, stories on the site, README; then a writable ATTACH for real sites | `mock/contract`, README, `attach.test` | `team_writes` on the site | 14, §6 | done but for the release |

**At the same time:** 2, 4, 5 (and 1). Then 3 and 7. Then 6 and 8. Then 9 → 10 → 11 → 12 one after the other, as they share `jira_commit`; 13 beside any of them. Then 14, then 15.
Nothing a user can see changes with 0 to 7, except the wording of P-12.

**Links (12).** `INSERT INTO jw.links (issue_key, relation, linked_issue_key) VALUES ('DEV-4', 'blocks', 'DEV-6')`, as the table reads. `relation` is looked up in `/issueLinkType`, outward or inward phrase; if it is both or in no type: an error that lists them. One
`POST /issueLink` each; no silent way; no marker, as a link has no properties. A lost answer is settled by the links of the issue: there now is `applied`, else `unknown`. The same link again makes no second one (J-160).
*DELETE of links, not planned:* it would need a row id for the table (one link is two rows, so each must count once), a second table in `PlanDelete` with all guards of `issues`, `DELETE /issueLink/<id>` in API, mock and guard, and settling by `GET /issueLink/<id>`. About as much as package 11.

**Shared with `jira_sync`** (`docs/design/sync.md` on its branch):
- `test/sql/SLICE` becomes a list; the sync's package S0 does that. Until then stories of slice 6 must not be switched on together with slice 7.
- `jira_site` (`LoginState`), `jira_settings.cpp`, `jira_register.hpp`, `docs/decisions.md`, mock files. `SiteApi` is left to the sync.
- `RecentIssues`: a sync must ask for these ids too. "Gone only if the login is proven" (P-2) is one rule for both.
- `nightly_mirror` needs both.

## 6. Measurements

Done on 2026-12-25, in [assumptions.md](../assumptions.md): M-W1 (J-120), M-W2 (J-121, J-122), M-W3 (J-123), M-W4 (J-124), M-W5 (J-125), M-W6 (J-126), M-W7 (J-127). What 1,000 changes take, from the medians: edits 9 minutes, transitions 8, comments 6, creates 6; 100 deletes 1 to 2.

Open:

| # | Before the end of | Requests | Question |
|---|---|---|---|
| M-W8 (= M-6, M-15) | 15 | as a **second user** without administration: `PUT /issue/<id>?notifyUsers=false` and `POST .../worklog?notifyUsers=false`, then read; `DELETE /issue/<id>`; `bulkfetch` of an issue he may not see | Refused, ignored or not done? Texts of 403. Decision D-1 |
| M-W9 | 10, 12, 15 | in a **company-managed** project, if there is one: `GET /issue/<id>/transitions?expand=transitions.fields`; `PUT /issue/<id>` `{"fields": {"resolution": {"name": "Won't Do"}}}` after a transition to Done. Anywhere: `bulkfetch` with `"expand": ["transitions"]`: is `hasScreen` there? The same `POST /issueLink` twice, then `GET /issue/<id>?fields=issuelinks`. Clone an issue by hand, then `GET .../properties/duckdb-jira` | P-13's known limit; doubled links; does a clone carry the marker? |
| M-W10 | – | in a service desk: `POST .../comment` without and with `sd.public.comment` | P-22; needs such a project |

## 7. Behaviour and its test

Everything whose failure would lose, double or misreport data, or write where it must not. `unit` is `test/cpp`, `mock` is `test/sql/mock`.

| Behaviour | Test | Package |
|---|---|---|
| a lost create is never sent again | unit `test_flush`; `test_commit_faults.cpp`, by what arrived at the mock | 3, 14 |
| each of 13 faults at each request of a COMMIT with every kind of change: nothing twice, and `jira_last_commit()` agrees with Jira | `test_commit_faults.cpp`; without DuckDB, at random: `test_flush_random` | 14 |
| not found after a lost create stays `unknown`; the README query finds it later | unit `test_flush`; `write_lost_create` | 3, 8 |
| two INSERTs in one COMMIT, the second lost: settled with its own rows | unit `test_flush` | 3 |
| two issues with one marker: `unknown` | unit `test_flush` | 3 |
| keys belong to their rows if Jira answers in another order | unit `test_flush`, `test_flush_random` | 3 |
| 408 or HTML with 200 after 50 creates: `unknown`, not `rejected` or `applied` | unit `test_bulk_create`, `test_flush` | 3 |
| each row of P-8 and P-3 | unit `test_flush`, one table | 3 |
| a lost delete with a revoked token, or a project that vanished: `unknown` | unit `test_flush` | 3 |
| a write accepted from nobody stops the flush | unit `test_flush` | 3 |
| two changes of one issue in one COMMIT (P-19, three cases) | unit `test_flush`; story `workflow_rules` | 3, 10 |
| a colleague's change of status or rich text is not overwritten | unit `test_flush`; mock `write_concurrent`; story `workflow_rules` | 3, 10 |
| an issue that left `PROJECTS` is not changed, also after a 429 before its DELETE | unit `test_flush`; `test_commit.cpp` | 3, 8 |
| a READ that fails sends nothing | unit `test_flush` | 3 |
| later changes of a failed issue are skipped, other issues and creates are not | unit `test_flush` | 3 |
| an edit that changed nothing is not `applied` | unit `test_flush` | 3 |
| silent only with the right; `may_have_mailed` against `/__mock/mails`; `jira_notify_users = true` | mock `write_mails` | 9 |
| `resolution` is never dropped: on the screen, off it, already in the status | unit `test_transitions`; story `workflow_rules` | 4, 10 |
| several ways are not guessed; a required field without a value | unit `test_transitions`; story `workflow_rules` | 4, 10 |
| a struct without id and name, a NULL in a list, lists of different length do not clear a field | unit `test_encode`; story `quality_engineer` | 2, 9 |
| `{'id', 'name'}` that disagree | unit `test_verify`; mock `write_values` | 2, 9 |
| values of every kind, NULL, `RICH_TEXT 'adf'` in an INSERT | unit `test_encode`; stories `quality_engineer`, `team_writes`; mock `write_values` | 2, 9 |
| formatting is not flattened; `jira_overwrite_formatting` | unit `test_adf`; story `team_writes`; mock `write_guards` | 2, 9 |
| ROLLBACK, a failed statement and a closed connection send nothing | mock `write_basic`; `test/duckdb/test_commit.cpp` | 8 |
| no login, no external access, CA file gone: nothing sent, log written | `test_commit.cpp`, `test_site_write.cpp` | 7, 8 |
| DELETE needs `ALLOW_DELETE` and `WHERE`, also with `USING`, prepared, without the optimizer | mock `write_guards` | 9 |
| both caps, over several statements; 256 MB | mock `write_guards`; story `bulk_update`; 256 MB in `test_commit.cpp` | 8 (rows, MB), 9 |
| a row twice: UPDATE refused, DELETE once | mock `write_guards`; story `bulk_update` | 9 |
| an issue with sub-tasks elsewhere is not deleted; own sub-tasks go first | mock `write_guards` | 9 |
| `RETURNING`, `MERGE`, `ON CONFLICT`, `DEFAULT VALUES`, missing columns | mock `write_guards` | 8, 9 |
| `jira_strict_writes` | unit `test_flush`; `test_commit.cpp`; mock `write_outcomes` | 3, 8, 14 |
| Ctrl-C: between requests, in a pause, while settling; while a statement reads: nothing is sent | unit `test_flush`; `test_commit.cpp`; `test_commit_faults.cpp` | 3, 8, 14 |
| looking for a lost change ends after 30 s, also if Jira hangs | unit `test_flush`; `test_commit.cpp` | 8 |
| a project that is unknown or not among `PROJECTS`: refused before COMMIT | mock `write_guards` | 8 |
| two transactions at once, two logins in one transaction, a secret replaced or dropped | mock `write_concurrent`; `test_site.cpp`, `test_site_write.cpp`, `test_commit.cpp`, `test_commit_faults.cpp` | 7, 8, 14 |
| `jira_request` cannot delete through a body, also with a key twice | unit `test_request_rules`; mock `request_write` | 5, 13 |
| `jira_request` after a lost answer; its issue is seen at once | unit `test_request_rules`; mock `request_write` | 13 |
| a plan never sends a `jira_request` twice: `EXPLAIN`, `PREPARE`, restarted and copied scans | mock `request_write` | 13 |
| own writes are seen at once in all five tables; more than 50 in `jira_query` | `test_recent_scan.cpp`; mock `write_own_seen`; stories with `INDEX_LAG=60` | 6, 14 |
| the mirror gets what a session wrote, and loses what it deleted only by the two proofs of `jira_sync` | mock `write_sync` | 14 |
| no comment to a customer | mock `write_children` | 11 |
| no token or e-mail address in the log and in texts | unit `test_flush`, `test_flush_random`; `test_site_write.cpp` | 3, 7 |
| a writable ATTACH to a real site was refused until package 15 | mock `attach` | 8 |

## 8. Decisions

**For the user: D-1, a second Jira user with few rights.** What Jira does with a silent edit by a user who does not administer the project, and what it says when it refuses a delete, is known only from the documentation. Most users of the extension will be such users.
1. *Set one up before the release (recommended).* One account, invited to the test project without administration, with its own token in `.env`.
2. Release writes as "mock-verified, site open" for such users, and say so in the README. P-6 keeps it safe: nothing depends on the unknown behaviour.
3. Hold writes back until such a user exists.

**Settled:**
- D-2, a create that stays `unknown`: text and log name the commit id, the README has the query (P-5). A function for it can come later.
- Most rows 1,000, most deletes 100, 256 MB; strict off.
- An issue with sub-tasks outside the statement is not deleted; `deleteSubtasks` is never sent. An epic can be deleted, its stories stay without a parent (J-123): the README says so.
- A delete of an issue that is already gone is `rejected` with Jira's words: somebody else did it.
- UPDATE and DELETE of comments and worklogs, DELETE of links, and uploading attachments are not built. Attachments cannot be uploaded with `jira_request` either, as it sends JSON.
- No conflict check between two transactions, except status, rich text, and `updated` of an issue to delete. Changes are not sent in parallel.
- Not taken from the reviews: `BodyMistake` that knows only `add` and `set` (removing one label is a normal edit); a required field as an error whenever the UPDATE does not set it (P-13, the issue may have it).
