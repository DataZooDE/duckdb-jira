"""J-1 .. J-7, J-11 .. J-13, J-17, J-20, J-28: how the search answers."""

from __future__ import annotations

import datetime as dt
from zoneinfo import ZoneInfo

import httpx
import pytest

from jira_site import API, seconds_until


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
    assert pages[0] == pages[1] == sorted(issues, key=int)[40:80]
    for other, bad in ((run, token), (jql, "made-up")):
        r = site.page(other, nextPageToken=bad)
        assert (r.status_code, r.json()["errorMessages"]) == (400, ["The provided next page token is invalid or expired."])


@pytest.mark.assumption("J-20")
def test_paging_while_an_issue_is_created(site, run, issues, writable):
    """The rows that were there are neither lost nor repeated, whichever way the pages are sorted."""
    orders = {order: site.page(f"{run} ORDER BY {order}", maxResults=60).json() for order in ("id", "created DESC")}
    new = writable.create("created between two pages")
    try:
        seconds_until(lambda: site.ids(f'key = "{new["key"]}"'))
        for order, page in orders.items():
            seen, token = [i["id"] for i in page["issues"]], page["nextPageToken"]
            while token:
                page = site.page(f"{run} ORDER BY {order}", maxResults=60, nextPageToken=token).json()
                seen += [i["id"] for i in page["issues"]]
                token = page.get("nextPageToken")
            assert len(seen) == len(set(seen)) and set(issues) <= set(seen), order
    finally:
        assert writable.delete(new["id"]) == 204
    seconds_until(lambda: new["id"] not in site.ids(run))  # the other tests count this run's issues


@pytest.mark.assumption("J-4")
def test_id_ranges(site, run, issues, finds, observe):
    ids = sorted(issues, key=int)
    a, b = ids[30], ids[70]
    parts = [finds(f"id < {a}"), finds(f"id >= {a} AND id < {b}"), finds(f"id >= {b}")]
    assert [len(p) for p in parts] == [30, 40, len(ids) - 70] and set().union(*parts) == set(ids)
    assert site.ids(run + " ORDER BY id") == ids
    observe("id.bound_must_exist", finds("id >= 1") == set())
    observe("id.quoted_bound", len(finds(f'id >= "{a}"')) == len(ids) - 30)


@pytest.mark.assumption("J-5")
def test_created_ranges(site, issues, finds):
    """Whole minutes in the user's zone split the issues completely and without overlap; the seconds decide on which side."""
    zone = ZoneInfo(site.time_zone)
    for field in ("created", "updated"):
        times = {i: dt.datetime.fromisoformat(f[field]) for i, f in issues.items()}
        middle = sorted(times.values())[len(times) // 2].astimezone(zone).replace(second=0, microsecond=0)
        for minutes in (0, 1):
            bound = middle + dt.timedelta(minutes=minutes)
            literal = bound.strftime("%Y-%m-%d %H:%M")
            after = {i for i, t in times.items() if t >= bound}
            assert finds(f'{field} >= "{literal}"') == after
            assert finds(f'{field} < "{literal}"') == set(issues) - after
            assert finds(f'{field} <= "{literal}"') == {i for i, t in times.items() if t <= bound}
    assert finds('created >= "0001-01-01"') == set(issues)
    assert finds('created >= "9999-12-31 23:59"') == set()


WRONG = ["nonsense = 1", 'summary = "x"', 'created >= "2026-02-30"', 'created >= "2026-01-05 10:30:45"', "id >= 1",
         'status = "Nope"', 'project = "NOPE9"', "id = 99999999", 'cf[10016] = "x"']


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
