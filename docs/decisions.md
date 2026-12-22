# Decisions

Assumptions (J-x) are in [assumptions.md](assumptions.md).

## Filters

A filter that makes Jira return fewer rows than DuckDB would keep loses rows without an error. So each rule errs towards
not sending, and everything sent is checked again by DuckDB (`SUPERSET`). Nothing is `EXACT` yet: that needs a contract
test that ran on a real site.

| Not sent | Reason |
|---|---|
| `!=`, `NOT IN`, `IS NULL` | Jira leaves out empty values (J-8); when a field counts as empty for Jira differs from NULL. |
| Text comparisons, `LIKE` | `~` searches by word stem and misses parts of words (J-10); `=` on a text finds nothing (J-6). |
| Names made of digits, `EMPTY`, `NULL`, `Unresolved`, names with spaces at an end | JQL reads them as an id, a keyword or a trimmed text. |
| Project names | A key wins over a name, and one project's name can be another's key. |
| Sprint names | Not unique. |
| `timespent` and similar | The clause reads a bare number as minutes. |

Widened, because the comparison is coarser or in another zone than DuckDB's: times to whole minutes, with every UTC
offset that can apply (all that exist if the user's zone is unknown); dates by a day; fractions to whole numbers.

An `AND` may lose a part that cannot be sent; an `OR` may not.

## A user's own JQL, and an empty answer

Jira answers a wrong login and a mistyped field with an empty result (J-6, J-13). The DuckDB part has to
- check the login once per connection with `/myself`, and treat `X-Seraph-LoginReason: AUTHENTICATED_FAILED` on any
  answer as an error;
- check a user's JQL with `/jql/parse?validation=strict` before the first page and show its errors.

The same silence would hide a mistake in a pushed filter. Open: check the generated JQL too, where "the value does not
exist" is a normal empty answer but an unknown field or operator is a bug.

## Paging and parallel reads

- The cursor stops with an error on a repeated token, on a missing token although `isLast` is false, and on a page with
  the same issues as the one before. It does not compare single issues across pages.
- Tokens are sequential, so one search cannot be read in parallel. To split a scan, use ranges of `created` in whole
  minutes (J-5), not ids: a bound that is no existing issue empties its part (J-4).
- Page tokens hold the JQL in base64 and are never logged.

## Writes

- 50 issues per request. The failures name their row (`failedElementNumber`); the created issues take the other rows in
  order. If that does not give exactly one result per row, the outcome of all rows is unknown.
- If the connection breaks after a create was sent, it is unknown whether the issues exist. Creates are never repeated.

## Mock

- Unknown *values* are no error even in strict mode, as they are a normal question. Unknown fields, operators and
  malformed literals are, because the extension must never send them.
- `NOT` is applied as the opposite operator, not as SQL's `NOT`: it leaves out empty values too (J-8).

## Contract suite on a real site

- `guard.py` checks every request before it is sent: reads and writes only in the test project, changes only to issues of
  the run, no endpoint for users, rights or settings.
- The first step creates one issue and deletes it. If that fails, the run ends there. An earlier probe created issues
  before it had shown that it could delete them, and they had to be removed by an administrator.
- Observations hold only booleans, numbers and formats, never content.
