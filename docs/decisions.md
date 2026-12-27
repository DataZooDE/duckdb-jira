# Decisions

Assumptions (J-x) are in [assumptions.md](assumptions.md). The DuckDB layer (SQL surface, scans, writes, mirror, errors, slices) is
designed, with its reasons, in [design/duckdb-layer.md](design/duckdb-layer.md).

## Filters

A filter that makes Jira return fewer rows than DuckDB would keep loses rows without an error. So each rule errs towards
not sending, and everything sent is checked again by DuckDB (`SUPERSET`). Nothing is `EXACT` yet: that needs a contract
test that ran on a real site. It is also impossible for every value that can change, because the filter may use an older
state than the values it returns (J-34).

The same lag means that a pushed filter can miss an issue that was changed seconds ago. Nobody but Jira can see that, so
it is documented for users. After its own writes the extension adds the ids it changed to its listing; only `jira_query` needs
`reconcileIssues` (at most 50) for that.

| Not sent | Reason |
|---|---|
| `!=`, `NOT IN`, `IS NULL` | Jira leaves out empty values (J-8); when a field counts as empty for Jira differs from NULL. Exceptions: `status.category`, whose other values are all known, and `resolution IS NULL` (J-50), if `SiteFacts` allows it. |
| Text comparisons, `LIKE` | `~` searches by word stem and misses parts of words (J-10); `=` on a text finds nothing (J-6). |
| Names of options, versions, components and labels made of digits, `EMPTY`, `NULL`, or with white space of any kind at an end | JQL reads them as an id, a keyword or a trimmed text. |
| Texts with U+FFFD | The scan writes this character for half a one, so Jira may hold another text. |
| Names of statuses, types, priorities, resolutions | Jira translates them, JQL may know only the original, and two can share a name. The ids of all that show the name are sent instead, from the site's own lists; without an id, nothing. |
| An id of these that is also the *name* of another entry (priorities named 1 to 5) | Which of the two `priority IN (4)` means is not measured. So a filter on `.id` needs the lists as well. |
| Project names | A key wins over a name, and one project's name can be another's key. |
| Sprint names | Not unique. |
| Ranges of ids or keys | Jira compares the numbers in the keys, DuckDB the ids or the texts (J-4). |
| `timespent` and similar | The clause reads a bare number as minutes. |
| `IS NOT NULL` of a text, a list or the parent | A text can be empty for Jira and not NULL here; what `parent IS NOT EMPTY` leaves out is not measured. |
| Custom fields that hold texts, users, versions or components as lists, and custom fields of statuses, projects or issues | Many come from apps, and how their clauses compare is not measured. |
| Times and dates before 1900 | Which calendar Jira uses there is not known. |

Widened, because the comparison is coarser or in another zone than DuckDB's: times to whole minutes, with every UTC
offset that can apply (all that exist if the user's zone is unknown, or before 1973, when some offsets had seconds); dates by a
day; fractions to whole numbers, also inside an `IN`, which then becomes an `OR`.

An `AND` may lose a part that cannot be sent; an `OR` may not. A part that finds nothing (only projects that the user cannot see)
makes an `AND` find nothing and is left out of an `OR`.

The translation (package 2A) also decides:

- **`parent.key IN (...)` and `parent.id IN (...)` are sent as an `OR`** of single terms. `/jql/parse` is silent about an unknown issue beside a
  known one in a list, but reports one alone (J-6). If an issue shows a parent that the user cannot see, the list would lose
  that issue without a word. For users the `OR` is in the design.
- **What is checked** with `/jql/parse`: every term with a custom field, and every value that no list has confirmed (labels, versions,
  components, parents, users, keys, ids written by the user). Not checked: ids from the lists, categories, and times and dates of system
  fields. The extension writes these itself, and `now()` in a filter would cost a request for each query.
- **`undefined` is a category**, as the column shows it for a status without one. It is no mistake (error 8), though the text of that
  error does not name it.
- **Error 8 for a list** names the first wrong value and shows the whole list corrected. If one of its words has no category, the sentence with the
  right SQL is left out. The words of Jira's screen are understood in any case, in English only.
- **Open measurements:** M-4 and M-16 are switches in `SiteFacts` (M-4 is on, see below); M-21 is decided by `ids_of`,
  which answers false for other languages; a user's name (M-22) is refused in `Literal`, where a comment says what to change.

A property test compares random filters over random issues with a small JQL that takes, where the site's behaviour is not
known, the reading that finds fewer issues.

The lists of names and the checks (package 2C, `jira_names.cpp`):

- **`empty_resolution` is on** (M-4 is measured, J-50). `open_sprints` and `past_sprints` stay off until M-16.
- **`offset_at` is not filled yet (open):** it needs a time zone database. Time filters are widened by every offset that exists: right, but wide.
- **Lists are used again for 60 seconds**, whatever `jira_metadata_ttl` says, because a status created meanwhile can share a name. Verdicts of
  `/jql/parse` are kept for `jira_metadata_ttl`; expired ones are dropped when one is stored.
- **A project key that the remembered list lacks** reads the list once more, unless it was read during the same call: the project may be
  new, and Jira would not be asked for its issues. Without that reading a key is not taken for unknown. Names need nothing of the
  kind, as an unknown name is not sent.
- **One request for the same thing.** Who asks meanwhile waits and gets the answer or the error. An interrupted query affects only itself.
- **Paged lists end only at an empty page**, as for the projects of ATTACH: one request more for each.
- **Every answer of a list must name the logged-in user**, else `/myself` is asked: a list for nobody can lack entries.
- **Empty lists:** if a needed list of names is empty, `ids_of` is not given, as "no entry has this name" cannot be told from "unknown". If the
  list of projects is empty, `project_id` is not given. A list that failed or cannot be read is an error and is not remembered.
- **Languages:** for a user whose language is not English no list of names is read, so filters on the names and ids of statuses, types,
  priorities and resolutions are not sent (M-21). Project keys are.
- **User names are never sent** and `/users/search` is not asked: M-22 is shown for one person only.
- **`Check` says only yes or no.** `jira_query` needs Jira's messages and asks `/jql/parse` itself.

## Virtual columns for custom fields (spike S-1, 0D)

**Yes on DuckDB 2.0.1 and on 1.5.6, for reading.** `customfield_10035` can name a field that `SELECT *` leaves out. Use it,
and keep `jira_describe`. It does not help a script that *writes* by field id. Measured with a table of made-up rows
(`src/ext/spike_s1.cpp`, `test/spike/spike_s1.sql` on branch `spike/virtual-columns`).

| Case | 2.0.1 | 1.5.6 |
|---|---|---|
| `SELECT *`, `COLUMNS(...)`, `EXCLUDE`, `DESCRIBE t`, `duckdb_columns()` | real columns only | same |
| By name (any case, `t.`, `catalog.schema.t.`), beside the label of the same field | works | same |
| `WHERE` (`=`, `>`, `IN`, `OR`, `IS NULL`), `ORDER BY`, `GROUP BY`, windows; a pushed filter reaches the scan under the virtual id | works | same |
| Struct member (`customfield_10035.name`), also in `WHERE` | works | same |
| `count(*)`, join `ON`, correlated subquery, `SUMMARIZE`, `CREATE TABLE AS`, `PREPARE`, `EXPLAIN`, `DESCRIBE SELECT customfield_...` | works | same |
| A view that names it (the view's column is then a normal column) | works | same |
| Through `SELECT *` in a view, subquery or CTE | not found | same |
| `USING`, `NATURAL JOIN` | `USING (customfield_...)` joins, but `*` keeps both sides' real columns | same |
| A real column (a label) has the same name | the real column wins | same |
| 300 virtual columns | works | same |
| `UPDATE`/`DELETE`: in `WHERE` or on the right of `SET` | binds | same |
| `UPDATE ... SET customfield_...`, `INSERT (customfield_...)` | column not found | same |
| `UPDATE ... RETURNING customfield_...` | not found | same |
| `DELETE ... RETURNING customfield_...` | **INTERNAL error** ("inequal types") | not found |
| `DELETE ... RETURNING rowid` | **INTERNAL error** | **INTERNAL error** |

The error for an unknown name suggests real columns only.

What the code has to do (1D):

- `TableCatalogEntry::GetVirtualColumns()` returns `rowid` and, per custom field, `VIRTUAL_COLUMN_START + field number` with
  the name `customfield_N` and the type of the real column. The name binder reads this list. `TableFunction::get_virtual_columns`
  alone does not work: the names are not found. Setting it is optional; if it is set, it replaces the entry's list in the plan,
  so it must return the same.
- The scan function needs `get_bind_info` (`duckdb_compat::MakeTableBindInfo`) and `duckdb_compat::SetTableEntryGetter`.
  Without them there are no virtual names at all, and `UPDATE` says "Can only update base table".
- `projection_pushdown = true`, or planning fails.
- **A column id is not an index.** Test `IsVirtualColumn(id)` before using it in the columns of the scan, the table filters,
  `statistics` (which also gets `rowid`), `supports_pushdown_type`, `pushdown_complex_filter`
  (`get.GetColumnIds()[binding].GetPrimaryIndex()`) and `to_string`.
- One query can ask for the label and `customfield_N`: two column ids, one Jira field. Ask once, fill both.
- Table filters differ between the lines, virtual or not: 2.0 wraps `IN` and `OR` as optional filters; a struct member
  arrives as `struct_extract` on 2.0 and `struct_extract_at` on 1.5.6.
- `DELETE ... RETURNING` is refused anyway (design §8), but a virtual column in it, on 1.5.6 only `rowid`, fails while DuckDB plans,
  before `PlanDelete` is called. `CheckWrites` refuses it right after binding ("Writes").
- Not tried: `late_materialization` (leave it off), a real Jira scan.

## A user's own JQL, and an empty answer

Jira answers a wrong login and a mistyped field with an empty result (J-6, J-13). The DuckDB part has to
- check the login once per connection with `/myself`, and treat `X-Seraph-LoginReason: AUTHENTICATED_FAILED` on any
  answer as an error;
- check a user's JQL with `/jql/parse?validation=strict` before the first page and show its errors.

The same silence would hide a mistake in a pushed filter. So generated terms with names or custom fields are checked the same
way, and a term about which Jira has any complaint is not sent ([design/duckdb-layer.md](design/duckdb-layer.md) §4).

The search answer can also carry `warnings`, among them that the result was cut short. They are an error, for the same reason.

## Paging and parallel reads

- The cursor stops with an error on a repeated token, on a page without a token that does not say `isLast: true`, and on a page with
  the same issues as the one before. It does not compare single issues across pages.
- Tokens are sequential, so one search cannot be read in parallel. Two ways to read in parallel:
  1. **Ids first, then `issue/bulkfetch`.** A search for ids alone gives large pages (200 in one page seen, 5000 asked
     for); then blocks of up to 1000 ids (100 with `*all`, comments or changelog) are fetched in parallel. No bounds have
     to be guessed. Issues that `bulkfetch` leaves out were deleted or hidden meanwhile, unless they stand in `issueErrors`:
     those exist, could not be delivered, and are asked for again. Otherwise a mirror would delete them.
  2. **Windows of `created`**, `>= a AND < b` in whole minutes of the user's time zone (J-5). `created` never changes, so
     an edit during the scan moves no issue to another window; `updated` would. A minute cannot be split by time: bulk
     creates put over 100 issues into one. It can be split by `id >= x`, within one project, where `x` is an issue found
     before (J-4); otherwise it is read page by page.
  The first is the simpler default. How it performs with many thousands of issues is not measured.
- The extension's searches are sorted by `created`, then `key`. `created` never changes; a key does when an issue moves to another
  project, and in the order of keys it could jump to a part that was read already.
- Page tokens hold the JQL in base64 and are never logged.
- **Half a character** (package 1E). JSON can hold one half of a character beyond U+FFFF (`"\ud83d"`), for example where a text was
  cut inside an emoji. The JSON reader then refuses the whole answer, up to 1000 issues. Each such half is replaced by the
  replacement character U+FFFD before anybody reads the answer (`Site::CheckAnswer`, so for scans, lists and `jira_request` alike), as browsers do: the row stays, and the place shows. Naming the issue in an error
  would make the table unreadable until somebody repairs a text that Jira itself accepted. Nobody has seen Jira send one.
- **The login is proven for every answer**, not only for empty ones: each page of a search, each block of issues, the lists of fields and
  projects. If one does not name the user of `/myself`, the last request of that search, block or list is `/myself`. A token that is revoked in
  the middle would otherwise end the list early, or bring public issues without some of their fields, and no error. Jira names the user on
  each answer, so this costs no request unless a proxy removes the header.
- **An issue without the object `fields` is an error**; a single field that is missing is NULL (J-31).
- An issue is listed once, whatever Jira repeats. A page with only known issues, or 100 empty pages in a row that promise more, are an
  error: the search would never end.
- The blocks of the first page are small (200 issues with rich text), those of later pages up to 1000, each cut again by the weight of the
  issues seen until then. A block that is too large or takes as long as the time-out is halved and not repeated; so is one
  that a gateway ends with 504. Blocks that begin later ask for no more than that half.
- An issue that Jira cannot deliver is asked for three times: in its block, in a tenth of it, alone. Then the statement fails.

## Login, catalog and columns (slice 1)

- **What is remembered belongs to the login** (site, address, token), not to the name of a secret or a catalog: two secrets with one login share
  it, and a changed token starts anew. A statement whose secret changes after it was bound ends with an error; it does not go on with the old
  login. If the secret now names another site or user, the catalog must be attached again.
- **Pauses belong to the site and the process.** If one is longer than `jira_max_retry_wait`, the next statement fails at once and says how many
  seconds are left, instead of waiting for nothing.
- **ATTACH asks for the user, the fields and the projects** each time, so a wrong token or project fails there. Later, listing tables asks the site nothing: `SHOW
  TABLES` in one catalog must not depend on another site that is slow or gone. It shows the columns as they were read last.
- **A changed list of columns makes a new table entry**; the old one stays until DETACH, because a query may still use it.
- **`ATTACH OR REPLACE` always replaces.** DuckDB would keep the old catalog if it saw no difference, and with it the old `PROJECTS`.
- **Every ATTACH of a real site is read-only for now**, and asking for more is an error, not a silent downgrade. Until writing is built (slice 6), the errors for
  a write say so and give no ATTACH to copy: it would only lead to the next error. (This was so until commit a46acae: a real site can now be attached for writing; read-only stays the default.)
- **A path that is no site is not repeated in the error**: it can hold a login (`https://user:token@host`). DuckDB 1.5 itself
  repeats it if it begins with `https://` and httpfs is not loaded: it fails before the extension is asked, and we cannot change that.
- **What DuckDB does by default for its own tables must be overridden.** `CREATE INDEX` is planned before DuckDB looks whether the
  database is read-only, and its default wrote into the memory of our scan.
- **A value that does not fit its column is NULL** and is listed once in `jira_conversion_failures()`, also if the query names the column twice. One odd value
  must not end a scan of a whole project.
- Of the filters only `id` and `key` with `=` and `IN` are used so far, to fetch these issues without a search. DuckDB keeps all filters, because
  Jira finds an issue by an old key and in any case.

## Login as a user (slice 5, [design](design/login.md))

Tested against a simulated Atlassian only.

| Decision | Reason |
|---|---|
| ATTACH before the first `jira_login` is an error that names the call. In the ServiceNow extension it works, and the first query fails. | ATTACH asks for the user, the fields and the projects here, and all three need a login. |
| No refresh token is sent while the secret's file cannot be written. | A renewal that is never stored leaves a used token in the file. After Atlassian's 10 minutes nobody can renew with it, and the user has to sign in again. |
| A change that was answered 401 is sent again only if the answer is JSON in Jira's or the gateway's form. | With a page of a proxy nobody knows what Jira saw, so the change stays `unknown`, as for every other page. |
| Which of two stored tokens is newer is decided by "was it already sent from here?", not by "is it the one this renewal started from?". | An old token that another process writes back would otherwise be taken over. |
| Each user or company makes its own OAuth app. | An app of ours would need our client secret in a public binary. |
| The default scopes only read; the access token is stored in the secret as well as the refresh token. | Asking for less is the safe default. Without the stored token each short run would renew, and two processes could end each other's token. |
| PKCE is not sent. | Atlassian does not document it for apps, and an unknown parameter could break the sign-in. A real sign-in has to show it (M-14c). |
| `jira_login` does not run inside a transaction. | The secret is written over another connection, which an open transaction does not see. |
| `jira_login` first takes the persistent secret's file into DuckDB's copy and reads it over a new connection. | DuckDB reads a file once, and a statement keeps its view: another process's new app would be ignored. |
| `jira_login` reads what is stored before the secret that it signs in with, and refuses if the two differ. | The other way round, a secret replaced between the two reads got the login and the cloud id of the old site. |
| The port is bound before the browser is opened, and no other port is tried. | Nobody is sent to a port that another program holds. |
| The address is not printed when a browser command of your own is set and no terminal reads the output, and the error then does not point at it. | It would name something that is not there. |
| An error about the login keeps its reason and its advice apart until the text is made, and only the COMMIT chooses the advice. | A statement can be run again. A transaction of which something was applied must not be: its creates would exist twice. |
| What a failed write to the secret's file displaced is kept in a second file until it is back, and the process remembers what it put back over an open transaction. | DuckDB 1.5.6 deletes the file before it writes the new one, and 2.0.1 writes it before it finds a conflict. Either could lose a secret or bring a dropped one back. |
| No `jira_logout`. | No documented address revokes a token; consent is taken back in the Atlassian account. |

## Tests (slice 1)

- **Stories run twice:** in DuckDB's test runner, which has the extension linked in, and in a stock CLI that loads the shipped file. A story that would
  be skipped is a failure, and one that belongs to a later slice is not copied, so neither looks like a pass.
- **On a real site they run through the proxy.** It passes on the site's one plain sentence for a wrong token, because a story asserts it; any other answer that is not JSON is replaced.
- **The sanitizers need DuckDB built with them** (`make asan`, `make tsan`). With a normal DuckDB, AddressSanitizer does not see what DuckDB
  writes into our memory, and ThreadSanitizer, not seeing DuckDB's own locks and atomics, reports the hand-over of tasks as races.

## Writes

- 50 issues per request. The failures name their row (`failedElementNumber`); the created issues take the other rows in
  order. If that does not give exactly one result per row, the outcome of all rows is unknown.
- If the connection breaks after a create was sent, it is unknown whether the issues exist. Creates are never repeated.
- Mails (decided by the user, 2026-12-23): never by default, but no change is refused because of them. Edits and worklogs ask
  Jira for silence (`notifyUsers=false`) if the user may administer the project; otherwise, or if that is not known, they are sent without it from the start, so that nothing is sent twice. Creates, comments, transitions and
  deletes have no silent way and are sent. There is no limit on their number.
- Marker (decided by the user, 2026-12-23): every created issue has a hidden property with a random commit id and its number in that COMMIT, no personal data,
  so that a create whose answer was lost can be found again.
- **What is not certain is `unknown`**, and only an answer that names our account is about the row (J-124). The rules, the reviews' findings and what was not taken from
  them are in [design/writes.md](design/writes.md).
- **A COMMIT reads secret, settings and CA file never or once** (`SiteWriter`): DuckDB has no transaction then, and what fails before the
  first request is surely "nothing was sent". Changes have a transport of their own that waits 180 s. However a request is marked, a change is never repeated
  after a lost answer.
- **Who we are is fixed when the COMMIT begins**, from the `/myself` of the staging; only if nobody asked, the COMMIT's own `/myself` says it. Otherwise an answer for
  somebody else could make his answers count as ours. Where a proxy cuts the header, only the text of `/myself` proves the login.
- **Bodies of a COMMIT keep the e-mail address**, as it can be a value that is compared; the token is taken out of them. Every text for a
  user is redacted after its JSON was decoded.
- **A `resolution` that a transition does not take follows as an edit** (J-122). Refusing it, or dropping it, was rejected.
- **A comment into a service desk is refused** until its behaviour is measured: it could reach a customer.
- **`jira_transition`** chooses among several ways to a status. It is never used where one way exists, so that it cannot send an issue somewhere else.
- POST and PUT can delete, merge and archive too. So `jira_request` sends them without `ALLOW_DELETE` only to paths on a list
  of harmless ones; a list of forbidden words would miss what Jira adds.
- **A writable ATTACH works only for an address of this computer, with `jira_allow_insecure_loopback`**, until the last package: `main` publishes binaries,
  and half of the writes would be worse than none. What is not built says "not supported yet", in a real site's ATTACH as before. (Over since commit a46acae.)
- **A COMMIT ends its transaction on every path.** DuckDB takes a failed COMMIT for rolled back and does not call `RollbackTransaction`; what stayed in the
  manager would leak. The error is of type IO: an internal or fatal one would invalidate the database, and what Jira refuses is neither.
- **The log is emptied before the first request**, so no failure can leave the outcomes of the COMMIT before as if they were of this one. A
  transaction that only read, and ROLLBACK, leave it.
- **After the first Ctrl-C only another Ctrl-C counts.** The interrupt is taken back (`ClearInterrupt`), or the second could not be told from the first. The time of
  `max_execution_time` stays over, so it cancels but does not end the looking for lost changes; that ends after 30 s.
- **A cancelled COMMIT can be reported as DuckDB's own `Interrupted!`**: if a worker thread runs it, DuckDB's main thread can see the interrupt first. It waits for the COMMIT to
  end all the same, so `jira_last_commit()` holds the truth. We cannot change that text.
- **After a statement that failed, COMMIT sends nothing.** DuckDB 2.0 takes it for a ROLLBACK and reports success; the log is then still that of the COMMIT before.
- **A request that looks for a lost change ends with those 30 s** (`Step::until`). A search that hangs would otherwise keep the user for its own time-out.
- **A request that cannot be built counts as not sent**, not as an exception that ends the COMMIT: nothing of it is out, and the flush knows what to do without an answer.
- **An INSERT needs `project`, `issue_type` and `summary` by name, and no NULL in them**: Jira would refuse each row, after a request for 50 of them.
- **The project of a new issue is looked up while staging**, though Jira takes a key: `PROJECTS` is made of ids, and a create whose answer is lost is searched for in its
  project. So an unknown project is an error of the statement, and nothing is sent. One request, and only if the list is not known yet.
- **The limit on rows counts what it does not keep**: rows beyond `jira_max_write_rows` are not made into changes, but the error names their number, so that it can
  be copied into the SET. It counts all statements of the transaction, like the 256 MB.
- **Two logins in one transaction are an error of the second statement**: a COMMIT sends with one login, and a silent choice would write in the wrong name.
- **What needs no data is refused right after binding** (`CheckWrites`, a `post_bind_function`): writing at all, the table, `RETURNING`, `ALLOW_DELETE`, the `WHERE` of a DELETE.
  When `PlanDelete` runs, the optimizer has folded `WHERE true` away, and `RETURNING` has failed inside DuckDB. *Rejected:* `pre_optimize_function`, as `PRAGMA disable_optimizer` turns it off.
- **A DELETE's own `WHERE` is the filter directly below it.** One inside a `USING` restricts nothing of the issues.
- **The fixed tables name themselves in their scans**, or DuckDB answers every UPDATE and DELETE of them with "Can only update base table". They have no `rowid`.
- **UPDATE and DELETE look at their issues once more by id before they stage them**: 100 in a request, for key, summary and project. The scan can be minutes old, and it may have come from
  the search, which lags. One that is gone, or has left `PROJECTS`, fails the statement and nothing is staged.
- **A DELETE stays with the issues as its scan read them.** `updated` is read with them and compared twice, at that look and at the start of COMMIT; an issue that somebody changed might
  not match the `WHERE` any more. For an UPDATE the last one wins, as decided, except for rich text.
- **`updated` is compared before the first change of a COMMIT**, for all its deletes: deleting an issue can touch others, and its own UPDATE before the DELETE is no reason to keep it.
- **An UPDATE of rich text reads the old text with the scan** and compares it with the document: the new text may be made of the old one. Only then does the guard ask whether there is formatting, so it judges
  the text that the statement saw. NULL needs no `jira_overwrite_formatting`, as it says that the text shall go.
- **Sub-tasks of a DELETE go before the others**; `deleteSubtasks` is never sent. A parent with sub-tasks that the statement did not name is refused by Jira and stays.
- **An issue that a join brings twice** fails an UPDATE, also with twice the same value, and counts once in a DELETE.
- **Names of users are looked up in the whole list, per statement**, not in a cache: a colleague may have left. A name that two active accounts show is refused.
- **`{'id': '2', 'name': 'Low'}` that disagree are sent by the id**; the log says `different`. Comparing them while staging needs the list of each field.
  A `status` is the exception: its transition names both, so there it is an error of the statement.
- **The look at the issues of an UPDATE brings their transitions too** if it sets `status`, so a status costs no request more, except one for each way that has a screen.
- **The old status is read with the scan** and compared at that look: the `WHERE` may have asked for it. At COMMIT it is compared again.
- **An issue that an earlier statement of the transaction moves gets its transition at COMMIT**: what is open to it after that move cannot be asked before. If nothing is, that row fails
  in the COMMIT, after others were sent.
- **`status` counts as a change of its own in `jira_max_write_rows`**, so the error names rows and changes. For rows beyond the limit the number is an estimate, two if other columns are set.

- **A document without content reads as NULL** (`RICH_TEXT 'text'`): an edit to NULL leaves one behind (J-131), and `SET description = NULL` must then be found by `IS NULL`. With `'adf'` it is shown as it is.
- **NULL for the priority of a new issue is refused while staging**: Jira answers 400 (J-130). It is not left out silently, as the issue would get a default that nobody wrote.
- **Every 429 counts as "not done"** and is sent again, also the one for too many writes to one issue. *Rejected* (review, 2026-12-25): taking that one for `unknown`, as Atlassian's
  documentation does not say that nothing happened. A hundred comments on one issue would then end in a COMMIT that stopped, for a case that nobody has seen; 429 means "not accepted" everywhere else.
- **Documents nested deeper than 500 levels are not compared** but count as different: yyjson compares by calling itself, and a hostile document would end the process.
- **`parent` may lie outside of `PROJECTS`**: it is sent as written, and only the new issue's own project is checked. Documented instead of checked, as looking it up costs a request for each.

## Mock

- Unknown *values* are no error even in strict mode, as they are a normal question. Unknown fields, operators and
  malformed literals are, because the extension must never send them.
- With `index_lag` only the filter uses the older state; the values are the present ones (J-34). That an older state comes
  back later is not simulated.
- `NOT` is applied as the opposite operator, not as SQL's `NOT`: it leaves out empty values too (J-8).

## `jira_query` and `jira_approximate_count` (package 2E)

- **Jira checks the user's text each time the statement runs**, not when it is bound: a prepared statement can be old, and a value
  that is gone would find nothing, silently. So `EXPLAIN` and `PREPARE` do not report typos.
- **The text goes to `/jql/parse` alone**, before `PROJECTS` or `WHERE` is added, so it cannot close the parenthesis around it. What
  Jira accepts but `SplitJql` cannot read (a backslash outside of quotes) is refused all the same.
- **Only `errors` count.** An answer with neither errors nor a structure is an error too. `warnings` are ignored.
- **`ORDER BY` holds:** the rows of a block wait until all of them are there and are sorted back into the listed order. An issue that
  is edited during the scan can still be missed if the order depends on what was edited (J-20).
- The error says "would give a wrong result", as Jira's search ignores an unknown sort field (J-55).

## Which way a query on `issues` is run (package 2D)

- **The lists of names and the checks of terms are asked for while DuckDB plans**, so that `EXPLAIN` shows the ids that are sent.
  `DESCRIBE`, views and binding ask nothing. **A statement that starts more than 5 seconds after it was planned decides again**: a
  prepared one can be old, and a new status with the same name would be missed. Lists and verdicts are kept (60 s, `jira_metadata_ttl`), so that costs a
  request only when they are old.
- **All filters of a scan are translated together**, also if DuckDB hands them over in several calls. A list that nobody asked for is empty in
  `SiteFacts`, which reads as "no other entry has this name". DuckDB 1.5
  hands over the same filters twice; those are not looked at again.
- **No list is read for a filter that could not be sent anyway.** It is translated first with facts that know every name.
- **An error of a list or a check is the error of the query.** Reading every issue instead would hide it behind a query of an hour.
- **Way A** needs no lists: `key` or `id` with `=` or `IN` decides alone, and the other filters stay with DuckDB.
- **Way B only if every filter is sent.** With one that DuckDB checks alone, the rows for `LIMIT 1` can be anywhere, and B reads one page after
  another; C reads the same issues in parallel.
- **Without any filter, way B ends after the rows that `LIMIT` and `OFFSET` need.** If the scan waits for DuckDB to stop, the page after them
  is already asked for: twice the requests of each `LIMIT 10`. The number is only used if nothing but projections is between `LIMIT` and
  scan. With a filter the pages have 100 issues and go on until DuckDB stops.
- **Way B asks for `project` if no field is needed.** With ids alone Jira sends no key and can list deleted issues (J-34).
- **`count(*)` counts the ids of the search**, 5000 with a request, if no filter is left for DuckDB and so no column is read. The number is
  that of Jira's search: just after a deletion or a move it can be the older one (J-34). With a `WHERE` every issue is read and checked.
- **No row before the login is proven**, in ways A and B too. With `LIMIT` DuckDB stops after the first rows and would never ask for the proof
  at the end. So rows of an answer without the user's id wait until `/myself` has answered.
- **A page of whole issues that is too large or too slow is halved** like a block. A page of ids is repeated.
- `resolution IS NULL` is sent as `IS EMPTY` because of J-50. `IS NOT NULL` is sent as `IS NOT EMPTY`, which relies on "a value that is not
  null is not empty" for each kind of field; the mock cannot tell the two apart. The real site agrees for the kinds in J-57.
- **A long `IN` list is sent as it is**: 20 000 values are fine (J-58).

## Lists that are paged by a number (package 3A)

- **A list ends only at an empty page.** A short one need not be the last.
- **The page after a full one repeats its last row.** If nothing on it was seen before, rows were removed meanwhile, others can have moved to a page that was
  read already, and the scan fails. It costs a row per page. **Not noticed:** a row removed after a short page, and a project that is renamed so that it moves
  in front of the place where the scan reads; Jira has no order that does not change.
- **A row that is in two lists, or comes twice as others moved, is shown once.**

## Versions, components, boards and sprints (packages 3B, 3C)

- **Components come from `project/<id>/components`, the list without pages.** One answer, so nothing can move between pages.
- **The list of projects is read for every scan of versions and components**, also with `PROJECTS`, so that `project_key` is right after a rename. Archived
  projects are not asked: their versions and components are missing, without an error. `projects.archived` says which ones these are.
- **`board_id` is the board a sprint was made on.** A filter on it asks only the boards it names, if all of them are in the list of boards. If one is not (deleted,
  hidden, outside `PROJECTS`), all boards are asked, as another one can show its sprints. This relies on J-60.
- **With `PROJECTS`, a board that is located in another project, or in none, is not shown.** A sprint made there and shown by a board inside is.
- **Only the refusal "The board does not support sprints" is skipped.** Any other text is an error, so that no rows are missing without one.

## Statuses ([design](design/statuses-and-links.md), slice A)

- **`/status`, not `/statuses/search`:** the latter needs the right to administer. `/status` holds the statuses of
  team-managed projects (J-64, measured 2026-12-25); those projects also use statuses without a scope. A hidden project
  and a company-managed one are not checked.
- **Two project columns.** NULL means "does not belong to one project", so a project whose key is unknown must not look like it: `project_id` is
  set and `project_key` is NULL. The list of projects is read, before the statuses, only if `project_key` is read.
- **One row per status**, not per project and status: the join with `issues` would multiply.
- **`category` is flat text**, and the words of Jira's screen are an error, as for `issues`, sent or not.
- **With `PROJECTS`: theirs and all shared ones.** Leaving out unused shared ones would break the join with `issues`, and
  `/status` does not say who uses them.

## Links ([design](design/statuses-and-links.md), slice B)

- **One row per link and end** (decided by the user). A row per end means that a filter on `issue_key` asks for exactly the
  issue that the row comes from. With one row per link, `source_key = 'HR-1'` would read HR-1, and lose a link that is
  visible from its other end, without an error.
- **Nothing about the other end is sent**, for the same reason.
- **Blocks of 100 issues:** Jira refuses more for `issuelinks` (J-66). The same limit was missing for the column
  `issue_links` of `issues`: with more than 100 issues the query failed. For a field that has the limit without being known
  here, a refused block is asked for again in halves.
- **Without the field `issuelinks` on the site it is an error**, also when no issue can match: an empty table would read
  as "nothing is linked". The list of fields is the one that `issues` uses, read again after `jira_metadata_ttl`.
- **An issue that comes without the field has no rows**; `issues.issue_links` is NULL there.
- **The other end's summary, status and type are no columns:** with `PROJECTS` they would be content from outside.
- **60 links of one issue came whole** (J-67). Nothing would say that Jira cut a longer list short.
- **A block reader of its own**, not shared with comments: it has no own lists, no second look and no refused list.

## Comments and worklogs (package 4A)

- **With `PROJECTS`, issues whose own list was read are looked up once more** (`bulkfetch` of the field `project`, one per block) before their rows are
  shown: the list names no project, and the issue can have moved out since it was read. The rows of an issue that is gone or outside are dropped.
- **The same look decides what a 404 of an own list means.** The issue is gone: no rows, no error. It is still there: the 404 is the error of
  the query, as its comments would be missing.
- **An own list is read from its start, not from where the issue's part ends:** an issue brings the newest 20 comments, the list has the oldest first, and
  in between can change. **Its pages overlap by one row.** If another row stands there, one before it was deleted, and one that was not read can have moved to a page
  that was. Then the list is begun again, at most 4 times, then it is an error. Up to 100 comments cost one request, 200 cost three.
- **An issue without the field `comment` or `worklog`, or with null, is asked for its own list.** Nothing says that it has none. **Not checked:** what a
  site with time tracking switched off answers; it could cost a request per issue or be an error.
- **Fewer rows than `total` is an error**, not a shorter result. If `total` counts comments that the user may not see (J-52, open until there is
  a second test user), the table cannot be read for such an issue, and the text names this as the possible reason. If a page
  leaves them out in its middle, the overlap can look like a deletion, and the other text comes.
- **`contains(<list>, column)` is read as `IN`:** DuckDB 1.5 plans `issue_id IN getvariable('ids')` so, and every issue would be read. `NOT contains` is
  `NOT IN` only if the list has a value; a NULL in it equals nothing. With an empty list of ids or keys no issue is read.

## New comments, worklogs and links (packages 11 and 12 of the writes)

- **A comment only where no customer can be.** It is staged only for projects of the type `software` or `business`;
  `service_desk`, every other type and a type that cannot be read are refused. A list of the forbidden would let a new kind
  of project through.
- **A comment is sent right after a look at its issue**, like a delete: an issue that is in another project than the
  statement saw is not commented (`rejected`, `not sent: ...`). This costs one read per comment.
- **A link needs both ends inside `PROJECTS`**, while staging and at COMMIT: it changes both issues.
- **A relation that reads the same from both ends** (`relates to`) is taken as the outward phrase. One phrase of two types,
  or of both directions, is refused.
- **A link is looked up right before and read back after it.** `POST /issueLink` answers 201 without a body (J-160). A lost one is
  `applied` if it is there now, also if it was there before: Jira makes no second one, so the site is as the statement wanted it.
- **A link whose issue the same COMMIT deletes afterwards is not read back**: `applied`, `unverifiable`, with the reason. The link went with
  the issue, so its absence is no difference, and a strict COMMIT must not fail for it.
- **A 401 (JSON) to a bulk create skips its rows** ("no longer accepts the login"), as for every other change. They were `unknown`, though a 401
  creates nothing.
- **A column that cannot be written is refused**, such as the `visibility` of a comment: dropped silently, the comment would
  be open to more readers than the statement said.
- **UPDATE and DELETE of the three tables** reach the catalog because their scans name their table entry (`FixedTableBind`);
  before, DuckDB refused them in its own words.

## Uploads ([design](design/attachments.md), T-1 to T-9)

- **T-1, `attachments` has no `content`:** `SELECT *` would download everything, and a NULL would lie. A list that is missing is an error.
- **T-2, bytes come from a function that is asked by issue:** Jira does not say to which issue a file belongs (J-196), so by the id alone neither
  `PROJECTS` could be kept nor `issue_key` be filled.
- **T-3, a download asks with `redirect=false`, and a 303 is never followed:** no login and no file goes to or comes from another host.
- **T-4, uploads go into a table of their own**, whose `content` is `UNION("text" VARCHAR, bytes BLOB)`: a cast cannot be told from the user's own once it
  is bound, and `VARCHAR` to `BLOB` changes some texts and fails for others. A query that mixes both itself makes bytes of them before we see it;
  the reference says so. `SELECT` is refused after the statement is bound, not while: a `DESCRIBE` binds a scan too. `COPY FROM DATABASE` and
  `EXPORT DATABASE` read every table, so there a scan of it finds nothing.
- **`JSON` as `content` is refused**, wherever the cast to the `UNION` stands in the plan: DuckDB takes the document for a tagged union, and
  `{"text": "hello"}` would arrive as `hello`. Not seen are casts inside a reader: `COPY uploads FROM` a JSON file, or a Parquet file with a `JSON` column.
- **T-5, a file is staged and sent like a comment**, one in a request. The sizes of a chunk are added up before a byte is copied. From then on the bytes are held
  once, and the request reads them from there. In the sum each file counts 4 KB more than its size, for what is kept beside it;
  a single file may have all of the 256 MB. What Jira would change in
  a name is refused while staging. The boundary is random and is kept if the file goes out again.
- **T-6, no upload where a customer may be**, as for comments; there is no hint at `jira_request`, as it cannot send files. If the issue is in another
  project at `COMMIT` than while staging, the file is not sent.
- **T-7, a lost upload has no marker.** The files of the issue are read right before it. After a lost answer they are read again: exactly one new file
  of our account with this name and size is downloaded, and only equal bytes are `applied`. All else stays `unknown`, and nothing is sent twice.
  While the bytes of that one could not be read, the download is tried again within the 30 seconds; bytes that differ are final.
  Without the account of the login a file cannot be told from a colleague's, so it stays `unknown`.
  Another run with the same login that attaches the same name and bytes at that moment cannot be told apart: the lost upload may then be `applied`
  although only the other one arrived, and the issue has one file for two `applied` rows.
- **An issue that comes without its list of files** at `COMMIT` gets none, and the other issues get theirs: that is about the issue, not the site. Without
  an answer the `COMMIT` stops.
- **The body of that download is neither cleaned of the login nor repaired**, unlike every other answer: it is compared byte for byte, and never shown or
  logged.
- **T-8, verified by the answer:** name, size and author. 400, 404 and 413 that name our account are `rejected`, also if they are not JSON (J-199).
- **T-9, not built:** deleting files, thumbnails, the inside of ZIP files, attachments in `jira_sync`.

## Changelog (package 4B)

- **A block of up to 1000 issues is paged by token.** A change is kept once (by issue and change id), so a change that a new one pushed to the next page is not
  there twice. A token that comes again, a page with nothing new that names another one, and 100 empty pages in a row are errors. A token goes on
  behind the last change it brought (measured, J-62), so an issue deleted between two pages hides no other change.
- **Key and project** come from a fetch of the issues that have changes, after their changes were read: one request per 1000 issues, and only if `issue_key` or
  `project_key` is read. *Rejected:* from the listing, which then has 100 issues a page instead of 5000. An issue deleted in between has no rows. Issues that a
  filter names are fetched first instead (missing ones, `issueErrors`, `PROJECTS`).
- **With `PROJECTS` this fetch is always made**, as with own lists of comments: the changelog names no project, and an issue can have moved out.
- **Until then the rows of a block wait in memory:** the changes of up to 1000 issues per stream.
- **`field_id` is sent only if the site lists every value of the filter as a field.** What Jira does with another id is not known; a refusal would make an error
  of a filter that finds nothing. So `issuekey` is filtered by DuckDB alone. A filter without a value (an empty list) reads nothing.
- **A heavy page of changes is not asked for in smaller ones** (`maxResults` is not sent): an answer over the size limit is an error.

## What a scan did not get (package S9 of `jira_sync`)

- **A report per query, not a set per connection.** A connection of our own listens (`UnreadIssues::Listen`); DuckDB's `QueryBegin` starts a new report, and `Take()` hands out the one
  of the last query, once. So whoever forgets to take it, or runs another statement in between, gets one that is empty *and not complete*, never that of another query.
- **`complete` is said, not assumed.** Only if the query succeeded, and every scan of it asked by id and handed out its last row. After a LIMIT that stopped it, an error or an interrupt some blocks were never
  asked for, and an empty set would read as "nothing is missing".
- **Not complete either:** a scan by key, as an issue can come under another key than the one asked for; one that a search alone answers; and a changelog of listed issues.
- **`issueErrors` are not in it:** such an issue is asked for again, and if it never comes, the query fails with its id.
- **The changelog says nothing about `changelog/bulkfetch`** (J-79). By id, `issue/bulkfetch` comes first and shows what is missing; an issue that only the changelog left out looks like
  one without changes. `jira_sync` has to compare with the history that it has.
- **Rows of an issue in the report can have come:** its list of comments has several pages, and it went between two of them.
- **Users pay nothing:** without a listener a scan looks once whether there is one, and its blocks and listing are the ones from before. With one they are wrapped.

## Own writes are seen at once (package 6 of the writes)

- **Ids are added to what a search lists, DuckDB decides.** It checks every filter of the five tables again, so a wrong candidate costs a fetch and no wrong row. The one thing it cannot
  check is the user's JQL in `jira_query` (and `jira_approximate_count`): there nothing is added.
- **No search page brings a remembered issue.** The listing leaves it out and gives it a block of its own at the end, the same in `ReadBlocks` for all five tables. So none comes twice, what was deleted
  or left `PROJECTS` is dropped by `issue/bulkfetch`, and `count(*)` counts it only if it is there. The rows of those issues therefore come last.
- **`LIMIT` and `count(*)` keep their search** and read the remembered issues beside it. *Rejected:* listing everything while ids are remembered: after one `INSERT`, every `LIMIT 10` would read the whole project.
- **`jira_query` with a condition or `ORDER BY` sends the newest 50 as `reconcileIssues`**, on every page (J-17, J-19). Older changes can be missing or out of place until the search has caught up.
  Without both it means all issues, and is read as the table is. *Rejected:* adding ids and dropping the order, and one search per 50 ids.
- **`jira_approximate_count` counts the ids of a search while ids are remembered**, as the estimate takes no `reconcileIssues`: a request per 5000 issues instead of one. With more than 50 it can be behind.
- **In `changelog` a remembered issue is fetched before its changes are asked for**, as for one that a filter names: what `changelog/bulkfetch` does with an issue that is gone is not known (J-79).
- **A remembered key** (`jira_request` knows only the path) is looked up with `issue/bulkfetch` at the start of each scan that needs it, 100 at a time.
- **Nobody else pays:** with nothing remembered the requests are those from before. A scan by id or key, and one that no row can match, do not ask what is remembered.
- **For the report of what did not come** the added ids are asked ids: a remembered issue that was deleted is in it.
- *Not known:* that a real site reconciles an issue that its search has never listed, and sorts it by its present values. The mock does both.

## A changing `jira_request` is sent once (package 13 of the writes)

- **It uses `SiteWriter`,** as a COMMIT does: a connection of its own, 180 s for the answer, and no second send after a lost one. It sends at once, outside the transaction.
- **The function cannot be serialized.** DuckDB copies plans that way (a CTE used twice was sent twice) and merges two identical calls that way. Now each call written is sent once per execution, and such a CTE stays materialized.
  *Rejected:* a guard by the text of the call, which would drop the second of two comments that the user wrote.
- **A scan that is started again is answered from the first,** by the number of the query (a recursive CTE sent 4 times before).
- **What is open is said, and then no advice to try again:** "the site is not available, try again later" beside "look before you run it again" would contradict itself.
- **On a site that cannot be attached for writing yet, no ATTACH is offered:** it would end in the next error. The texts stay those of before. (Over since commit a46acae: every site can be attached for writing.)

## DuckLake, cancelling and the guide of `jira_sync` (packages S10 to S12)

- **A signal and a closed sandbox are tested through a stock CLI** (`mock/e2e/test_sync.py`): DuckDB's test runner can send
  neither.
- **Two mirrors at once in one DuckLake need two processes**, as one CLI runs one statement at a time. A DuckLake whose
  catalog is a DuckDB file takes one process only, so `scripts/stock_ducklake.sh` uses a SQLite catalog. It also checks
  that the pairs overlapped, as two runs one after the other would show nothing.
- **The extensions are copied** from the ones that this machine has installed; only CI, which has none, downloads them.
- **The guide is tested in two parts.** Its examples run as a page like all others. Its messages that need something to
  happen in Jira, the consents that they name and the nightly script, run twice, are in `scripts/test_mirror_guide.py`,
  as a page only reads from the mock.
- **The guard of the real site allows no edit or deletion of a comment or worklog and no removal of a link.** The contract
  tests of J-72 and of that half of J-73 therefore run on the mock alone; on a site they were measured by hand. Allowing
  these requests for records of the run would be a change to the guard that somebody has to agree to.

## The state of a mirror is data (security review, 2026-12-25)

- **A type in `_jira.sync_state` is read by DuckDB's own parser and written in its words** before it becomes part of an `ALTER TABLE`. Whoever may write into a shared lake could
  else run statements in the session of whoever mirrors. What is no type makes the state unreadable, which is an error.
- **A conflict is told by its text, but never in our own refusals or in an error about the catalog**: a table can be named `conflicts`.
- **A claim is given back if the thread for the signs of life cannot start**; else the target would be blocked for 3 hours.
- **`lock_configuration = true` stops `jira_sync` before the first request.** A run copies the session's settings to a connection of its own, and DuckDB takes that for a change.

## Contract suite on a real site

- `guard.py` checks every request before it is sent: reads and writes only in the test project, changes only to issues of
  the run, no endpoint for users, rights or settings.
- The first step creates one issue and deletes it. If that fails, the run ends there. An earlier probe created issues
  before it had shown that it could delete them, and they had to be removed by an administrator.
- A state counts as visible only after it held for 5 seconds, because searches can step back (J-34).
- Observations hold only booleans, numbers and formats, never content.

## Release (package 4D)

- **Publishing is for tags `v*` only.** The sibling ServiceNow publishes every push to `main` under the old version number,
  so a published version changes under its users. Here a push to `main` neither publishes nor runs the distribution
  pipeline.
- **One literal names the version** (`JIRA_VERSION`): `jira_version()`, the footer of the built file
  (`extension_config.cmake` reads it) and the telemetry. A git description in the footer named a commit hash before the
  first tag, and `v…` after it.
- **The AWS role is a repository variable**, not written in the workflow: the repository is public. The binaries are not
  signed, so no secret reaches any job.
- **The deploy matrix is written out** (the four platforms of the smoke test) instead of being made from
  extension-ci-tools' matrix: what is published is what was loaded.
- **GitHub's own runners**, which cost a public repository nothing.
- **No wasm** (datazoo-http has no Emscripten build) and **no MinGW** (vcpkg's OpenSSL port is fragile there).

## Claude Code plugin

| Decision | Reason |
|---|---|
| The plugin (`plugins/jira`) holds skills only: no hooks, MCP servers or scripts. | A plugin runs on users' machines with their API token at hand; text is all an assistant needs to write correct SQL. |
| The skills are checked by `make test_skills`: names against the build, a Rules block, a deny-list, and their SQL against the mock; quoted refusals run as `-- refused: <text>` blocks. | A wrong name in a skill becomes wrong SQL on a user's machine. |
| The skills describe writing as it is with a real site attached writable, which is open since commit a46acae. The marketplace serves the default branch, so `main` shows them as soon as they are merged. | One text for one state; a second version for the closed state would be thrown away. |
| No counterpart of `servicenow-platform`. | `jira_query` and `jira_request` are covered by jira-query and jira-write. |
