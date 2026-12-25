# Reference

[DuckDB Jira](../README.md) / Reference

Functions, settings, logging and limits.

The examples run top to bottom as one session and are tested against a mock Jira. The data is invented: a pump maker with
the projects `DEV` and `SUP`. You need a [build of the extension](../README.md#install) and your API token in the
environment variable `JIRA_TOKEN` ([connect](connect.md)). The session starts with:

<!-- runs -->
```sql
LOAD 'build/release/extension/jira/jira.duckdb_extension';
CREATE SECRET acme (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', API_TOKEN getenv('JIRA_TOKEN'));
ATTACH 'acme.atlassian.net' AS j (TYPE jira, PROJECTS ['DEV', 'SUP']);
```

## Functions

<!-- check: functions -->
| Function | Returns |
|---|---|
| `jira_ping(secret)` | one request with the login: `site, deployment, http_status, ok, user_id, user_name, time_zone, latency_ms` |
| `jira_query(catalog, jql)` | the issues that your JQL finds, with the columns of `issues` |
| `jira_approximate_count(catalog, jql)` | Jira's estimate of the number of issues that your JQL finds |
| `jira_describe(catalog, table)` | the columns of a table and the Jira fields behind them |
| `jira_refresh_metadata(catalog)` | reads the fields again, so that a new or renamed field shows up |
| `jira_request(catalog, method, path, body := , params := )` | one call of Jira's REST API: `http_status, headers, body` |
| `jira_sync(catalog, table, target :=, query :=, fields :=, deletes :=, overlap :=, full :=, max_delete :=, reconcile_every :=, refresh_every :=, accept_missing_projects :=, accept_empty :=)` | brings a copy of `issues`, `comments`, `worklogs`, `changelog` or `links` up to date ([keep a copy](mirror.md)) |
| `jira_adf_text(document)` | the text of a rich text document |
| `jira_conversion_failures()` | values that did not fit their column and were read as NULL |
| `jira_version()` | the version of the extension |

See [your own JQL](filters.md#your-own-jql) for `jira_query` and `jira_approximate_count`.

## The rest of the REST API

`jira_request` reaches what has no table. In this version it sends `GET` and the `POST`s that only read. It is not
limited by `PROJECTS`.

```sql
SELECT http_status, body->>'$.deploymentType' AS deployment
FROM jira_request('j', 'GET', '/rest/api/3/serverInfo');
```

```text
┌─────────────┬────────────┐
│ http_status │ deployment │
├─────────────┼────────────┤
│ 200         │ Cloud      │
└─────────────┴────────────┘
```

## Values that do not fit

One odd value does not end a scan. It is read as NULL and listed:

```sql
SELECT count(*) AS failures FROM jira_conversion_failures();
```

```text
┌──────────┐
│ failures │
├──────────┤
│ 0        │
└──────────┘
```

## Settings

<!-- check: settings -->
| Setting | Default | Meaning |
|---|---|---|
| `jira_pushdown` | `true` | send filters to Jira; `false`: read all issues and filter in DuckDB |
| `jira_max_streams` | `4` | requests at a time when issues are read, 1 to 16 |
| `jira_max_retries` | `5` | how often a request is repeated after 429, 502, 503, 504 or a lost connection |
| `jira_max_retry_wait` | `120` | seconds a request waits at most when Jira asks for a pause |
| `jira_metadata_ttl` | `3600` | seconds before fields and your profile are read again |
| `jira_ca_cert_file` | `''` | CA bundle for TLS; empty: `SSL_CERT_FILE`, else the system's store |
| `jira_allow_insecure_loopback` | `false` | allow `http://` on this computer, for a mock |
| `jira_telemetry_enabled` | `true` | the only event is sent at `LOAD`, before this can be set; see [Telemetry](../README.md#telemetry) |

Settings whose names are about writing and browser logins are there already and have no effect in this version.

For `jira_ca_cert_file`, see [proxies and certificates](connect.md#proxies-and-certificates).

## Logging

Requests appear in DuckDB's HTTP log, with method, address, status and time. The values of the query string are left
out, and headers and bodies are not logged. Paths, with issue keys in them, are.

<!-- runs -->
```sql
CALL enable_logging('HTTP', storage := 'memory');
SELECT http_status FROM jira_request('j', 'GET', '/rest/api/3/issue/DEV-1', params := MAP {'fields': 'summary'});
```

```sql
SELECT request.type AS method, regexp_extract(request.url, '/rest/.*') AS path FROM duckdb_logs_parsed('HTTP');
```

```text
┌────────┬─────────────────────────────────────────┐
│ method │                  path                   │
├────────┼─────────────────────────────────────────┤
│ GET    │ /rest/api/3/issue/DEV-1?fields=redacted │
└────────┴─────────────────────────────────────────┘
```

With `enable_external_access = false` no request is sent to Jira; see the last example on the
[errors](errors.md) page.

## Limits

- **You see what your Jira user sees.** Hidden projects, issues and fields are missing without a word: Jira does not
  say that it left something out. A hidden value of one issue reads as NULL.
- **A scan is not a snapshot.** An issue is read after it was listed. One that changes during the scan can appear in its
  old or new state, or not at all if it came to match the filter only then.
- `count(*)` without a filter counts the ids of Jira's search. An issue deleted or moved just now can still be counted,
  mostly for seconds, rarely for minutes.
- Comments, worklogs and links cost requests for each 100 issues; a site with 100,000 issues needs at least 1000 of them.
- The history of changes costs requests for each 1000 issues, and one more if you read `issue_key` or `project_key`.
- `SELECT *` costs more than naming columns. With rich text the requests are smaller, and with `attachment`, or more than
  100 fields, Jira gives 100 issues per request instead of 1000.
- `LIMIT` without `ORDER BY` stops early. `ORDER BY ... LIMIT` reads every matching issue; see `jira_query` above.
- Jira limits how fast a user may ask. The extension waits and repeats as Jira asks, up to `jira_max_retry_wait`.
