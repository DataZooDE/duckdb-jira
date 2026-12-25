"""J-53, J-63, J-66, J-67, J-69: the links between issues, and what the history says about them."""

from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor

import pytest

from jira_site import API, MAX_REQUESTS, STABLE, settle


@pytest.mark.assumption("J-53")
@pytest.mark.assumption("J-63")
def test_a_link_names_the_other_end_and_is_in_both_histories(writable, observe):
    s = writable
    source, target = s.create("blocks the other"), s.create("is blocked")
    both = [source["id"], target["id"]]

    def updated(issue):
        return s.get(f"{API}/issue/{issue}", fields="updated").json()["fields"]["updated"]

    before = [updated(i) for i in both]
    r = s.post(f"{API}/issueLink", {"type": {"name": "Blocks"}, "inwardIssue": {"key": source["key"]},
                                    "outwardIssue": {"key": target["key"]}})
    assert r.status_code == 201
    observe("links.move_updated_of_source_and_target", [updated(i) > b for i, b in zip(both, before)])

    ends = [s.get(f"{API}/issue/{i}", fields="issuelinks").json()["fields"]["issuelinks"] for i in both]
    (at_source,), (at_target,) = ends
    assert at_source["id"] == at_target["id"] and at_source["type"] == at_target["type"]
    assert (at_source["type"]["name"], at_source["type"]["outward"]) == ("Blocks", "blocks")
    assert at_source["outwardIssue"]["key"] == target["key"] and "inwardIssue" not in at_source
    assert at_target["inwardIssue"]["key"] == source["key"] and "outwardIssue" not in at_target
    assert set(at_source["outwardIssue"]["fields"]) == {"summary", "status", "priority", "issuetype"}
    fetched = s.post(f"{API}/issue/bulkfetch", {"issueIdsOrKeys": both, "fields": ["issuelinks"]}).json()["issues"]
    observe("links.same_in_bulkfetch",
            [i["fields"]["issuelinks"] for i in sorted(fetched, key=lambda i: both.index(i["id"]))] == ends)

    def items(ids):
        logs = s.post(f"{API}/changelog/bulkfetch", {"issueIdsOrKeys": ids}).json()["issueChangeLogs"]
        return {log["issueId"]: [i for h in log["changeHistories"] for i in h["items"]] for log in logs}

    seen = items(both)
    for me, other, phrase in ((source, target, "blocks"), (target, source, "is blocked by")):
        assert seen[me["id"]] == [{"field": "Link", "fieldtype": "jira", "to": other["key"],
                                   "toString": f"This work item {phrase} {other['key']}"}]
    assert s.delete(source["id"]) == 204
    observe("links.history_entries_after_the_other_end_is_deleted", len(items([target["id"]]).get(target["id"], [])))
    assert s.delete(target["id"]) == 204


def linked(s, issue):
    return s.get(f"{API}/issue/{issue}", fields="issuelinks").json()["fields"]["issuelinks"]


def link(s, kind, source, target):
    return s.post(f"{API}/issueLink", {"type": {"name": kind}, "inwardIssue": {"key": source["key"]},
                                       "outwardIssue": {"key": target["key"]}})


@pytest.mark.assumption("J-66")
def test_a_bulk_fetch_of_links_takes_100_issues(writable):
    """More are refused, as for comments; the other fields with this limit are attachment, votes, watches and worklog."""
    s = writable
    pair = [s.create("linked, asked for often"), s.create("the other end")]
    assert link(s, "Blocks", *pair).status_code == 201
    ids = [issue["id"] for issue in pair]

    def fetch(n, *fields):  # repeated ids count (J-24)
        return s.post(f"{API}/issue/bulkfetch", {"issueIdsOrKeys": (ids * 51)[:n], "fields": list(fields)})

    r = fetch(100, "issuelinks")
    assert r.status_code == 200, r.status_code
    assert sorted((i["id"], len(i["fields"]["issuelinks"])) for i in r.json()["issues"]) == sorted((i, 1) for i in ids)
    known = {f["id"] for f in s.get(f"{API}/field").json()}
    limited = known & {"attachment", "comment", "issuelinks", "votes", "watches", "worklog"}
    assert "issuelinks" in limited
    assert {f: fetch(101, f).status_code for f in sorted(limited)} == dict.fromkeys(sorted(limited), 400)
    assert fetch(101, "summary", "subtasks", "parent").status_code == 200
    assert [s.delete(i) for i in ids] == [204, 204]


@pytest.mark.assumption("J-67")
def test_an_issue_brings_all_its_links(writable):
    s = writable
    made = []
    for numbers in (range(50), range(50, 61)):
        r = s.create_many([s.fields(f"one of many links {n}") for n in numbers])
        assert r.status_code == 201, r.status_code
        made += [{"id": i["id"], "key": i["key"]} for i in r.json()["issues"]]
    hub, others = made[0], made[1:]
    assert len(others) == 60
    with ThreadPoolExecutor(MAX_REQUESTS) as pool:
        assert set(pool.map(lambda other: link(s, "Relates", hub, other).status_code, others)) == {201}

    def keys(issue):
        return sorted(end["key"] for entry in issue["fields"]["issuelinks"]
                      for name, end in entry.items() if name in ("inwardIssue", "outwardIssue"))

    wanted = sorted(other["key"] for other in others)
    fetched = s.post(f"{API}/issue/bulkfetch", {"issueIdsOrKeys": [hub["id"]], "fields": ["issuelinks"]}).json()["issues"]
    assert keys(fetched[0]) == wanted

    def in_a_search():
        found = s.page(f"id = {hub['id']}", fields=["issuelinks"]).json()["issues"]
        return len(found) == 1 and keys(found[0]) == wanted

    settle(in_a_search, 1.0 if s.is_mock else STABLE)
    with ThreadPoolExecutor(MAX_REQUESTS) as pool:
        assert set(pool.map(s.delete, (i["id"] for i in made))) == {204}


@pytest.mark.assumption("J-69")
def test_no_link_to_itself_and_two_of_different_type_between_two_issues(writable):
    s = writable
    one, other = s.create("linked twice"), s.create("to this one")
    assert link(s, "Blocks", one, one).status_code in (400, 404)
    assert linked(s, one["id"]) == []
    assert [link(s, kind, one, other).status_code for kind in ("Blocks", "Relates")] == [201, 201]
    at_one, at_other = linked(s, one["id"]), linked(s, other["id"])
    assert sorted((e["type"]["name"], e["outwardIssue"]["key"]) for e in at_one) == [("Blocks", other["key"]), ("Relates", other["key"])]
    assert sorted(e["id"] for e in at_one) == sorted(e["id"] for e in at_other) and len({e["id"] for e in at_one}) == 2
    assert [s.delete(i["id"]) for i in (one, other)] == [204, 204]
