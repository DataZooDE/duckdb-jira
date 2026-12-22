# Architecture

So far there are the parts that need neither DuckDB nor an HTTP client.

- `src/pure`, `src/include`: C++ without DuckDB headers; each header says what it is for. `jira_filter` uses `jira_jql`,
  `jira_time` and `jira_columns`; `jira_bulk_create`, `jira_error`, `jira_columns` and `jira_adf` read JSON through
  `jira_json`.
- `test/cpp`: Catch2, with property tests (`[property]`) whose seed and rounds come from `JIRA_FUZZ_SEED` and
  `JIRA_FUZZ_ROUNDS`.
- `mock/mock_jira`: `app` (login, strict parameters, request log), `metadata`, `search` (with `jql_parse`, `jql_sql`,
  `textsearch`), `issues` (with `write_fields`), `faults` and `control` (`/__mock/*`), `store` and `seed` (DuckDB),
  `render` (rows to Jira's JSON).
- `mock/tests`: the mock's own tests, and those of the contract suite's guard and cleanup.
- `mock/contract`: the assumptions as tests, for the mock and for a real site.
