"""J-53, J-63: the links between issues, and what the history says about them."""

from __future__ import annotations

import pytest

from jira_site import API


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
