# Design: the tables `statuses` and `links`

Status: designed 2026-12-24. Slice A (`statuses`) is built and mock-verified, J-64 is measured on a team-managed project (hidden and company-managed ones are open); `links` (slice B) is built; J-66, J-67 and J-69 are measured, J-65 and J-71 are open. Facts marked J-x are in [assumptions.md](../assumptions.md); J-64 to J-71 are new and
listed in [§8](#8-assumptions-and-live-checks). *(doc)* is from Atlassian's public documents, read on 2026-12-24, and not measured.
No Jira site was contacted for this design. It follows [duckdb-layer.md](duckdb-layer.md) and says only what is new.

## 1. In short

- `statuses`: one row per status of the site, from one request. `project_id` and `project_key` tell the own statuses of team-managed
  projects apart; both are NULL for a status that does not belong to one project.
- `links`: one row per link **and end**, so a link between two issues you can see is there twice, once from each side, each with its
  own wording ("blocks", "is blocked by"). It joins to `issues` like `comments` does.
- Links come from the field `issuelinks` of `issue/bulkfetch`. No request per issue and none per link.
- Both work on DuckDB 2.0.1 and 1.5.6 from one source tree, read-only, on Jira Cloud. Data Center stays with slice 9.

What it replaces: `examples/support-to-development/01_copy.sql` unpacks `issue_links` as JSON and asks `jira_request` for the statuses.

## 2. The tables in SQL

### `statuses`

| Column | Type | From `GET /rest/api/3/status` |
|---|---|---|
| `id` | `VARCHAR` | `id`; the key of the table |
| `name` | `VARCHAR` | `name`, in the user's language |
| `category` | `VARCHAR` | `statusCategory.key`: `new`, `indeterminate`, `done` or `undefined`, as in `issues.status.category` |
| `description` | `VARCHAR` | `description` |
| `project_id` | `VARCHAR` | `scope.project.id`; NULL: the status is not bound to a project |
| `project_key` | `VARCHAR` | the key of that project, from the list of projects; NULL also if the login does not see the project |

```sql
-- which category did an issue enter? Also right for statuses that no issue has today
SELECT c.issue_key, c.created, s.category
FROM j.changelog c LEFT JOIN j.statuses s ON s.id = c.to_id
WHERE c.field_id = 'status';

-- the statuses that no issue uses
SELECT s.project_key, s.name FROM j.statuses s ANTI JOIN j.issues i ON i.status.id = s.id;
```

- **Join by id, never by name.** The same name can occur with several ids, as team-managed projects can make their own "To Do" besides
  using shared ones. `GROUP BY name` adds them up, which is
  often wanted; `GROUP BY id` does not. The guide says both.
- **Two project columns.** `versions` has only `project_key`. Here NULL has a meaning ("not bound to one project"), so a project whose key is unknown must
  not look like it: then `project_id` is set and `project_key` is NULL. *Rejected:* `project_key` alone, for that reason;
  `project_id` alone, as every other table is read by key.
- **One row per status, not per project and status.** With a row for each project that uses it, the join above would multiply
  issues. *Rejected.* Which company-managed project uses which status for which issue type is another question with another key
  (`project/<id>/statuses`, one request per project); it can become a table of its own and is open question 4.
- **`category` is flat text**, not a struct: the row is the status, and `s.category = i.status.category` compares directly. The words on
  Jira's screen are refused as in `issues` (§6), because `category <> 'Done'` would silently keep the closed ones.
- Left out: icon, category colour and name. The name is translated; the key is not.

### `links`

| Column | Type | From the issue |
|---|---|---|
| `id` | `VARCHAR` | the link's `id`, the same in both rows |
| `issue_id`, `issue_key`, `project_key` | `VARCHAR` | the issue that shows the link, as in `comments` |
| `type` | `STRUCT(id VARCHAR, "name" VARCHAR)` | `type.id`, `type.name`: "Blocks" |
| `direction` | `VARCHAR` | `outward` or `inward`, by which of `outwardIssue` and `inwardIssue` is there |
| `relation` | `VARCHAR` | `type.outward` or `type.inward`, by the direction: "blocks", "is blocked by" |
| `linked_issue_id`, `linked_issue_key` | `VARCHAR` | the other end |

The key is (`id`, `direction`). A row reads from left to right: `DEV-4` `blocks` `DEV-6`, and `DEV-6` `is blocked by` `DEV-4` (J-53).

```sql
-- open issues that wait for an open one
SELECT i.key, i.summary, b.key AS blocker, b.status.name
FROM j.issues i
JOIN j.links l ON l.issue_id = i.id
JOIN j.issues b ON b.id = l.linked_issue_id
WHERE l.type.name = 'Blocks' AND l.direction = 'inward'
  AND i.status.category <> 'done' AND b.status.category <> 'done';

-- one row per link, whichever end you see
SELECT DISTINCT id, type.name AS type,
       CASE direction WHEN 'outward' THEN issue_key ELSE linked_issue_key END AS source,
       CASE direction WHEN 'outward' THEN linked_issue_key ELSE issue_key END AS target
FROM j.links WHERE direction IS NOT NULL;
```

**Why two rows.** One row (`source`, `type`, `target`) is nicer to count, but it cannot be filtered honestly. `source_key = 'HR-1'` would have
to be sent as "read issue HR-1". If the login does not see HR-1, or it is outside `PROJECTS`, nothing is read, although the link is
visible from its other end: rows lost without an error. With a row per end, a filter on `issue_key` asks for exactly the issue the row comes from.
"All links of SUP-7" is also one condition instead of an `OR` over two columns. The price is that `count(*)` counts most links
twice; the guide says so beside the recipe above. *Rejected:* `WHERE direction = 'outward'` as the recipe, as it loses links whose source is not visible.

**The name.** `links`, like `comments` and `changelog`: the tables do not repeat "issue". `issues.issue_links` stays as it is, the raw JSON
column; a table of the same name would make `SELECT issue_links` mean two things in a join. Web links (`remotelink`) are not in it; they need a
request per issue.

**Sub-tasks and parents do not belong here.** `issues.parent` has them, for sub-tasks and for the children of an epic, with one
parent per issue, and a join on `parent.id` is shorter. They have no link id and no type, and Jira does not count them as links *(doc)*.
As rows here, "all links" would mix a hierarchy with relations.

**Links to issues that the login cannot see.**

| What Jira sends (J-65, open) | Row |
|---|---|
| no entry | none. Nobody but Jira knows that it is missing; the guide says so, as for hidden issues |
| an entry without `inwardIssue` and `outwardIssue` | a row with `direction`, `relation`, `linked_issue_id` and `linked_issue_key` NULL: there is a link, to something unknown |
| the entry as usual | a normal row; the join to `issues` finds nothing, a `LEFT JOIN` shows it |

A user's report says Jira leaves them out; that is no proof.

**`PROJECTS`** binds the issue that shows the link. The other end can be outside: its id and key are shown, as in `issues.issue_links` and
`changelog.to_id` today. Dropping the row would hide that an issue is blocked. For that reason too the linked issue's summary, status and
type, which Jira sends along, are no columns: they would be content from outside `PROJECTS`. They stay in the JSON column.

## 3. Requests

### What Atlassian documents

Read in Atlassian's OpenAPI document of Cloud (v3) and of Data Center 10.7 (v2).

| Endpoint | Cloud *(doc)* | Used |
|---|---|---|
| `GET /status` | "all statuses associated with active workflows", a plain list; needs only Browse projects; `scope` is in the schema, but not in the example | **`statuses`** |
| `GET /statuses/search` | pages, with scope and `projectId`; needs Administer projects or Jira, scope `manage:jira-configuration` | no: most logins would get an error |
| `GET /project/<id>/statuses` | per issue type; Browse projects | only if J-64 fails |
| `POST /issue/bulkfetch` with `issuelinks` | up to 100 issues, or 1000 if no field "returns multiple values (for example comment, worklog, or attachment)" | **`links`** |
| `POST /search/jql` with `issuelinks` | at most 100 issues a page with any field besides `id` (J-2) | no, see below |
| `GET /issueLink/<id>`, `GET /issueLinkType` | one link; the types. No endpoint lists the links of a site | no |

Both used endpoints need the OAuth scope `read:jira-work`, which the other tables need already.

**Doubt about `/status`.** Forum posts of 2019 say that it leaves out team-managed projects; a later one says that it returns them, and that
`/statuses/search` does not. So J-64 is checked on a site **before** the table is released. If it fails, `statuses` reads
`project/<id>/statuses` for each project besides, and drops repeated ids; the columns stay.

**Data Center.** `GET /rest/api/2/status` is a plain list too ("visible to the user") without `scope`, as there are no team-managed
projects: both project columns are NULL. `/status/page` is experimental and not needed. There is no `bulkfetch`; the links come with
the pages of `/search`, as every field does (slice 9). That `issuelinks` has the same shape there is assumed.
Nothing in the columns depends on Cloud.

### Can the links come with the search page?

They can: `search/jql` takes `issuelinks` as a field. It does not save anything. The search that a scan makes anyway asks for ids alone, 5000 a
page; with a field a page has 100 issues, and pages follow each other by token, one at a time. For 10,000 issues:

| | Requests | One after another |
|---|---|---|
| search with `issuelinks` | 100 | 100 |
| ids, then `bulkfetch` of 100 | 2 or 3 + 100 | 2 or 3, then 4 at a time |
| ids, then `bulkfetch` of up to 1000 (not possible, J-66) | 2 or 3 + 10 or more | the same |

So `links` uses the scan of `comments`: `ReadBlocks`, `IssueListing`, `IssueFetch`. A single request for a small site is part of slice 8 for all
tables. *Rejected:* sharing the pages of a scan of `issues` in the same query. DuckDB runs the two scans separately, and a cache would
show rows of different age.

- **Blocks of 100:** Jira refuses more for `issuelinks` (J-66, measured 2026-12-25). `SELECT issue_links FROM j.issues` on more than
  100 issues failed for the same reason and is corrected with this slice.
- **Fields asked for:** `project` and `issuelinks`, whatever columns are read. Jira cannot send a part of a field.
- **`statuses`:** one request; if `project_key` is read, also the list of projects, archived ones included (100 a page, and an empty page
  at the end). It is read first. A project created in between has `project_id` and no key.
- **Memory:** the answer of one block per stream, at most 64 MB, halved if it is larger, as for `issues`. A link names the other issue with summary, status, priority and
  type, roughly 2 kB (estimated). Jira allows 2000 links per issue *(doc)*, so even such an issue fits.
  No set of link ids is kept, as nothing has to be removed. `statuses` holds one list in memory.

## 4. Filters and projection

No filter is `EXACT`; DuckDB checks all of them again.

| Filter on `links` | Sent |
|---|---|
| `issue_id`, `issue_key` with `=`, `IN` | these issues are fetched directly, without a search |
| `project_key` with `=`, `IN` | `project IN (<ids>)` |
| `linked_issue_id`, `linked_issue_key` | no: every issue is read |
| `type`, `direction`, `relation`, `id` | no |

- **`linked_issue_key = 'DEV-6'`** has the same links as `issue_key = 'DEV-6'` read from the other side, but only if the login sees DEV-6 and `PROJECTS` has it.
  The scan cannot know that, so it does not turn the filter around. The guide's table "Reading less" tells the user to.
- **`type.name = 'Blocks'`** could become `workItemLinkType = "Blocks"` (`issueLinkType` before). It would save the most. It is
  not sent: Atlassian says it searches name, inward and outward text at once, and a bug report says that it can fail on sites with many links. Whether it finds *every* issue is not
  measured (J-70). `IS NOT EMPTY` is documented as not supported, so "issues with any link" cannot be asked for.
- **A join is not sent**, as for `comments`: the recipe with `getvariable('ids')` applies, `issue_id IN getvariable('ids')`.
- `EXPLAIN` shows `JQL`, `Reads` (`ids from the search, then links: a request per 100 issues`) and `Checked by DuckDB Alone`, as for `comments`.
- `SET jira_pushdown = false` reads every issue.
- A link added seconds ago is not missed by these filters if the issue is named; with `project_key` or none, only a *new issue* can still be missing (J-34).

`statuses` sends no filter: everything is one request. `project_key` in the `SELECT` or `WHERE` costs the list of projects, nothing else does.

With `PROJECTS`, `statuses` shows the statuses of these projects and all shared ones. Jira does not say here which projects use a shared
status, so some may belong to workflows outside. Leaving them out would break the join with `issues`. The guide says so.

## 5. What can go wrong

Everything here is what the shared code does already; tests show it for the new tables.

| | `statuses` (`ListSpec`, `whole`) | `links` (`IssueFetch` in a `PagedScan`) |
|---|---|---|
| `enable_external_access = false` | nothing is sent, also from a catalog attached before | the same |
| Ctrl-C | ends a running request and a pause; the list of projects goes through `Site::Ask`, which can be cancelled | the same |
| login stops working | proven for the answer before a row is shown | per block |
| 429, 5xx, a lost answer | the library's policy; reads are repeated | the same; a heavy block is halved |
| issue deleted, or moved out of `PROJECTS`, during the scan | – | no rows, no error |
| `issueErrors` | – | asked again three times, then an error |
| prepared statement, changed secret | `PresentSite` | the same |

New for `links`:

- **Not a snapshot.** The two ends are read at different times, so a link made or removed meanwhile can be there from one end only.
- **`issuelinks` is missing or null in one issue:** no rows. `issues.issue_links` is NULL there, so it can be looked for. Seen so far is
  only an empty list for "no links" (J-53). *Rejected:* an error, which would make the table unreadable because one project hides the field.
  For comments the issue's own list decides; for links there is none to ask.
- **The site has no field `issuelinks`** in `/field`: an error (§6), not an empty table. Linking is switched off, or the login cannot see it.
- **More links than Jira sends.** Comments come with a `total`, links do not. If Jira cut the list, nobody could tell. So J-67 is measured before the
  release.
- An entry that is not understood is an error if a row could be lost, and a NULL in `jira_conversion_failures()` if only a value does not fit.

## 6. Error texts

DuckDB adds its prefix. `<...>` is filled in.

| Mistake | Text |
|---|---|
| the category as on the screen | `statuses.category is 'new', 'indeterminate' or 'done', not 'Done'. Write category <> 'done'` |
| no linking on the site | `links: this Jira site has no field 'issuelinks'. Issue linking is switched off, or this login may not see it` |
| `issuelinks` is no list | `Jira's links of issue 10042 came without a list, so some could be missing` |
| an entry without an id | `Jira's links of issue 10042 came with one that has no usable id` |
| the same id and direction twice | `Jira's links of issue 10042 came with 10301 twice, so another could be missing` |
| both ends named | `Jira's link 10301 of issue 10042 names both an inward and an outward issue, so its direction is not known` |
| an end without id or key | `Jira's link 10301 of issue 10042 names an issue without a usable id or key` |
| external access is off | `Permission Error: Jira cannot be reached: enable_external_access is false in this session` (as today) |
| an issue that cannot be delivered | as today: `Jira could not deliver issue 10001, although asked several times: ...` |
| writing | as today: `'j' is attached read-only: ...` |

`type.name` and `type = 'Blocks'` follow the table "You wrote / DuckDB says / Write": `type = 'Blocks'` is DuckDB's cast error.
For the first row `FindMistake` gets the full name of the column from its caller, instead of writing `issues.` itself.

## 7. Implementation slices

One after the other; A and B share only the registration and could swap. Each: story red, then the smaller tests, both DuckDB lines, stock CLI,
sanitizers. New `.cpp` files are found by CMake.

### Slice A: `statuses`

| File | Change |
|---|---|
| `test/sql/stories/flow_analyst.test` | first red: time per category, joined by `to_id` |
| `test/sql/stories/first_five_minutes.test`, `test/sql/mock/lists.test`, `metadata.test` | `SHOW TABLES` has the new table |
| `test/sql/mock/statuses.test` | new |
| `mock/mock_jira/store.py`, `render.py`, `changes.py` | a status can have a description and a project (`scope`); `add_status` takes `project` and `description`. The seed keeps its three statuses |
| `mock/mock_jira/metadata.py` | `GET /project/<key>/statuses`; `/status` leaves out projects the login cannot see |
| `mock/tests/test_lists.py` | the shape, the same name in two projects |
| `src/include/jira_list_scan.hpp`, `src/ext/jira_list_scan.cpp` | members at any depth (`scope.project.id`); a column kind whose value is looked up by another member, in a map that is read before the scan and only if the column is read; the check of a category column |
| `src/ext/jira_status_table.cpp` | new: the `ListTable`, `keep` for `PROJECTS` |
| `src/include/jira_register.hpp`, `src/ext/jira_extension.cpp` | `AddStatusTable` |
| `src/include/jira_filter.hpp`, `src/pure/jira_filter.cpp`, `test/cpp/test_filter.cpp`, `src/ext/jira_issue_scan.cpp` | `FindMistake` takes the full column name |
| `mock/contract/test_measured_contract.py` | J-64, J-68 |

### Slice B: `links`

| File | Change |
|---|---|
| `test/sql/stories/blocked_work.test` | new, first red |
| the three files with `SHOW TABLES` | as in A |
| `test/sql/mock/links.test` | new |
| `test/duckdb/test_scan.cpp` | `links` in the test that puts every fault at every request |
| `mock/mock_jira/changes.py`, `control.py`, `render.py`, `issues.py` | change verbs `add_link` and `delete_link`; a setting for hidden ends (left out by default, bare, shown); a setting that counts `issuelinks` as a field with multiple values |
| `mock/tests/test_search.py`, `test_support_data.py` | the shape for each setting |
| `src/include/jira_links.hpp`, `src/pure/jira_links.cpp`, `test/cpp/test_links.cpp` | new: reads the links of one issue, without DuckDB; all errors of §6 about answers |
| `src/ext/jira_link_table.cpp` | new, after `jira_comment_tables.cpp` without own lists and second look: a field comes whole, and with its project |
| `src/include/jira_register.hpp`, `src/ext/jira_extension.cpp` | `AddLinkTable` |
| `mock/contract/test_links_contract.py`, `mock/contract/observed/cloud.json` | J-65 to J-67, J-69 |

If the class for a block turns out equal to that of `comments` in more than its outline, the common part moves to `jira_issue_fetch`; not before.

### Slice C: guides and example

`docs/tables.md` (both tables, the recipe for one row per link, hidden ends), `docs/filters.md` (one row in "Reading less"), `docs/history.md` (category by
`to_id`), `docs/errors.md`, `docs/assumptions.md`, `docs/decisions.md`, `docs/architecture.md`, `docs/design/duckdb-layer.md` (§1, §2, §16),
`README.md`, `examples/support-to-development/01_copy.sql` and its `README.md`. The checks of `scripts/run_readme.py` and
`scripts/check_example.py` run on them.

## 8. Assumptions and live checks

To be added to `assumptions.md` with the slice that needs them. "Now" can be done with the present test project, login and `guard.py`, which
already allows `/status`, `/project/<key>/statuses`, `bulkfetch` and links between issues of the run.

| ID | Assumption | Check | Possible |
|---|---|---|---|
| J-64 | `/status` holds the statuses of team-managed projects, each with `scope.project.id`; shared ones have no such member. Those of a project that the login cannot see are left out (needs a second user) | every status of `/project/<key>/statuses` of the (team-managed) test project is in `/status` with that project's id. Measured 2026-12-25: all are there, but a team-managed project also uses statuses without a scope | now |
| J-65 | A link whose other end the login cannot see is left out | a link into a hidden project | second user |
| J-66 | `bulkfetch` takes `issuelinks` for more than 100 issues | 101 ids, repeated ones count (J-24) | now |
| J-67 | An issue brings all its links, in `bulkfetch` and in a search | one issue linked to 60 others | now; 2 bulk creates (16 to 23 s each for 50 issues) and 60 requests for the links |
| J-68 | Every status that an issue shows, and each `to_id` of its history, is in `/status`. A deleted status is not | issues and history of the run | now, but for a deleted one |
| J-69 | An issue cannot be linked to itself; the same two issues can have two links of different type | try both | now |
| J-70 | `workItemLinkType = "<name>"` finds every issue with such a link, on either end | against the values, with several types | now; only needed to send it |
| J-71 | With linking switched off, `issuelinks` is missing in `/field` | – | administrator |

J-64 and J-67 decide about rows that are missing without an error: both are measured. J-66 failed: 100 issues are the limit.
The proxy removes links to issues of other projects from every answer, so stories on the real site see only links inside the test
project; it makes one between two open issues for them.

## 9. Tests

From the outside in. The story `blocked_work.test` is a lead who plans the week, and holds on any site: it compares the same question
asked in two ways.

1. `ATTACH`, `SHOW TABLES`, `DESCRIBE j.links`.
2. Which open issues wait for an open one? Joined as in §2, and once more from the blocker's side: the same pairs.
3. The wording: `relation` differs by `direction` for "Blocks", and each `outward` row whose other end is in the project has its `inward` twin.
4. One row per link, with the recipe; compared with `count(DISTINCT id)`.
5. A copy into a local table, and `jira_conversion_failures()` is empty.

`links.test` and `statuses.test`, against the mock:

- every row equals the raw JSON of `jira_request`, value by value, in both directions of `EXCEPT ALL`; `count(*)`; a column twice; no column;
- the numbers and bodies of requests for 0, 1, 81 and more than 100 issues, for each filter of §4, on both lines (1.5 plans a variable's list as `contains`), with
  pushdown off, prepared, and in `EXPLAIN`;
- `linked_issue_key = ...` gives the same rows with and without pushdown, also when that issue is hidden or outside `PROJECTS`;
- `PROJECTS`: other end outside, issue moved out between listing and fetching; for `statuses` own, foreign and shared ones, a renamed, archived and invisible project;
- the same status name in two team-managed projects: two rows, and the join with `issues` does not multiply;
- hidden ends in each of the three ways; no `issuelinks` in one issue; none in `/field`;
- a link added or removed between two requests; `issueErrors`; an answer too large; the token revoked in the middle; `LIMIT 1`;
- every text of §6 in full; `enable_external_access = false`; a write.

Unit tests (`test/cpp`): each shape of a link, wrong types, a random list written and read back (`[property]`). `test/duckdb`: interrupting a scan, and every
fault at every request with 1, 4 and 16 streams.

## 10. Open questions for the user

1. **Two rows per link, one from each end?** Recommended (§2).
2. **The name `links`?** Recommended; the other candidate is `issue_links`, the name of the JSON column.
3. **May the checks marked "now" run on the test project?** They create about 65 issues and delete them. J-65 needs a second user with
   fewer rights, who is still to be set up.
4. **Is "which statuses can an issue type have in a project" wanted as a table too?** Recommended: later, when somebody asks; `jira_request` has it.
