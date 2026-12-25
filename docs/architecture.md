# Architecture

A query on `j.issues` goes from top to bottom:

| Layer | Files | Does |
|---|---|---|
| Catalog | `jira_catalog`, `jira_metadata` | ATTACH, the tables, the columns of `issues` from the site's list of fields |
| Scan | `jira_issue_scan`, `jira_listing`, `jira_decode` | which issues are read, in blocks and in parallel; Jira's JSON into DuckDB vectors |
| Login | `jira_site`, `jira_secret`, `jira_retry` | one login on one site: what is remembered about it, its errors, pauses that Jira asks for |
| Requests | `jira_site_api` | the only place that knows Jira's paths |
| HTTP | the submodule `datazoo-http` | connections, TLS, repeats, a limit per site, cancelling, `PagedScan` |

- **`src/pure`** needs neither DuckDB nor sockets, so its tests build in seconds: ids, answers, blocks, page cursor, columns, times,
  JQL, rich text, error texts, which paths `jira_request` may use. **`src/ext`** is the part that knows DuckDB. The headers in
  `src/include` say what each file is for.
- **One source tree for DuckDB 1.5 and 2.0.** Where their interfaces differ, `duckdb-compat` hides it.
- **A file that only throws or registers nothing** belongs to a later slice of [the design](design/duckdb-layer.md).

## Reading issues

1. The catalog gives DuckDB the columns; DuckDB says which of them the query needs. Only these fields are asked for.
2. `key = ...` and `id IN (...)` name the issues: they are fetched directly. Everything else is listed first: `IssueListing` follows a
   search for ids, page by page.
3. Each page is cut into blocks. `PagedScan` fetches up to `jira_max_streams` of them at a time and hands the rows out in the order of the
   listing. `IssueBlock` asks until each issue of its block is brought or known to be gone.
4. DuckDB checks the `WHERE` clause again on every row.

## Keeping a copy (`jira_sync`)

| Files | Does |
|---|---|
| `jira_sync` | the table function: options and checks that need no request |
| `jira_sync_run`, `jira_sync_children` | one run for `issues`, and for the other tables |
| `jira_sync_source` | what is asked of Jira besides the scans: clock and user, lists of ids, the two proofs, projects |
| `jira_sync_store` | the claim, the state in `_jira`, and the one transaction that changes the target |
| `jira_internal`, `jira_unread` | SQL on a connection of its own; the issues that a scan asked for and did not get |
| `src/pure/jira_sync_*` | the decisions: binding, columns, kind of run, watermark, fate of an issue, consent |

A run reads from Jira into temporary tables first; the target changes at the end, in one transaction. The rules are in
[the design](design/sync.md), the reasons in [decisions](decisions.md).

## What lives how long

| | Until |
|---|---|
| pauses and the number of requests at a time, connections | the process ends; one set per address of a site |
| user, fields, lists of names | the DuckDB instance is closed; one set per login, read again after `jira_metadata_ttl` |
| options of an ATTACH, table entries | DETACH |
| a scan's transport, login and page buffers | its last request is over, which can be after the query |

## Tests

| Where | What | Command |
|---|---|---|
| `test/cpp` | `src/pure`, with random inputs (`[property]`) | `make unit_test`; `make sanitize`, `make fuzz` |
| `test/cpp/decode` | JSON into vectors | `make decode_test` |
| `test/duckdb` | logins and scans with several threads, and every fault at every request | `make site_test`; `make site_sanitize` |
| `test/sql/mock` | SQL against the mock | `make test_mock` |
| `mock/e2e` | a signal and a closed sandbox, through a stock CLI | `make test_e2e` |
| `scripts/stock_ducklake.sh` | `jira_sync` into a DuckLake in a stock CLI, two copies at once | `make test_ducklake` |
| `test/sql/stories` | whole sessions of users, in DuckDB's test runner and in a stock CLI with the loadable extension | `make test_stories`; `make cloud_stories` on a real site |
| the last three again | with DuckDB itself built with AddressSanitizer and UBSan, or with ThreadSanitizer | `make asan`, `make tsan` |
| `README.md`, the guides in `docs/` | their examples and tables, in a stock CLI against the mock; the nightly script of [keep a copy](mirror.md), twice | `make test_readme` |
| `mock/tests`, `mock/contract` | the mock itself; the assumptions about Jira, on the mock and on a real site | `make mock_test`, `make mock_contract`, `make cloud_contract` |

`make test` runs all but the sanitizers and what needs a real site. `scripts/test_on_1.5.6.sh` runs the same on DuckDB 1.5.6.
CI (`.github/workflows/Checks.yml`) runs it on Linux for both lines, split so that nothing runs twice: what needs no build
in one job, `make test_duckdb` in one per line. `MainDistributionPipeline.yml` builds and loads the shipped files on four
platforms and publishes them for tags only ([release](release.md)).

**The mock** (`mock/mock_jira`): `app` (login, strict parameters, request log), `metadata`, `search` (with `jql_parse`, `jql_sql`,
`textsearch`), `issues` (with `write_fields`), `faults` and `control` (`/__mock/*`), `store` and `seed` (DuckDB), `render` (rows to Jira's
JSON). **On a real site** every request of a test goes through `mock/contract/guard.py`; SQL reaches the site only through
`mock/contract/proxy.py`, which never gives the token to the test.
