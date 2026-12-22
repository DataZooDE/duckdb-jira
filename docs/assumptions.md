# API assumptions J-1 … J-31: what has been checked

What the extension and the mock take for granted about Jira Cloud. Each one has an id; tests carry it as
`@pytest.mark.assumption("J-x")`. The contract suite (`mock/contract`) runs the same tests against the mock
(`make mock_contract`) and against a real site (`make cloud_contract`).

- **Probed**: seen by hand on one Jira Cloud site on 2026-12-22 (company-managed Scrum project, English user, time zone
  Europe/Berlin). One site, one day: not proof for others.
- **Not checked**: not yet checked against a real site. From Atlassian's OpenAPI document, or assumed.

**The contract suite itself has not run against a real site yet.** It passes against the mock, which was built from the
probes; that shows only that the two agree. After the first run, `mock/contract/observed/cloud.json` holds what the site
does, and every mock run is compared with it.

## What the probes changed

| Finding | Consequence |
|---|---|
| A wrong Basic token is no error in a search: 200 and no issues. Only `/myself` (401) and the header `X-Seraph-LoginReason: AUTHENTICATED_FAILED` tell. | Without a check of the login, a wrong token looks like an empty Jira. |
| JQL that Jira cannot resolve (unknown field or value, unsupported operator, bad date) is 200 and no issues, without a warning. | A user's own JQL has to be checked with `/jql/parse?validation=strict`. |
| A malformed number empties the whole result, even in one part of an `OR`. | Numbers are written by the extension only. |
| `id >= x` needs an existing issue `x`; otherwise nothing is found. | Id ranges cannot split a scan at round numbers. |
| Any field besides `id` limits a page to 100 issues. | Page size and progress must come from the answer, not from the request. |
| Creating 50 issues in one request took 16 to 23 seconds. | Timeouts for writes must be much longer than for reads. |
| The bulk changelog has times in milliseconds, newest first and without null members; the one per issue has ISO texts, oldest first, with nulls. | Two readers. |

## All assumptions

| ID | Assumption | Real site | Tests |
|---|---|---|---|
| J-1 | A search page has `issues`, `isLast` and, unless last, `nextPageToken`; no total. Without `fields` only ids. | Probed | `test_shape_of_a_page` |
| J-2 | `maxResults` 1 to 5000; at most 100 issues per page with any field besides `id`. | Probed; the limit with `id` alone is above 154, otherwise unknown | `test_page_sizes` |
| J-3 | A page token can be used again, belongs to its JQL, and works with another page size. | Probed; how long it lives is **not checked** | `test_tokens` |
| J-4 | `id` ranges split the issues without gaps or overlap if both bounds are existing issues. | Probed in one project | `test_id_ranges` |
| J-5 | `created` and `updated` compare with whole minutes in the user's time zone and split without gaps or overlap. | Probed for `created`; clock changes **not checked** | `test_created_ranges` |
| J-6 | A condition that cannot be resolved finds nothing, silently; `/jql/parse` reports it. | Probed | `test_a_condition_that_cannot_be_resolved…` |
| J-7 | In an `OR` such a condition is just false; a malformed number empties everything. | Probed | `test_a_wrong_part_of_an_or` |
| J-8 | Names, labels and keys ignore case, not accents. `!=`, `NOT IN` and `NOT` leave out empty values. | Probed | `test_names_ignore_case`, `test_empty_values` |
| J-9 | Every label can be written as a quoted text with JQL escapes. | Probed | `test_labels_with_every_escape` |
| J-10 | `~` finds words by their stem, not parts of words. | Phrases, wildcards and other languages **not checked** | `test_the_text_search_is_fuzzy` |
| J-11 | The old `/search` answers 410. | Probed | `test_the_old_search_is_gone` |
| J-12 | JQL syntax errors are 400 with a position. | Probed; the text for a missing `)` **not checked** | `test_a_syntax_error_is_a_400` |
| J-13 | Wrong logins: Basic as above, made-up Bearer 403. | Probed; an expired OAuth token **not checked** | `test_a_wrong_token_finds_nothing…` |
| J-14 | `/field` lists all fields; `issuekey`, `parent` and `thumbnail` have no schema. | Probed | `test_fields` |
| J-15 | Shapes of boards and sprints (Agile API, not in the OpenAPI document). | Probed with one board | `test_boards_and_sprints` |
| J-16 | Numbers and dates compare exactly. | Probed with a few values | `test_numbers`, `test_dates` |
| J-17 | At most 50 `reconcileIssues`. | Probed | `test_at_most_50_issues…` |
| J-18 | Bulk create: at most 50; valid issues are kept, the others are listed with their position; 400 if all are bad. | Probed | `test_bulk_create_keeps…` |
| J-19 | Search lags behind writes; reconciled issues are seen at once. | New and edited issues appeared at the first look, so the lag was not seen. Deleted issues **not checked** | `test_reconciled_issues…` |
| J-20 | An issue created while paging causes no gap and no repetition. | Probed; an issue edited or deleted meanwhile **not checked** | `test_paging_while…` |
| J-21 | ADF comes back as sent, but an empty paragraph loses its `content`. | Probed; the size limit **not checked** | `test_documents_are_stored` |
| J-22 | The two shapes of the changelog. | Probed; paging of the bulk one **not checked** | `test_transition_and_changelog` |
| J-23 | A transition answers 204; "Done" sets a resolution. | Probed; depends on the workflow | `test_transition_and_changelog` |
| J-24 | `issue/bulkfetch` leaves out missing issues silently. 100 issues, or 1000 with few simple fields. | The omission is probed; the limits are **not checked** | `test_bulk_fetch` |
| J-25 | A field that cannot be set hides all other errors of the request. | Probed for one field | `test_a_field_that_cannot…` |
| J-26 | 429 with `Retry-After`, `X-RateLimit-*` and `RateLimit-Reason`. | **Not checked**; must not be provoked on a site. Normal answers carry the limit headers | mock only |
| J-27 | Hidden projects and issues are missing in searches and 404 by id. | **Not checked**; needs a second user | mock only |
| J-28 | A query without a condition is 400. | **Not checked** | mock only |
| J-29 | `project IS NOT EMPTY` counts as a condition and finds all issues. | Accepted by `/jql/parse`; as a search only inside the test project | `test_the_match_all_condition…` |
| J-30 | Id ranges also work across projects. | **Not checked**: the test user may read one project | none |
| J-31 | An issue without a parent has no member `parent`, instead of null. | **Not checked** | `test_fields` |

## Not covered

Team-managed projects, field contexts, translated names of statuses and types, archived projects, sites with other
languages, and Jira Data Center. Comments and worklogs of the mock follow the OpenAPI document only.
