# duckdb-jira — working rules

## Process: strict red → green TDD
1. Write the test first (Catch2 for pure code in `src/pure`, pytest for mock fidelity in `mock/tests`,
   sqllogictest under `test/sql/mock` for anything Jira-facing, once the DuckDB part exists).
2. Run it and confirm it fails **for the intended reason**, not because something else is broken. A new module
   starts as a header and a stub, so that the first red is an assertion and not a missing file.
3. Write the smallest code that passes; run the slice's suite and the fast suites.
4. Commit test and implementation together. Record the red failure in the commit body as
   `red: <first failing line>`. `main` stays green.

## Conventions
- Conventional commits (`feat:`, `fix:`, `test:`, `chore:`, `docs:`, `refactor:`). No AI attribution lines in
  commits or PRs (ERPL family convention).
- Python tooling uses `uv` only (`uv sync`, `uv run`). No pip, no requirements.txt.
- Pure logic lives in `src/pure` (headers in `src/include`) and must not include DuckDB headers, so Catch2 tests build
  fast. The two exceptions stand alone: `yyjson.hpp`, which DuckDB bundles (on 1.5.6 with the shim in `test/cpp/shim`),
  and the requests of datazoo-http (`datazoo/http/request.hpp`: no sockets).
- Never name a secret option `SCOPE` (clashes with DuckDB's secret scope). Use `OAUTH_SCOPE`.
- sqllogictest `require-env` skips only when the variable is unset.

## Filters: exact, superset, or not sent
- A filter that Jira may answer with *fewer* rows than DuckDB must not be sent: that loses rows without an error.
- `EXACT` (DuckDB does not check again) needs a contract test that ran against a real site, and a value that never changes: Jira's
  filters lag behind its values (J-34). Otherwise: `SUPERSET`.
- The rules and their reasons are in `docs/decisions.md`.

## Mock
- `mock/` is a wire-compatible Jira Cloud mock (Flask + DuckDB). Every behaviour that encodes an API assumption
  (`docs/assumptions.md`) carries `@pytest.mark.assumption("J-x")`. That file says which ones were seen on a real site.
- Strict mode (default; header `X-Mock-Strict: false` disables) returns 400 for request parameters, `fields` entries, JQL
  fields and operators it does not know. Jira ignores those silently, which would hide bugs.
- Control endpoints: `POST /__mock/reset`, `GET|DELETE /__mock/requests`, `POST /__mock/faults`, `POST /__mock/config`.
- People, companies and hosts in the seed are invented (`example.com`, `acme.atlassian.net`).

## Secrets
- Never write site credentials, host names or content into files, commands, commits, test output or replies.
- Credentials live only in the gitignored `.env` (template: `.env.example`), read by scripts as `JIRA_TEST_URL`,
  `JIRA_TEST_EMAIL`, `JIRA_TEST_API_TOKEN`. Never print or `cat` it.
- `scripts/check_no_credentials.sh` must be clean before every commit.
- Tests against a real site (`make cloud_contract`) go through `mock/contract/guard.py`, write only in the project
  `JIRA_TEST_PROJECT`, and prove that they can delete before they create more than one issue.

## Definition of done
- Work outside-in: the end-user SQL story in `test/sql/stories/` is the first red test.
- A feature is done when its stories pass through the loadable extension in a stock CLI **and against a real site**.
  Without credentials it is "mock-verified, site open".
- Every error a user can trigger in a story is asserted with its full text.
- Any bug found by a real site, a sanitizer, fuzzing or a review gets a red test first.
- `make sanitize` (AddressSanitizer and UBSan) and `make fuzz` run locally before a feature is done. CI has no
  sanitizers and no scheduled runs: CI minutes cost money.

## Reviews
- Larger features get a design review before code and a code review before they are done. Reviewers work on a copy
  without `.env`.
- Verify each finding against the code. Record design decisions, with their reasons, in `docs/decisions.md`.
