# Decisions

Assumptions (J-x) are in [assumptions.md](assumptions.md). The DuckDB layer (SQL surface, scans, writes, mirror, errors, slices) is
designed, with its reasons, in [design/duckdb-layer.md](design/duckdb-layer.md).

## Filters

A filter that makes Jira return fewer rows than DuckDB would keep loses rows without an error. So each rule errs towards
not sending, and everything sent is checked again by DuckDB (`SUPERSET`). Nothing is `EXACT` yet: that needs a contract
test that ran on a real site. It is also impossible for every value that can change, because the filter may use an older
state than the values it returns (J-34).

The same lag means that a pushed filter can miss an issue that was changed seconds ago. Nobody but Jira can see that, so
it is documented for users; after its own writes the extension passes the ids in `reconcileIssues` (at most 50).

| Not sent | Reason |
|---|---|
| `!=`, `NOT IN`, `IS NULL` | Jira leaves out empty values (J-8); when a field counts as empty for Jira differs from NULL. |
| Text comparisons, `LIKE` | `~` searches by word stem and misses parts of words (J-10); `=` on a text finds nothing (J-6). |
| Names made of digits, `EMPTY`, `NULL`, `Unresolved`, names with spaces at an end | JQL reads them as an id, a keyword or a trimmed text. |
| Project names | A key wins over a name, and one project's name can be another's key. |
| Sprint names | Not unique. |
| Ranges of ids or keys | Jira compares the numbers in the keys, DuckDB the ids or the texts (J-4). |
| `timespent` and similar | The clause reads a bare number as minutes. |

Widened, because the comparison is coarser or in another zone than DuckDB's: times to whole minutes, with every UTC
offset that can apply (all that exist if the user's zone is unknown); dates by a day; fractions to whole numbers.

An `AND` may lose a part that cannot be sent; an `OR` may not.

## A user's own JQL, and an empty answer

Jira answers a wrong login and a mistyped field with an empty result (J-6, J-13). The DuckDB part has to
- check the login once per connection with `/myself`, and treat `X-Seraph-LoginReason: AUTHENTICATED_FAILED` on any
  answer as an error;
- check a user's JQL with `/jql/parse?validation=strict` before the first page and show its errors.

The same silence would hide a mistake in a pushed filter. So generated terms with names or custom fields are checked the same
way, where "the value does not exist" is a normal empty answer but an unknown field or operator is not
([design/duckdb-layer.md](design/duckdb-layer.md) §4).

## Paging and parallel reads

- The cursor stops with an error on a repeated token, on a missing token although `isLast` is false, and on a page with
  the same issues as the one before. It does not compare single issues across pages.
- Tokens are sequential, so one search cannot be read in parallel. Two ways to read in parallel:
  1. **Ids first, then `issue/bulkfetch`.** A search for ids alone gives large pages (200 in one page seen, 5000 asked
     for); then blocks of up to 1000 ids (100 with `*all`, comments or changelog) are fetched in parallel. No bounds have
     to be guessed. Issues that `bulkfetch` leaves out were deleted or hidden meanwhile.
  2. **Windows of `created`**, `>= a AND < b` in whole minutes of the user's time zone (J-5). `created` never changes, so
     an edit during the scan moves no issue to another window; `updated` would. A minute cannot be split by time: bulk
     creates put over 100 issues into one. It can be split by `id >= x`, within one project, where `x` is an issue found
     before (J-4); otherwise it is read page by page.
  The first is the simpler default. How it performs with many thousands of issues is not measured.
- Page tokens hold the JQL in base64 and are never logged.

## Writes

- 50 issues per request. The failures name their row (`failedElementNumber`); the created issues take the other rows in
  order. If that does not give exactly one result per row, the outcome of all rows is unknown.
- If the connection breaks after a create was sent, it is unknown whether the issues exist. Creates are never repeated.

## Mock

- Unknown *values* are no error even in strict mode, as they are a normal question. Unknown fields, operators and
  malformed literals are, because the extension must never send them.
- With `index_lag` only the filter uses the older state; the values are the present ones (J-34). That an older state comes
  back later is not simulated.
- `NOT` is applied as the opposite operator, not as SQL's `NOT`: it leaves out empty values too (J-8).

## Contract suite on a real site

- `guard.py` checks every request before it is sent: reads and writes only in the test project, changes only to issues of
  the run, no endpoint for users, rights or settings.
- The first step creates one issue and deletes it. If that fails, the run ends there. An earlier probe created issues
  before it had shown that it could delete them, and they had to be removed by an administrator.
- A state counts as visible only after it held for 5 seconds, because searches can step back (J-34).
- Observations hold only booleans, numbers and formats, never content.
