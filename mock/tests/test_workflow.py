"""Workflows per issue type: what can be reached from where, and what a transition takes."""

import pytest

from conftest import API

BUG = "Bug"


def create(client, issuetype=BUG, project="SUP"):
    r = client.post(f"{API}/issue", json={"fields": {"project": {"key": project}, "issuetype": {"name": issuetype}, "summary": "w"}})
    assert r.status_code == 201, r.text
    return f"{API}/issue/{r.json()['key']}"


def offered(client, url):
    r = client.get(f"{url}/transitions")
    assert r.status_code == 200, r.text
    return [(t["id"], t["name"], t["to"]["name"]) for t in r.json()["transitions"]]


def move(client, url, transition, **more):
    return client.post(f"{url}/transitions", json={"transition": {"id": transition}, **more})


def status(client, url):
    return client.get(url).json()["fields"]["status"]["name"]


@pytest.mark.assumption("J-140")
def test_a_bug_in_sup_cannot_jump_to_done(client):
    url = create(client)
    assert offered(client, url) == [("21", "In Progress", "In Progress")]
    r = move(client, url, "31")
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["Transition id '31' is not valid for this issue."])
    assert status(client, url) == "To Do"


@pytest.mark.assumption("J-140")
def test_two_ways_lead_to_done_and_one_back(client):
    url = create(client)
    assert move(client, url, "21").status_code == 204
    assert offered(client, url) == [("11", "To Do", "To Do"), ("31", "Close", "Done"), ("41", "Reject", "Done")]
    assert move(client, url, "21").status_code == 400  # it is there already
    assert move(client, url, "41").status_code == 204 and status(client, url) == "Done"
    assert offered(client, url) == [("11", "To Do", "To Do")]
    assert move(client, url, "31").status_code == 400
    assert move(client, url, "11").status_code == 204 and status(client, url) == "To Do"


@pytest.mark.assumption("J-140")
@pytest.mark.parametrize("issuetype,project", [("Task", "SUP"), ("Story", "SUP"), ("Bug", "DEV")])
def test_every_other_issue_goes_anywhere(client, issuetype, project):
    url = create(client, issuetype, project)
    assert offered(client, url) == [("11", "To Do", "To Do"), ("21", "In Progress", "In Progress"), ("31", "Done", "Done")]
    assert move(client, url, "31").status_code == 204 and status(client, url) == "Done"


def test_a_bug_outside_its_workflow_goes_anywhere(client, mock):
    """A status that a test added is no part of the rules."""
    url = create(client)
    key = url.rsplit("/", 1)[1]
    mock.post("/change", json={"add_status": "Triage", "issues": [key]}).raise_for_status()
    assert [i for i, _, _ in offered(client, url)] == ["11", "21", "31", "41"]


def names(answer):
    return {t["id"]: sorted(t.get("fields", {})) for t in answer}


@pytest.mark.assumption("J-141")
def test_the_screen_of_a_transition_to_done_holds_the_resolution(client):
    url = create(client)
    move(client, url, "21")
    plain = client.get(f"{url}/transitions").json()["transitions"]
    assert [t["hasScreen"] for t in plain] == [False, True, True] and all("fields" not in t for t in plain)
    r = client.get(f"{url}/transitions", params={"expand": "transitions.fields"})
    assert names(r.json()["transitions"]) == {"11": [], "31": ["resolution"], "41": ["resolution"]}
    resolution = r.json()["transitions"][1]["fields"]["resolution"]
    assert (resolution["required"], resolution["name"], resolution["key"], resolution["operations"]) == (
        False, "Resolution", "resolution", ["set"])
    assert [v["name"] for v in resolution["allowedValues"]] == ["Done", "Won't Do", "Duplicate", "Cannot Reproduce"]
    r = client.get(f"{url}/transitions", params={"expand": "nonsense"})
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["mock strict mode: unknown expand 'nonsense'"])


@pytest.mark.assumption("J-141")
def test_a_resolution_goes_with_the_transition(client):
    url = create(client, "Task")
    assert move(client, url, "31", fields={"resolution": {"name": "Won't Do"}}).status_code == 204
    f = client.get(url).json()["fields"]
    assert (f["status"]["name"], f["resolution"]["name"]) == ("Done", "Won't Do")
    log = client.get(f"{url}/changelog").json()["values"]
    assert [(i["field"], i["toString"]) for i in log[-1]["items"]] == [("resolution", "Won't Do"), ("status", "Done")]


@pytest.mark.assumption("J-141")
@pytest.mark.parametrize("transition,fields,errors", [
    ("21", {"resolution": {"name": "Done"}},
     {"resolution": "Field 'resolution' cannot be set. It is not on the appropriate screen, or unknown."}),
    ("31", {"summary": "x"}, {"summary": "Field 'summary' cannot be set. It is not on the appropriate screen, or unknown."}),
    ("31", {"resolution": {"name": "Nope"}}, {"resolution": "The resolution selected is invalid."})])
def test_a_transition_refuses_what_is_not_on_its_screen(client, transition, fields, errors):
    url = create(client, "Task")
    r = move(client, url, transition, fields=fields)
    assert (r.status_code, r.json()["errors"]) == (400, errors)
    assert status(client, url) == "To Do"


@pytest.mark.assumption("J-142")
def test_a_field_can_be_required(client, mock):
    mock.post("/config", json={"required_in_transition": {"41": ["resolution", "assignee"]}}).raise_for_status()
    url = create(client)
    move(client, url, "21")
    r = client.get(f"{url}/transitions", params={"expand": "transitions.fields"}).json()["transitions"]
    assert {n: f["required"] for n, f in r[2]["fields"].items()} == {"resolution": True, "assignee": True}
    assert r[1]["fields"]["resolution"]["required"] is False
    r = move(client, url, "41", fields={"assignee": None})
    assert (r.status_code, r.json()["errors"]) == (400, {"resolution": "Resolution is required.", "assignee": "Assignee is required."})
    assert status(client, url) == "In Progress"
    r = move(client, url, "41", fields={"resolution": {"name": "Duplicate"}, "assignee": {"accountId": "712020:a0000005"}})
    assert r.status_code == 204, r.text
    f = client.get(url).json()["fields"]
    assert (f["resolution"]["name"], f["assignee"]["displayName"]) == ("Duplicate", "Priya Raman")
    r = mock.post("/config", json={"required_in_transition": {"41": ["nonsense"]}})
    assert r.status_code == 400


def test_strict_mode_refuses_unknown_members_of_a_transition(client):
    url = create(client, "Task")
    r = move(client, url, "31", historyMetadata={})
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["mock strict mode: unknown member 'historyMetadata'"])


@pytest.mark.assumption("J-121")
def test_a_bulk_fetch_brings_the_transitions(client):
    bug, task = create(client), create(client, "Task")
    keys = [u.rsplit("/", 1)[1] for u in (bug, task)]

    def fetch(expand):
        r = client.post(f"{API}/issue/bulkfetch", json={"issueIdsOrKeys": keys, "fields": ["status"], "expand": expand})
        assert r.status_code == 200, r.text
        return r.json()["issues"]
    first, second = fetch(["transitions"])
    assert [t["id"] for t in first["transitions"]] == ["21"] and [t["id"] for t in second["transitions"]] == ["11", "21", "31"]
    assert "fields" not in second["transitions"][2]
    assert sorted(fetch(["transitions.fields"])[1]["transitions"][2]["fields"]) == ["resolution"]
    assert all("transitions" not in i for i in fetch([]))
    r = client.post(f"{API}/issue/bulkfetch",
                    json={"issueIdsOrKeys": [str(i) for i in range(101)], "fields": ["summary"], "expand": ["transitions.fields"]})
    assert r.status_code == 400
