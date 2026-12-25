"""J-72 to J-76: what jira_sync takes for granted about `updated`, the site's clock and the two proofs of a deletion.

The guard allows no edit or deletion of a comment or worklog and no removal of a link on a real site, so those parts run
on the mock alone, through its control endpoint; there they were measured by hand (docs/assumptions.md).
"""

from __future__ import annotations

import datetime as dt
from contextlib import contextmanager
from email.utils import parsedate_to_datetime

import pytest

from jira_site import API, STABLE, settle


def updated(s, issue: str) -> dt.datetime:
    r = s.get(f"{API}/issue/{issue}", fields="updated")
    assert r.status_code == 200, r.status_code
    return dt.datetime.fromisoformat(r.json()["fields"]["updated"])


def links(s, issue: str) -> list[dict]:
    r = s.get(f"{API}/issue/{issue}", fields="issuelinks")
    assert r.status_code == 200, r.status_code
    return r.json()["fields"]["issuelinks"]


def link(s, source: dict, target: dict) -> None:
    r = s.post(f"{API}/issueLink", {"type": {"name": "Blocks"}, "inwardIssue": {"key": source["key"]},
                                    "outwardIssue": {"key": target["key"]}})
    assert r.status_code == 201, r.status_code


def change(s, what: dict) -> None:
    """What the guard does not allow on a real site: the mock's control endpoint, never sent anywhere else."""
    assert s.is_mock
    assert s.http.post("/__mock/change", json=what).status_code == 200


@contextmanager
def lagging_search(s):
    """The mock's search is up to date at once, which would prove nothing about reading past the index."""
    if s.is_mock:
        assert s.http.post("/__mock/config", json={"index_lag": 30}).status_code == 200
    try:
        yield
    finally:
        if s.is_mock:
            s.http.post("/__mock/config", json={"index_lag": 0})


def searched(s, jql: str, **more) -> list[str]:
    r = s.page(jql, fields=["id"], maxResults=100, **more)
    assert r.status_code == 200, r.status_code
    assert not r.json().get("nextPageToken")
    return sorted(i["id"] for i in r.json()["issues"])


@pytest.mark.mock_only
@pytest.mark.assumption("J-72")
@pytest.mark.parametrize("what", ["comment", "worklog"])
def test_editing_and_deleting_a_child_move_updated(writable, what):
    s = writable
    issue = s.create(f"its {what} changes")
    body = ({"body": {"type": "doc", "version": 1, "content": []}} if what == "comment" else {"timeSpentSeconds": 60})
    r = s.post(f"{API}/issue/{issue['id']}/{what}", body, **({"notifyUsers": "false"} if what == "worklog" else {}))
    assert r.status_code == 201, r.status_code
    seen = [updated(s, issue["id"])]
    for verb in ("edit", "delete"):
        more = {} if verb == "delete" else {"body": "edited"} if what == "comment" else {"seconds": 120}
        change(s, {f"{verb}_{what}": issue["id"], "id": r.json()["id"], **more})
        seen.append(updated(s, issue["id"]))
    assert seen[0] < seen[1] < seen[2]
    assert s.delete(issue["id"]) == 204


@pytest.mark.mock_only
@pytest.mark.assumption("J-73")
def test_removing_a_link_moves_both_ends(writable):
    s = writable
    one, other = s.create("linked for a while"), s.create("to this one")
    link(s, one, other)
    before = [updated(s, i["id"]) for i in (one, other)]
    change(s, {"delete_link": one["id"], "to": other["id"]})
    assert links(s, one["id"]) == [] and links(s, other["id"]) == []
    assert [updated(s, i["id"]) > b for i, b in zip((one, other), before)] == [True, True]
    assert [s.delete(i["id"]) for i in (one, other)] == [204, 204]


@pytest.mark.assumption("J-73")
def test_deleting_the_other_end_of_a_link_does_not_move_updated(writable, observe):
    s = writable
    stays, goes = s.create("stays"), s.create("is deleted")
    link(s, stays, goes)
    before = updated(s, stays["id"])
    assert len(links(s, stays["id"])) == 1
    assert s.delete(goes["id"]) == 204
    settle(lambda: links(s, stays["id"]) == [], 1.0 if s.is_mock else STABLE)
    moved = updated(s, stays["id"]) > before
    observe("sync.deleting_the_other_end_moves_updated", moved)
    assert not moved
    assert s.delete(stays["id"]) == 204


@pytest.mark.assumption("J-74")
def test_updated_lies_between_the_dates_of_the_answers_around_an_edit(writable):
    """`Date` has whole seconds: it is cut, so an `updated` of the same second is not before it."""
    s = writable
    issue = s.create("edited between two looks at the clock")

    def clock() -> dt.datetime:
        r = s.get(f"{API}/myself")
        assert r.status_code == 200, r.status_code
        return parsedate_to_datetime(r.headers["Date"])

    for n in range(3):
        before = clock()
        s.edit(issue["id"], summary=f"edited {n}")
        at = updated(s, issue["id"])
        after = clock()
        assert before <= at < after + dt.timedelta(seconds=1), n
    assert s.delete(issue["id"]) == 204


@pytest.mark.assumption("J-75")
def test_a_deleted_issue_is_in_neither_proof_and_in_no_error(writable, run, observe):
    s = writable
    gone, stays = s.create("about to be deleted"), s.create("stays")
    both = [gone["id"], stays["id"]]
    query = f"{run} AND id IN ({', '.join(both)})"  # of the whole suite there are more issues than one page holds
    settle(lambda: set(both) <= set(searched(s, query)), 1.0 if s.is_mock else STABLE)
    with lagging_search(s):
        assert s.delete(gone["id"]) == 204
        r = s.post(f"{API}/issue/bulkfetch", {"issueIdsOrKeys": both, "fields": ["project"]})
        assert r.status_code == 200, r.status_code
        assert [i["id"] for i in r.json()["issues"]] == [stays["id"]]
        assert not r.json().get("issueErrors")
        found = searched(s, query, reconcileIssues=[int(i) for i in both])
        assert gone["id"] not in found and stays["id"] in found
        observe("sync.deleted_is_left_out_of_bulkfetch_and_reconciled_search_without_an_error", True)
    assert s.delete(stays["id"]) == 204


@pytest.mark.assumption("J-76")
def test_a_reconciled_search_sees_at_once_that_an_issue_left_the_query(writable, run, observe):
    s = writable
    mark = f"{s.run_label}-sync"
    made = [s.create(f"may leave the query {n}", labels=(mark,)) for n in range(6)]
    ids = sorted(i["id"] for i in made)
    query = f'{run} AND labels = "{mark}" AND id IN ({", ".join(ids)})'
    settle(lambda: searched(s, query) == ids, 1.0 if s.is_mock else STABLE)
    with lagging_search(s):
        leaving = ids[:3]
        for issue in leaving:
            s.edit(issue, labels=["duckdb-jira-test", s.run_label])
        lagging = searched(s, query)
        reconciled = searched(s, query, reconcileIssues=[int(i) for i in ids])
        assert reconciled == ids[3:]
    observe("env.sync.issues_that_left_and_were_still_listed_without_reconcile", len(set(lagging) & set(leaving)))
    if s.is_mock:
        assert lagging == ids  # or the mock shows nothing here
    assert {s.delete(i) for i in ids} == {204}
