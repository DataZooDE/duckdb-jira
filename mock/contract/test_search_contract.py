"""J-1 .. J-7, J-11 .. J-13, J-17, J-20, J-28, J-32, J-33: how the search answers."""

from __future__ import annotations

import datetime as dt
from zoneinfo import ZoneInfo

import httpx
import pytest

from jira_site import API, STABLE, settle


@pytest.mark.assumption("J-1")
def test_shape_of_a_page(site, run, issues):
    first = site.page(run, maxResults=2).json()
    assert set(first) == {"issues", "nextPageToken", "isLast"} and first["isLast"] is False
    assert [set(i) for i in first["issues"]] == [{"id"}, {"id"}]
    last = site.page(run, maxResults=5000).json()
    assert set(last) == {"issues", "isLast"} and last["isLast"] is True
    r = site.post(f"{API}/search/jql", {"jql": site.guard.scope(run), "bogus": 1})
    assert r.status_code == 400


@pytest.mark.assumption("J-2")
def test_page_sizes(site, run, issues, observe):
    sizes = {name: len(site.page(run, maxResults=5000, fields=fields).json()["issues"])
             for name, fields in (("id", ["id"]), ("one", ["summary"]), ("all", ["*all"]))}
    assert sizes["id"] == len(issues)
    observe("page.cap_with_one_field", sizes["one"])
    observe("page.cap_with_all_fields", sizes["all"])
    for size in (0, 5001):
        r = site.page(run, maxResults=size)
        assert (r.status_code, r.json()["errorMessages"]) == (400, ["The max results parameter has to be between 1 and 5,000."])


@pytest.mark.assumption("J-3")
def test_tokens(site, run, issues):
    jql = run + " ORDER BY id"
    token = site.page(jql, maxResults=40).json()["nextPageToken"]
    pages = [[i["id"] for i in site.page(jql, maxResults=40, nextPageToken=token).json()["issues"]] for _ in range(2)]
    assert pages[0] == pages[1] == sorted(issues, key=lambda i: number(issues[i]))[40:80]
    for other, bad in ((run, token), (jql, "made-up")):
        r = site.page(other, nextPageToken=bad)
        assert (r.status_code, r.json()["errorMessages"]) == (400, ["The provided next page token is invalid or expired."])


@pytest.mark.assumption("J-20")
def test_paging_while_an_issue_is_created(site, run, issues, writable):
    """The rows that were there are neither lost nor repeated, whichever way the pages are sorted."""
    orders = {order: site.page(f"{run} ORDER BY {order}", maxResults=60).json() for order in ("id", "created DESC")}
    new = writable.create("created between two pages")
    try:
        settle(lambda: site.ids(f'key = "{new["key"]}"'), 0)
        for order, page in orders.items():
            seen, token = [i["id"] for i in page["issues"]], page["nextPageToken"]
            while token:
                page = site.page(f"{run} ORDER BY {order}", maxResults=60, nextPageToken=token).json()
                seen += [i["id"] for i in page["issues"]]
                token = page.get("nextPageToken")
            assert len(seen) == len(set(seen)) and set(issues) <= set(seen), order
    finally:
        assert writable.delete(new["id"]) == 204
    settle(lambda: new["id"] not in site.ids(run), 0 if site.is_mock else STABLE)  # the other tests count this run's issues


def number(issue: dict) -> int:
    return int(issue["key"].rpartition("-")[2])


@pytest.mark.assumption("J-4")
def test_id_ranges_follow_the_number_in_the_key(site, run, issues, finds, observe):
    """Bulk creates at the same time can give ids and keys opposite orders; the key decides, also for `id`."""
    keys = sorted(issues, key=lambda i: number(issues[i]))
    observe("env.neighbours_with_ids_and_keys_in_opposite_order", sum(int(x) > int(y) for x, y in zip(keys, keys[1:])))
    for order in ("id", "key"):
        assert site.ids(f"{run} ORDER BY {order}") == keys, order
    assert site.ids(run) == keys[::-1]
    bounds = [keys[30], keys[70]] + [x for x, y in zip(keys, keys[1:]) if int(x) > int(y)][:3]
    for bound in bounds:
        at = keys.index(bound)
        assert finds(f"id < {bound}") == set(keys[:at])
        assert finds(f"id >= {bound}") == finds(f'key >= "{issues[bound]["key"]}"') == set(keys[at:])
    observe("id.bound_must_exist", finds("id >= 1") == set())
    observe("id.quoted_bound", finds(f'id >= "{keys[30]}"') == set(keys[30:]))


@pytest.mark.assumption("J-32")
def test_times_sort_newest_first_unless_asc_is_written(site, run, issues):
    def created(order):
        return [issues[i]["created"] for i in site.ids(f"{run} ORDER BY {order}")]
    up = sorted(f["created"] for f in issues.values())
    assert created("created ASC") == up
    assert created("created") == created("created DESC") == up[::-1]


@pytest.mark.assumption("J-5")
def test_created_ranges(site, issues, finds):
    """Whole minutes in the user's zone split the issues completely and without overlap; the seconds decide on which side."""
    for field in ("created", "updated"):
        times = {i: dt.datetime.fromisoformat(f[field]) for i, f in issues.items()}
        middle = minute_of(site, sorted(times.values())[len(times) // 2])
        for minutes in (0, 1):
            bound = middle + dt.timedelta(minutes=minutes)
            after = {i for i, t in times.items() if t >= bound}
            assert finds(f'{field} >= "{bound:{MINUTE}}"') == after
            assert finds(f'{field} < "{bound:{MINUTE}}"') == set(issues) - after
            assert finds(f'{field} <= "{bound:{MINUTE}}"') == {i for i, t in times.items() if t <= bound}
    assert finds('created >= "0001-01-01"') == set(issues)
    assert finds('created >= "9999-12-31 23:59"') == set()


MINUTE = "%Y-%m-%d %H:%M"


def minute_of(site, time: dt.datetime) -> dt.datetime:
    return time.astimezone(ZoneInfo(site.time_zone)).replace(second=0, microsecond=0)


@pytest.mark.assumption("J-5")
def test_a_scan_split_by_minutes_and_a_full_minute_split_by_id(site, issues, finds, observe):
    minutes: dict[dt.datetime, set[str]] = {}
    for i, f in issues.items():
        minutes.setdefault(minute_of(site, dt.datetime.fromisoformat(f["created"])), set()).add(i)

    def window(start):
        return f'created >= "{start:{MINUTE}}" AND created < "{start + dt.timedelta(minutes=1):{MINUTE}}"'
    parts = {m: finds(window(m)) for m in minutes}
    assert parts == minutes
    assert sum(map(len, parts.values())) == len(issues)
    fullest = max(minutes, key=lambda m: len(minutes[m]))
    observe("env.issues_in_the_fullest_minute", len(minutes[fullest]))
    keys = sorted(minutes[fullest], key=lambda i: number(issues[i]))
    half = len(keys) // 2
    assert finds(f"{window(fullest)} AND id < {keys[half]}") == set(keys[:half])
    assert finds(f"{window(fullest)} AND id >= {keys[half]}") == set(keys[half:])


@pytest.mark.assumption("J-33")
def test_some_wrong_times_are_read_leniently(site, issues, finds, observe):
    """Seconds are ignored, not used; the parser refuses them, and a day that the month does not have."""
    some = sorted(dt.datetime.fromisoformat(f["created"]) for f in issues.values())[len(issues) // 2]
    minute = minute_of(site, some)
    for operator in (">=", "<"):
        assert finds(f'created {operator} "{minute:{MINUTE}}:59"') == finds(f'created {operator} "{minute:{MINUTE}}"')
    assert finds('created < "2026-02-30"') == set()
    observe("time.day_30_of_february_is_accepted", finds('created >= "2026-02-30"') == set(issues))
    queries = [f'created >= "{minute:{MINUTE}}:59"', 'created >= "2026-02-30"']
    parsed = site.post(f"{API}/jql/parse", {"queries": queries}, validation="strict").json()["queries"]
    assert [len(p["errors"]) for p in parsed] == [1, 1]


WRONG = ["nonsense = 1", 'summary = "x"', 'created >= "2026-13-01"', 'created < "2026-13-01"', 'created >= "2026-01-05T10:30"',
         "id >= 1", 'status = "Nope"', 'project = "NOPE9"', "id = 99999999", 'cf[10016] = "x"']


@pytest.mark.assumption("J-6")
@pytest.mark.parametrize("condition", WRONG)
def test_a_condition_that_cannot_be_resolved_is_silent(site, run, issues, condition):
    r = site.page(f"{run} AND {condition}")
    assert (r.status_code, r.json()) == (200, {"issues": [], "isLast": True})
    (parsed,) = site.post(f"{API}/jql/parse", {"queries": [condition]}, validation="strict").json()["queries"]
    assert len(parsed["errors"]) == 1


@pytest.mark.assumption("J-6")
def test_jql_parse_accepts_what_is_right(site, issues):
    good = ["project IS NOT EMPTY", 'status = "done"', 'cf[10016] >= "-1"', 'created >= "2026-01-05 10:30"', 'labels = "x"']
    parsed = site.post(f"{API}/jql/parse", {"queries": good}, validation="strict").json()["queries"]
    assert [p.get("errors") for p in parsed] == [None] * len(good)


@pytest.mark.assumption("J-55")
def test_a_sort_field_that_does_not_exist(site, run, issues, observe):
    """The parser reports it, also when the query is nothing but an order."""
    queries = [f"{run} ORDER BY nonsense", "ORDER BY nonsense DESC", "ORDER BY created DESC"]
    parsed = site.post(f"{API}/jql/parse", {"queries": queries}, validation="strict").json()["queries"]
    assert [p.get("errors") for p in parsed] == [["Not able to sort using field 'nonsense'."]] * 2 + [None]
    assert "structure" in parsed[2]
    r = site.page(f"{run} ORDER BY nonsense")
    observe("search.unknown_sort_field", [r.status_code, len(r.json().get("issues", []))])


@pytest.mark.assumption("J-7")
def test_a_wrong_part_of_an_or(issues, finds, observe):
    rest = " OR issuetype IS NOT EMPTY"
    for condition in WRONG[:-1]:
        assert finds(condition + rest) == set(issues), condition
    observe("or.malformed_number_empties_all", finds(WRONG[-1] + rest) == set())


SYNTAX = [
    ("order = 1", "Expecting a field name but got 'order'. You must surround 'order' in quotation marks to use it as a field name."),
    ("status = Done Done", "Expecting either 'OR' or 'AND' but got 'Done'."),
    ('a = "x\\q"', "'\\q' is an illegal JQL escape sequence. The valid escape sequences are \\', \\\", \\t, \\n, \\r, \\\\, '\\ ' and \\uXXXX."),
]


@pytest.mark.assumption("J-12")
@pytest.mark.parametrize("condition,message", SYNTAX)
def test_a_syntax_error_is_a_400(site, condition, message):
    r = site.page(condition)
    assert r.status_code == 400 and r.json()["errorMessages"][0].startswith("Error in the JQL Query: " + message)


@pytest.mark.assumption("J-12")
def test_control_characters(site):
    for c in ("\t", "\x07"):
        assert site.page(f'summary ~ "a{c}b"').status_code == 400
    assert site.page('summary ~ "a\\tb"').status_code == 200


@pytest.mark.assumption("J-13")
def test_a_wrong_token_finds_nothing_without_an_error(site, run, issues):
    """The invented login never belongs to anybody; the real token is not used here."""
    with httpx.Client(base_url=site.url, auth=("nobody@example.com", "made-up"), timeout=60) as stranger:
        r = stranger.post(f"{API}/search/jql", json={"jql": site.guard.scope(run)})
        assert (r.status_code, r.json()) == (200, {"issues": [], "isLast": True})
        assert r.headers["X-Seraph-LoginReason"] == "AUTHENTICATED_FAILED"
        assert stranger.get(f"{API}/myself").status_code == 401
    r = httpx.get(f"{site.url}{API}/myself", headers={"Authorization": "Bearer made-up"}, timeout=60)
    assert r.status_code == 403


@pytest.mark.assumption("J-11")
def test_the_old_search_is_gone(site, run):
    assert site.get(f"{API}/search", jql=site.guard.scope(run)).status_code == 410


@pytest.mark.assumption("J-17")
def test_at_most_50_issues_are_reconciled(site, run):
    r = site.page(run, reconcileIssues=list(range(1, 52)))
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["The max number of issues to reconcile is 50."])


@pytest.mark.mock_only
@pytest.mark.assumption("J-28")
def test_an_unbounded_query_is_refused(site):
    """On a real site it would read other projects if the assumption were wrong."""
    r = site.http.post(f"{API}/search/jql", json={"jql": "ORDER BY key"})
    assert r.status_code == 400
