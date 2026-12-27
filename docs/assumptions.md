# API assumptions J-1 … J-203: what has been checked

What the extension and the mock take for granted about Jira Cloud. Each one has an id; tests carry it as
`@pytest.mark.assumption("J-x")`. The contract suite (`mock/contract`) runs the same tests against the mock
(`make mock_contract`) and against a real site (`make cloud_contract`).

Two projects of one Jira Cloud site (English user, time zone Europe/Berlin) were used; that is not proof for other sites.

- **Tested (team)**: the contract suite passes on a team-managed project (2026-12-23). Its issue types are Epic, Story,
  Task, Bug, Feature and Subtask.
- **Measured (team)**: the measurements of §13 of `design/duckdb-layer.md` (2026-12-23), through the guarded proxy, on 276
  issues of the run's own in the same project; all deleted afterwards. The contract tests of `test_measured_contract.py`
  passed there through the proxy.
- **Probed (company)**: seen by hand in a company-managed Scrum project (2026-12-22), which is gone. The suite never passed
  there: nobody could delete issues in it.
- **Not checked**: from Atlassian's OpenAPI document, or assumed.

`mock/contract/observed/cloud.json` holds what the site did in the last complete run. Every mock run is compared with it,
except for the entries `env.*`, which are measurements and change from run to run.

## What the site changed

| Finding | Consequence |
|---|---|
| A wrong Basic token is no error in a search: 200 and no issues. Only `/myself` (401) and the header `X-Seraph-LoginReason: AUTHENTICATED_FAILED` tell. | Without a check of the login, a wrong token looks like an empty Jira. |
| JQL that Jira cannot resolve (unknown field or value, unsupported operator, bad date) is 200 and no issues, without a warning. | A user's own JQL has to be checked with `/jql/parse?validation=strict`. |
| A malformed number empties the whole result, even in one part of an `OR`. | Numbers are written by the extension only. |
| `id >= x` compares the numbers in the keys, not the ids, and needs an existing issue `x`. Issues created at the same time can have ids and keys in opposite order. | Id ranges cannot split a scan at round numbers, and a filter on a range of ids must not be sent. |
| **Filters lag behind values.** In two runs of 5 edits, the first search after an edit returned the new value 10 times of 10, but its filter used it once. A deleted issue can also come back for a moment. | A pushed filter can miss an issue that was changed seconds ago, and return one that no longer matches. No filter on a value that can change is ever `EXACT`. |
| `ORDER BY created` without a direction is newest first. | Always write `ASC` or `DESC`. |
| `issue/bulkfetch` answers 400 with a bare JSON list of messages. | The error reader knows both shapes. |
| Seconds in a time are ignored and 30 February is accepted, though `/jql/parse` calls both errors. | Times are written in whole minutes. |
| Any field besides `id` limits a page to 100 issues. | Page size and progress must come from the answer, not from the request. |
| `issue/bulkfetch` and a search bring only the **newest 20 comments** (`startAt` = total - 20) and the **oldest 20 worklogs** of an issue. | Every issue with `total` > 20 of either needs its own requests; `/comment` pages have 100, `/worklog` 5000. |
| Once, after a burst of edits and deletes, the index stayed behind for more than 2 minutes (healed within 6): 4 relabeled issues were not found by the new label, 3 deleted ones were still listed (with `fields=id`, not with other fields). `reconcileIssues` showed the new state at once. | No bound of the lag can be assumed. A count taken from listed ids can be too high; only what `bulkfetch` brings exists. |
| Creating 50 issues in one request took 16 to 23 seconds. | Timeouts for writes must be much longer than for reads. |
| The bulk changelog has times in milliseconds, newest first and without null members; the one per issue has ISO texts, oldest first, with nulls. | Two readers. |

## All assumptions

| ID | Assumption | Real site | Tests |
|---|---|---|---|
| J-1 | A search page has `issues`, `isLast` and, unless last, `nextPageToken`; no total. Without `fields` only ids. | Tested (team), probed (company) | `test_shape_of_a_page` |
| J-2 | `maxResults` 1 to 5000; at most 100 issues per page with any field besides `id`. Without it 50. | Tested (team), probed (company). 250 bare ids came in one page (measured); 5001 is 400; a page of more ids is **not checked** | `test_page_sizes` |
| J-3 | A page token can be used again, belongs to its JQL, and works with another page size and other `fields` (M-1): a token from ids goes on with whole issues and back. | Tested (team), probed (company); other `fields`: measured; how long it lives is **not checked** | `test_tokens`, `test_a_token_goes_on_with_other_fields…` |
| J-4 | `id` and `key` ranges compare the number in the key and split without gaps or overlap if the bound is an existing issue. `ORDER BY id` is the order of the keys; without `ORDER BY` it is reversed. | Tested (team). Company: probed only where ids and keys had the same order | `test_id_ranges_follow…` |
| J-5 | `created` and `updated` compare with whole minutes in the user's time zone and split without gaps or overlap; one minute with 102 issues was split further by `id`. | Tested (team), probed (company) for `created`. Clock changes **not checked** | `test_created_ranges`, `test_a_scan_split…` |
| J-6 | A condition that cannot be resolved finds nothing, silently; `/jql/parse` reports it. **Not** reported: an account id that nobody has (`assignee`, `reporter`, `creator`), a label, a team id, and an unknown issue next to a known one in `parent IN` or `id IN`. Unknown names of status, type, priority, resolution, component, version, sprint, option, and an unknown single parent, key or id are reported. `IN` with one unknown and one known status finds the known one. | Tested (team), probed (company) for the first sentence; the rest measured (M-23), components and versions only as unknown values (the project has none) | `test_a_condition_that_cannot_be_resolved…`, `test_what_jql_parse_does_not_complain_about` |
| J-7 | In an `OR` such a condition is just false; a malformed number empties everything. | Tested (team), probed (company) | `test_a_wrong_part_of_an_or` |
| J-8 | Names, labels and keys ignore case, not accents. `!=`, `NOT IN` and `NOT` leave out empty values. | Tested (team), probed (company) | `test_names_ignore_case`, `test_empty_values` |
| J-9 | Every label can be written as a quoted text with JQL escapes. | Tested (team), probed (company) | `test_labels_with_every_escape` |
| J-10 | `~` finds words by their stem, not parts of words; a quoted phrase finds only the words as written. | Tested (team). Wildcards and other languages **not checked** | `test_the_text_search_is_fuzzy` |
| J-11 | The old `/search` answers 410. | Tested (team), probed (company) | `test_the_old_search_is_gone` |
| J-12 | JQL syntax errors are 400 with a position. | Tested (team), probed (company); the text for a missing `)` **not checked** | `test_a_syntax_error_is_a_400` |
| J-13 | Wrong logins: Basic as above, made-up Bearer 403. | Tested (team), probed (company); an expired OAuth token **not checked** | `test_a_wrong_token_finds_nothing…` |
| J-14 | `/field` lists all fields; `issuekey`, `parent` and `thumbnail` have no schema. | Tested (team), probed (company) | `test_fields` |
| J-15 | Shapes of boards and sprints (Agile API, not in the OpenAPI document). | Tested (team), probed (company) with one board | `test_boards_and_sprints` |
| J-16 | Numbers and dates compare exactly. | Tested (team), probed (company) with a few values | `test_numbers`, `test_dates` |
| J-17 | At most 50 `reconcileIssues`. | Tested (team), probed (company) | `test_at_most_50_issues…` |
| J-18 | Bulk create: at most 50; valid issues are kept, the others are listed with their position; 400 if all are bad. | Tested (team), probed (company) | `test_bulk_create_keeps…` |
| J-19 | Search lags behind writes; reconciled issues are seen at once. | Tested (team): mostly within 3 seconds; once more than 2 minutes (see J-34). Company: no lag was seen | `test_reconciled_issues…` |
| J-20 | Paging goes on **behind the last issue of the page** (M-11). No unchanged issue is skipped or repeated if, between two pages, issues are created, edited, deleted (also the last of a page or the first of the next), leave the filter or come into it. One that comes in before that place is not seen; new ones at the end are. | Tested (team), probed (company) for creates; the rest measured on 60 issues in pages of 10, `ORDER BY created, key` and `ORDER BY key`, also with a change between all pages and no wait. Sorting by a value that an edit changes, equal `created` times and moves to another project are **not checked** | `test_paging_while…`, `test_a_page_token_continues_behind…` |
| J-21 | ADF comes back as sent, but an empty paragraph loses its `content`. | Tested (team), probed (company); the size limit **not checked** | `test_documents_are_stored` |
| J-22 | The two shapes of the changelog. The bulk one counts `maxResults` in changes, not issues: an issue can be split over pages. Pages go by issue id, the changes of an issue newest first; the issues within one page come in **no fixed order** (M-19). | Tested (team), probed (company). Paging: measured on 28 changes of 2 issues. A transition listed `resolution` before `status` (team); no order is relied on | `test_transition_and_changelog`, `test_pages_of_the_bulk_changelog…` |
| J-23 | A transition answers 204; "Done" sets a resolution. | Tested (team), probed (company); depends on the workflow | `test_transition_and_changelog` |
| J-24 | `issue/bulkfetch` leaves out missing issues silently. 100 issues, or 1000 if only simple fields are named (at most 100 of them, by the OpenAPI document); `*all`, `*navigable`, `-field`, a field of J-66, no fields and `expand=changelog` keep the limit at 100. Repeated ids count. | Tested (team). The omission also probed (company) | `test_bulk_fetch`, `test_bulk_fetch_limits` |
| J-25 | A field that cannot be set hides all other errors of the request. | Tested (team), probed (company) for one field | `test_a_field_that_cannot…` |
| J-26 | 429 with `Retry-After`, `X-RateLimit-*` and `RateLimit-Reason`. | **Not checked**; must not be provoked on a site. Normal answers carry the limit headers | mock only |
| J-27 | Hidden projects and issues are missing in searches and 404 by id. | **Not checked**; needs a second user | mock only |
| J-28 | A query without a condition is 400. | **Not checked** | mock only |
| J-29 | `project IS NOT EMPTY` counts as a condition and finds all issues. | Tested (team) together with a project condition; alone only accepted by `/jql/parse`, because it would read other projects | `test_the_match_all_condition…` |
| J-30 | Id ranges also work across projects. | **Not checked**: the test user may read one project | none |
| J-31 | An issue without a parent has no member `parent`, instead of null. | Tested (team) | `test_fields` |
| J-32 | `ORDER BY` a time without a direction sorts newest first. `ORDER BY created` is exact to the millisecond (M-24). | Tested (team) for `created`; other times assumed. Milliseconds: measured on 215 issues, 157 of one minute, no two equal | `test_times_sort_newest…` |
| J-33 | Seconds in a time are ignored; 30 February is accepted, a day 53 is not; `/jql/parse` refuses all of them. | Tested (team). Company: 30 February found nothing. That it means 2 March, and that other months do the same, is assumed | `test_some_wrong_times…` |
| J-34 | The values in a search are newer than the state its filter uses, and an older state can come back. A search with other `fields` than `id` leaves out an issue that is deleted and still listed. | Tested (team), recorded as `env.*`. The longest lag seen is 2 to 6 minutes, once (measured); a bound is unknown. The omission was seen once, with 3 issues; no contract test | `test_filters_lag…`, mock test `test_a_deleted_issue_that_is_still_listed…` |
| J-35 | `issueErrors` of a bulkfetch names issues that Jira could not deliver now, as `{id, errorMessage}`. They are not gone. | **Not checked** (Atlassian's API document) | `test_issue_errors…` |
| J-36 | A moved issue is found by its old key. Assumed besides: its changelog entries, the new `updated`, dropped versions and components (M-18). | **Not checked** (Atlassian's API document) | `test_a_moved_issue…` |
| J-37 | A renamed field changes its name and its JQL name in `/field`; the id stays. | **Not checked** | `test_scan_faults.py` |
| J-38 | `statusCategory` in JQL takes id, key and name (quoted or not); id 1 is "no category" (M-3). `=`, `!=`, `IN`, `NOT IN` agree with the status of the values. | Tested (team), measured on 214 issues in categories 2, 3 and 4; no status of category 1 exists there | `test_status_category_by_id…`, `test_filters.py` |
| J-39 | `openSprints()` means sprints in state `active`; with `=` it is an error, whose text is invented (M-16). | The error of `=` in `/jql/parse` (the search finds nothing) and that `IN openSprints()`, `futureSprints()`, `closedSprints()` are accepted: measured. What they find is **not checked**: one future sprint, no issue in it | `test_filters.py` |
| J-40 | Names are shown in the user's language; JQL knows only the original ones (M-21). | **Not checked** | `test_filters.py` |
| J-41 | A team-managed board without sprints answers 400, like a kanban board (M-20). | **Not checked**. Seen: a `simple` board with sprints switched on answers 200 with the usual page, one future sprint with `originBoardId` (measured) | `test_lists.py` |
| J-42 | `/users/search` pages by `startAt` alone: a plain list, the last page is followed by an empty one (M-17). `maxResults=0` is the default size, `startAt=-1` is 400. Without the right to browse users it is a 403; the text is invented. | Pages and odd values: measured with 35 users (10 people, 25 apps, 1 of them all inactive). The default size is at least 35; the mock takes 50. The 403 is **not checked** | `test_lists.py` |
| J-43 | In a `bulkfetch` or a search an issue brings the **newest 20 comments** and the **oldest 20 worklogs**, with `startAt`, `maxResults` and `total`. `GET /issue/<id>` brings the newest 100 comments (`maxResults`: how many came) and 20 worklogs. `/comment` has pages of at most 100, `/worklog` of 5000, both oldest first (M-8). | Measured with 120 comments and 25 worklogs, and 21 of each. `maxResults` of a list with fewer than 20 is **not checked** | `test_comments_and_worklogs_inside…`, `test_children.py` |
| J-44 | The bulk changelog takes at most 10 field ids; the error text is invented. | 10 are accepted, 11 are 400 (measured); the text is not recorded | `test_children.py` |
| J-45 | Every answer to a logged-in request has `X-AACCOUNTID`, the account id of `/myself`, also an empty search; with a wrong token or without login it is missing (M-12). | Measured: search, `bulkfetch`, `/field`, `/jql/parse`, `/issue/<id>`, `/myself` (2026-12-25). `/project/search`: seen by `jira_sync` in the story `nightly_mirror`, which would end with an error without it. "Wrong" was a wrong token with an e-mail address that is no user's | `test_every_answer_of_a_login…` |
| J-46 | Everybody an issue shows is in `/users/search`, with the same `displayName` (M-22). | Measured for **one person** only (assignee, reporter and creator of all test issues). Inactive users and customers **not checked** | none |
| J-47 | A new comment, a new worklog, a transition and an edit move `updated`; an edit that stores the same value does not; a child that gets a parent or is edited leaves the parent's `updated` (M-9). | Measured. The new `updated` is exactly the `created` of a comment, and 5 to 9 ms after that of a worklog (8 of each), never before it. That a new parent leaves the parent's `updated` was seen again on 2026-12-25; whether it writes into the parent's history was not read (M-28). Comments and worklogs that are edited or deleted: J-72; links: J-63, J-73. An upload moves it (J-197); whether deleting a file does, and versions and sprints, are **not checked** | `test_what_moves_updated`, `test_an_issue_is_never_older…` |
| J-48 | `PUT /issue/<id>?returnIssue=true` answers 200 with an issue that has only the edited fields (all of them for an empty edit), as they are stored; `returnIssue=false` is 204 (M-7). | Measured | `test_return_issue_answers…` |
| J-49 | `properties` can be set with a create, an edit, a comment and a worklog. A search and `bulkfetch` return those named in `properties`; comments and worklogs only with `expand=properties`, never inside an issue (M-5). A search shows a new issue with its marker after about a second. | Measured (6 creates, 1.1 to 1.2 s) | `test_a_marker_in_the_properties` |
| J-50 | `resolution IS EMPTY` is true exactly where `resolution` is null, also after a transition to Done and back (M-4). | Measured (team); depends on the workflow | `test_status_category_by_id…` |
| J-51 | `/project/search` names a project's `lead` only with `expand=lead`. | **Not checked** (Atlassian's API document) | `test_lists.py` |
| J-52 | A comment that only a group or role may read has `visibility` (`type`, `value`, `identifier`); `updateAuthor` is who edited it last. | **Not checked** (Atlassian's API document) | `test_children.py` |
| J-53 | `subtasks` lists the sub-tasks, `issuelinks` the links with the other end alone (`outwardIssue` or `inwardIssue`), each with `summary`, `status`, `priority` and `issuetype`; an issue without any has an empty list. | Links: measured in one team-managed project, the same in `bulkfetch`; the issue given as `inwardIssue` when a link is made is the source, and shows the other end as `outwardIssue`. **Not checked**: `subtasks`, and what a user who cannot see the other end gets (J-65) | `test_links_contract.py`, `test_search.py` |
| J-54 | `issue/bulkfetch` and `search/jql` leave out `fields` altogether for an issue that has none of the fields asked for, for example `parent` alone for an issue without one. A field that the issue has without a value comes as `null`. | Measured; `GET /issue` was not checked, the mock does the same there | `test_an_issue_without_any_of_the_fields…` |
| J-55 | `/jql/parse` reports a sort field that does not exist: `Not able to sort using field 'nonsense'.` `search/jql` ignores it silently. A text that is only `ORDER BY ...` is understood. | Tested (team) | `test_a_sort_field_that_does_not_exist` |
| J-56 | A number or key in JQL can also mean the *name* of another project: `project IN (10000)` finds a project named `10000` too. For a status the id wins. The scan relies on neither: a name or id that is ambiguous is not sent, or stays checked by DuckDB. | **Not checked** (the mock takes the reading that finds the most) | `test_a_name_that_is_the_id_or_key…` |
| J-57 | `IS EMPTY` is true exactly where the field comes as `null` (labels: as an empty list), `IS NOT EMPTY` everywhere else: resolution, duedate, a number field, assignee, reporter, priority, labels, parent, description, status, issuetype, created. | Measured (team). **Not checked**: users who are inactive or deleted, option fields, other custom fields | `test_empty_means_without_a_value` |
| J-58 | A list in `IN` may have 20 000 values (180 kB of JQL), and all of them count. | Measured (team), on `id` | `test_a_long_list_of_values` |
| J-59 | `/project/search` lists only live projects unless `status` names others; an archived one carries `archived: true`. | Measured: `status=live&status=archived` is accepted, and without `status` the live ones come. **Not checked**: an archived project (the site has none), and a user who is no admin | `test_lists.py` |
| J-60 | A board shows every sprint that was made on it. | **Not checked**. If it does not, `sprints` with a filter on `board_id` misses a sprint that is there without the filter | `boards.test` |
| J-61 | A sprint is set by one number in the Sprint field, though the field reads as a list of sprints; an edit of an issue answers 204. | The number is measured (team-managed project); that a list is refused: J-125 | `test_story_issues_are_put_into_a_sprint…` |
| J-62 | A page token of the bulk changelog goes on behind the last change it brought; it is no position. A new change, or an issue deleted between two pages, moves no other change. `fieldIds` with an unknown id answers 200. | Tested (team), on issues of the run; `fieldIds` probed (team) | `test_a_page_token_of_the_changelog…` |
| J-63 | A new link is in the history of both ends, as `field` `Link` without a field id, the other key in `to` and a phrase in `toString` ("This work item blocks …"). It moves `updated` of both, and stays in the history when the other end is deleted. | Measured in one team-managed project. Removing a link: J-73 | `test_links_contract.py` |
| J-64 | `GET /status` holds the statuses of team-managed projects. A status that belongs to one has `scope.type` `PROJECT` and `scope.project.id`; a team-managed project also uses statuses without a scope. Those of a project that the login cannot see are left out. | Measured (team, 2026-12-25): every status of `/project/<key>/statuses` is in `/status`, with the same scope; of the 4 of the project, 3 have none (one of each category) and 1 has its own. Statuses of other projects are listed with theirs. **Not checked**: a hidden project (needs a second user), a company-managed project | `test_the_statuses_of_the_project_are_in_the_list…`, `test_lists.py`, `statuses.test` |
| J-65 | A link whose other end the login cannot see is left out. | **Not checked**; needs a second user. The mock leaves it out by default and can also answer a bare entry or show it | `test_links.py`, `links.test` |
| J-66 | `issue/bulkfetch` gives `attachment`, `comment`, `issuelinks`, `votes`, `watches` and `worklog` for 100 issues at a time; more are refused with 400. | Measured (team, 2026-12-25) for each of the 57 fields of the site: these six and no other. A field of an app could have the limit too: after a 400 for more than 100 issues the extension asks for fewer | `test_a_bulk_fetch_of_links_takes_100_issues`, `test_blocks.cpp`, `block_limit.test` |
| J-67 | An issue brings all its links, in `bulkfetch` and in a search; Jira cuts the list of none. | Measured (team, 2026-12-25) with 60 links of one issue. More are **not checked** | `test_an_issue_brings_all_its_links` |
| J-68 | Every status that an issue shows, and each `to_id` of its history, is in `/status`. A deleted status is not. | Measured (team, 2026-12-25) on issues of the run. A deleted status is **not checked** | `test_every_status_of_an_issue_and_of_its_history…` |
| J-69 | An issue cannot be linked to itself; the same two issues can have two links of different type. | Measured (team, 2026-12-25) | `test_no_link_to_itself…` |
| J-71 | With issue linking switched off, or not permitted, `issuelinks` is missing in `/field`. | **Not checked**; needs an administrator | `test_links.py`, `links.test` |
| J-72 | Editing and deleting a comment, and editing and deleting a worklog, move `updated` of the issue (M-26). | Measured (team, 2026-12-25), once each. Contract test on the mock only: the guard allows no edit or deletion of a comment or worklog on a site | `test_sync_contract.py` (mock) |
| J-73 | Removing a link moves `updated` of both ends. Deleting the other end does not, and the link is gone (M-27). | Measured (team, 2026-12-25). Removing a link: once by hand, contract test on the mock only, as the guard does not allow it | `test_writes_assumed_contract.py`, `test_sync_contract.py` |
| J-74 | `Date` of an answer before an edit <= the new `updated` <= `Date` of an answer after it (M-29). | Measured (team, 2026-12-25), 8 of 8; `updated` was 0.37 to 1.32 s after the `Date` before. Contract test on the site too | `test_sync_contract.py` |
| J-75 | Right after an issue was deleted, `issue/bulkfetch` leaves it out with an empty `issueErrors`, and a search that names it in `reconcileIssues` leaves it out too, without an error (M-30). | Measured (team, 2026-12-25), 4 of 4. Contract test on the site too | `test_sync_contract.py` |
| J-76 | A search with `reconcileIssues` sees at once that an edited issue does not match any more (M-31). | Measured (team, 2026-12-25): label removed from 10 of 20 issues; exactly the other 10 came, and 11 without `reconcileIssues`. Again with 50 at a time and a query that also names them with `id IN (...)`, as `jira_sync` sends it: exactly the 25 that still matched, and 28 without `reconcileIssues`. Contract test on the site too | `test_sync_contract.py` |
| J-77 | `/project/search` without `action` also lists projects that the user may only administer; `action=browse` lists those whose issues he may see. | **Not checked** (Atlassian's API document); needs a second user (M-32) | `test_sync_support.py`, `test_sync_source.cpp` |
| J-78 | No search finds an archived issue, nor those of an archived project; `archiveddate` tells that an issue is archived. | **Not checked** (assumed); needs an administrator (M-33) | – |
| J-79 | `changelog/bulkfetch` does not say which issues it left out, and an issue's history only grows. | **Not checked**: the answer has no list of errors in Atlassian's API document, and none was seen | – |
| J-140 | A workflow can differ by issue type, offers only the transitions of the present status, and names them as it likes; several can lead to one status. A transition that is not open now is 400. The mock's rules are invented: a Bug in SUP goes To Do, In Progress, Done (`Close` 31 or `Reject` 41), back to To Do from In Progress and from Done. | **Not checked**; the text of the 400 for an existing transition of another status is assumed | `test_workflow.py` |
| J-141 | A transition to a status of the category done has a screen with `resolution`, not required; without a value the resolution is `Done`. `GET transitions?expand=transitions.fields` names the screen's fields with `required`, `schema`, `operations`, and `allowedValues`. A field that is not on the screen is 400. | **Not checked** (M-10): the screen depends on the workflow; the texts are those of an edit | `test_workflow.py` |
| J-142 | A transition can require fields; without one it is 400 with `<name> is required.` under the field id, and nothing changes. In the mock no field is required unless a test says so. | **Not checked** (M-10); the text is invented | `test_workflow.py` |
| J-143 | `GET /mypermissions` needs `permissions`; it answers each asked key with `havePermission`, with `projectKey` for that project. An unknown key is 400, a project that the user cannot see 404, and without a login everything is false. `ADMINISTER_PROJECTS` or `ADMINISTER` is the right that `notifyUsers=false` needs. | **Not checked** (Atlassian's API document); the error texts and the permission ids are invented | `test_permissions.py` |
| J-144 | A write can have happened although its answer is a 5xx, a 408, or a page of HTML from something in between. A 429 says that nothing happened, also the one with `RateLimit-Reason: jira-per-issue-on-write` (20 writes to one issue in 2 seconds, 100 in 30), so it is sent again. | **Not checked**; must not be provoked on a site. The header value and the limits are from Atlassian's documentation, which does not say whether such a write can have happened; the mock can play it | `test_faults.py` |
| J-145 | `issue/bulk` can report a 5xx for one element while the others are made, and that element may have been made too. | **Not checked** | `test_faults.py` |
| J-146 | The created issues of `issue/bulk` need not come in the order in which they were sent (J-120 saw them in order; it is not documented). | **Not checked** | `test_faults.py` |
| J-147 | An edit can be answered as done and have changed nothing. | **Not checked** | `test_faults.py` |
| J-148 | `update` of an edit and of a transition adds, changes and removes comments and worklogs, adds and removes links, and removes attachments, without a question about deleting. With `outwardIssue` the edited issue is the source of a new link. | **Not checked** (Atlassian's API document); the texts of the refusals are invented | `test_update.py` |
| J-149 | In a project that is open to anonymous users, a write with a wrong token or without a login is made all the same: the answer is a 2xx without `X-AACCOUNTID` (with a wrong token also `X-Seraph-LoginReason`), and nobody is its author. | **Not checked**; needs such a project | `test_open_project.py` |

## Measured times (M-2)

250 issues, each with a description of 0.2 to 2.5 kB, one site, through the proxy. The proxy checks the project of a
`bulkfetch` with a request of its own, about 0.31 s for 100 or 250 ids; it is **subtracted** below (from the median). Sizes are
of the JSON that the proxy passed on: uncompressed, without avatar URLs. 7 runs one at a time, 8 two at a time.

| Request | Size | One at a time: median (min to max), seconds | Two at a time: median |
|---|---|---|---|
| search, `maxResults=5000`, 250 ids (no check) | 4 kB | 0.28 (0.26 to 0.30) | 0.27 |
| `bulkfetch` 100, 11 simple fields | 176 kB | 0.26 (0.24 to 0.38) | 0.30 |
| `bulkfetch` 250, the same | 439 kB | 0.44 (0.32 to 0.55) | 0.41 |
| `bulkfetch` 100, with `description` | 343 kB | 0.33 (0.22 to 0.42) | 0.31 |
| `bulkfetch` 250, with `description` | 864 kB | 0.43 (0.34 to 0.55) | 0.45 |
| `bulkfetch` 100, `*all` (52 fields) | 540 kB | 0.37 (0.27 to 0.40) | 0.37 |
| `bulkfetch` 101 or 250, `*all` | – | 400 | – |

Creating 50 issues in one request: median 22.2 s (20.8 to 23.5, 5 requests); two at a time are no slower each.

## Writes

Measured (team, 2026-12-25) on issues of the run, all deleted; **not** in a company-managed project or as a second user. The contract tests are
those of package 15 of [design/writes.md](design/writes.md); "mock" says that the mock has to follow. The numbers begin at 120, as J-72 to J-81 were taken elsewhere.

| Id | Assumption | Status | Tests |
|---|---|---|---|
| J-120 | `issue/bulk` takes `properties` for each issue, and `bulkfetch` returns them. The created issues come in the order in which they were sent, also with a bad one in the middle. | Measured with 3 and with 50. 50 took 17 s, 3 took 1.2 s. The order is not documented |
| J-121 | `GET .../transitions?expand=transitions.fields` gives for each transition `id`, `name`, `to`, `hasScreen`, `isAvailable`, `isConditional`, `isGlobal`, `isInitial`, `isLooped` and `fields`. `bulkfetch` with `expand: ["transitions"]` brings the transitions of many issues, without `fields`. | Measured; every transition had `hasScreen` false and no fields. One **with** a screen, and that the fields are the same for all issues of a project and type, are **not checked** |
| J-122 | A `resolution` sent with a transition that has no screen is a 400 (`Field 'resolution' cannot be set. It is not on the appropriate screen, or unknown.`), and the status stays. The transition alone is 204 and sets `Done`; an edit of `resolution` afterwards is stored. The same transition again, in that status already, is 204 and moves `updated`. | Measured. Whether a company-managed project allows `resolution` in an edit is **not checked** |
| J-123 | Deleting an issue with a sub-task is a 400 that names `deleteSubtasks`. Deleting an epic is 204, and its story stays without a parent. DELETE and PUT of an issue that is gone: 404, `Issue does not exist or you do not have permission to see it.` | Measured |
| J-124 | Every answer to a logged-in write has `X-AACCOUNTID`, also 201, 204 and 404. With a wrong token it is missing, `X-Seraph-LoginReason` is `AUTHENTICATED_FAILED`, and the answer is 404 with the words of J-123, for `issue/bulk` 400 with a list of errors that names the project. | Measured for PUT, comment, worklog, transition, DELETE and `issue/bulk` |
| J-125 | The Sprint field takes null (200) and one number (200, reads back as a list); a list is a 400, `The Sprint (id) must be a number`. | Measured. Whether null leaves closed sprints is **not checked** |
| J-126 | `/mypermissions?projectKey=&permissions=ADMINISTER_PROJECTS,ADMINISTER` answers `permissions.<KEY>.havePermission`. | Measured; both true for the test user. Which of them `notifyUsers=false` needs is from the documentation |
| J-127 | Time per change, one after the other (median): edit with `returnIssue` 0.51 s, comment 0.36 s, transition 0.48 s, DELETE 0.73 s. | Measured, through the proxy |
| J-128 | `notifyUsers=false` without the right to administer the project: refused, ignored, or the edit not made. | **Not checked**; needs a second user. The mock can answer all three (`silent_without_right`): refused is 403 with an invented text, ignored is the default; a new worklog is treated the same. It records a mail for every create, edit, transition, delete, comment, worklog and link that changed something (`GET /__mock/mails`); who really gets mail depends on the notification scheme |
| J-129 | In a service desk project a new comment is shown to the customer, unless it has the property `sd.public.comment` with `{"internal": true}`. | **Not checked** (from Atlassian's documentation) |
| J-130 | A create takes null for `duedate`, `description`, `parent`, `assignee` and `components` (stored as an empty list). Null for `priority` is a 400, `Specify the Priority (name) in the string format`. An issue without a parent has no member `parent`. | Measured | `test_verify.cpp`, `test_measured_writes.py`, contract `test_writes_assumed_contract.py` |
| J-131 | A document without content is stored as null by a create, and as an empty document by an edit; an edit to null gives an empty document too. An empty string is a 400. | Measured | `test_verify.cpp`, `test_measured_writes.py`, contract `test_writes_assumed_contract.py` |
| J-160 | `POST /issueLink` with both ends by id answers 201 without a body, though it says that it is JSON. The same link again is answered 201 too; no second link is made, and `updated` of neither end moves. | Measured (team, 2026-12-25) | `test_writes_assumed_contract.py`, `test_links.py` |
| J-161 | A link on an issue has its `type` with `id`, `name`, `inward` and `outward` as texts. | Measured (team, 2026-12-25). `GET /issueLinkType` itself is refused by the guard of the contract suite | `test_writes_assumed_contract.py` |
| J-162 | A company-managed project stores a `resolution` sent as an edit after the transition (P-13, M-W9). | **Not checked**; needs such a project, the test skips in a team-managed one | `test_writes_assumed_contract.py` |
| J-150 | Renaming a status or a sprint moves `updated` of no issue. | **Not checked** | `test_sync_support.py` |
| J-151 | `issue/bulkfetch` brings an archived issue and those of an archived project; `archiveddate` is named in `fields` without being in `/field`, and only an archived issue has a value. Reading by id still shows them. | **Not checked** (assumed); needs an administrator (M-33). Measured (team, 2026-12-25): `archiveddate` in `fields` is accepted, and 50 issues that are not archived came without that member. **Not checked** whether it allows 1000 issues at a time (after a 400 fewer are asked for) | `test_sync_support.py` |
| J-152 | A custom field that is removed or hidden is not in `/field` and in no issue, also when `fields` names it, and JQL does not know it. It comes back with its values. | **Not checked** | `test_sync_support.py` |

## Signing in (J-170 to J-192)

Measured where a row says "probe": with real sign-ins at the test site. "Documentation" is Atlassian's, read through a
search and not on a real account; "forum" is reports in Atlassian's community. The mock behaves as written here, and
`mock/tests/test_oauth.py` holds the tests. M-x: the measurement of [design/login.md](design/login.md) §12 that will tell.

| Id | Assumption | Status |
|---|---|---|
| J-170 | `GET /authorize` needs `audience`, `client_id`, `scope`, `redirect_uri`, `state`, `response_type=code` and `prompt=consent`, and answers with a redirect with `code` and `state`. | documentation; what an error looks like is open |
| J-171 | `redirect_uri` must equal the callback URL of the app; `http://localhost:<port>/` is allowed. | probe 2026-12-26 (M-14a): `http://localhost:65000/` is accepted |
| J-172 | `POST /oauth/token` takes JSON with `client_id` and `client_secret` and answers `access_token`, `expires_in`, `scope`, and `refresh_token` only with `offline_access`. | probe 2026-12-26 (M-14b): `expires_in` is 3600, and there is `token_type` |
| J-173 | A code works once and for a short time. | assumed (OAuth standard) |
| J-174 | A refresh gives a new refresh token. The used one works for 10 minutes more; after that it is refused, and the login goes on with its newer tokens. | probe 2026-12-26 (M-14d): two refreshes with one token work, one after the other and at the same moment, and so do both new tokens; 11 minutes after its first use the token is a 403 `unauthorized_client`, and the newest one still works. A forum report that all tokens end then is not confirmed; the exact 10 minutes, documentation |
| J-175 | A bad refresh token is 403: `unauthorized_client` for one that never was or was used too long ago (J-174), `invalid_grant` for one of a login that has ended. | the first two probe 2026-12-26 (M-14f, M-14d); the third, documentation (M-14k) |
| J-176 | A refresh leaves the access token before it alone. The mock can do both. | probe 2026-12-26 (M-14e) |
| J-177 | `GET /oauth/token/accessible-resources` lists `id`, `url`, `name` and `scopes`; several sites are possible, and a second consent adds sites to one grant. | probe 2026-12-26 (M-14b, M-14j) for one site: `url` is its address, `scopes` are those asked for without `offline_access`; several sites, documentation |
| J-178 | `/ex/jira/<cloud id>/rest/...` serves the REST API with a Bearer token; an unknown cloud id is 404. | documentation; the 404 is open |
| J-179 | An unknown access token at the gateway is a 401 with the plain text `Client must be authenticated to access this resource.`; the mock's default is still JSON, `missing_token` sets the text. One that has expired is a 401 with the JSON `{"code": 401, "message": "Unauthorized"}`, for which a write renews as well. | probe 2026-12-26 (M-14f) for both; a revoked one is open (M-14k) |
| J-180 | A missing scope is a 401 `Unauthorized; scope does not match`. | probe 2026-12-26 (M-14f): JSON with `code` and `message`, without `X-AACCOUNTID` |
| J-181 | The gateway passes `X-AACCOUNTID` on for a good token, and leaves it out of a 401. | probe 2026-12-26 (M-14f) |
| J-182 | `GET /_edge/tenant_info` gives `{"cloudId": ...}` without a login. | forum (M-13) |
| J-183 | Client credentials: `grant_type=client_credentials` at the same token address, 3600 s, no refresh token; JSON is taken as well as a form. | documentation; which of the two formats is open (M-13) |
| J-184 | The API token of a service account is a Bearer for the gateway and is refused at the address of the site. | documentation; how it is refused is open |
| J-185 | A `nextPageToken` goes on with a new access token. | probe 2026-12-26 (M-14g) |
| J-186 | A second consent of the same person, with more or with fewer scopes, leaves the access and the refresh token of the first login alone. A login with fewer scopes may do no more than those. | probe 2026-12-26 (M-14m); the mock's `keeps_wider_scopes` can do otherwise |
| J-187 | A service account is an account of its own: `/myself` names it, not the person who made it, and taking that person's consent back does not end it. | assumed; how its account reads is open (M-13) |
| J-188 | Each request of the REST API needs the scopes of the table in `mock_jira/oauth.py` (`SCOPES`); boards and sprints need those of Jira Software. | probe 2026-12-26 (M-14h) for the requests of the probe; the others documentation or assumed |
| J-189 | A wrong `client_id` or `client_secret` at the token address is 401 `access_denied`; for client credentials 401 `invalid_client`. | probe 2026-12-26 (M-14f) for a wrong secret with a good refresh token, and with a made-up one, which is 403 `unauthorized_client`; the words `Unauthorized`, a wrong `client_id`, the code grant and client credentials are assumed (M-13) |
| J-190 | A login ends after 90 days without use. | documentation |
| J-191 | A login ends after 365 days, however much it is used. | forum; the mock does not simulate it |
| J-192 | `GET /priority/search` needs `manage:jira-configuration` at the gateway, the deprecated `GET /priority` only `read:jira-work`. | probe 2026-12-26 (M-14h) for the first; the second, Atlassian's OpenAPI document |

## Files of issues (J-193 to J-203)

Measured (team, 2026-12-27) on issues of the run, all deleted; **not** in a company-managed project, as a second user or through the
gateway. The contract tests are `mock/contract/test_attachments_contract.py`, the mock's own `mock/tests/test_attachments.py`.

| Id | Assumption | Status | Tests |
|---|---|---|---|
| J-193 | `GET attachment/content/<id>` answers 303 to another host; with `redirect=false` 200 with the bytes, their type and `X-AACCOUNTID`. Text comes packed with gzip for a client that takes it, and then without a length; unpacked it has `Content-Length`. `Range` gives 206. An HTML file comes as `text/html`. | Measured | `test_a_download_redirects_to_another_host_unless_told_not_to` |
| J-194 | A missing file is a 404 in Jira's error form that names our account; a wrong login gets **403**, also in that form. | Measured | `test_a_missing_file_and_a_wrong_login` |
| J-195 | `bulkfetch` with `attachment` brings a plain list without a total: all 115 of 115. The same in a search and in a single issue. It takes 100 issues at a time (J-66). The files of one upload are **not** in the order of their ids. | Measured | `test_the_field_is_a_plain_list_of_all_files` |
| J-196 | An attachment has `id`, `filename`, `author`, `created`, `size`, `mimeType`, `content`, `self`: **not its issue**. | Measured | `test_a_file_does_not_name_its_issue` |
| J-197 | An upload answers 200 with a list of the new files, seen at once in `bulkfetch`; it moves `updated` and is in the history as `Attachment`. The same name again makes a second file. | Measured | `test_an_upload_moves_updated_and_is_in_the_history` |
| J-198 | Without `X-Atlassian-Token: no-check`: 404 with a text that is not JSON. | Measured | `test_without_the_header_an_upload_is_not_found` |
| J-199 | Names, measured with raw bytes: `/ \ < > : \| ? *` and `"` become `_`; all else stays, also `&`, `%22`, umlauts, emoji and a tab. More than 255 characters: 400, text that is not JSON. The head of a part, with its line ends and the blank line, may have 512 bytes; more is a 413 `Maximum upload size exceeded`. Both name our account. A second `filename=` in the head is ignored. | Measured | `test_which_names_are_taken_and_how` |
| J-200 | An empty file is taken. 60 files in one request: 413; 20 are taken. | Measured; where between 20 and 60 the limit is, is **not checked** | `test_an_empty_file_is_taken_and_sixty_files_are_not` |
| J-201 | `attachment/meta` gives `{enabled, uploadLimit}`, 1 GiB there. | Measured | `test_the_site_says_how_large_a_file_may_be` |
| J-202 | JQL `attachments IS NOT EMPTY` finds an issue 0.8 s after its first file. | Measured | `test_jql_knows_whether_an_issue_has_files` |
| J-203 | A part without a type: the file has no `mimeType`. Jira does not guess. | Measured | `test_a_part_without_a_type_makes_a_file_without_one` |

Open: the same behind the gateway (documented scopes: `read:jira-work`, `write:jira-work`), whether customers of a service desk
see such a file, and whether deleting a file moves `updated`.

## Not covered

Field contexts, translated names of statuses and types, archived projects, sites with other
languages, and Jira Data Center. Comments and worklogs of the mock follow the OpenAPI document only.
