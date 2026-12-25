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


@pytest.mark.assumption("J-72")
def test_a_bug_in_sup_cannot_jump_to_done(client):
    url = create(client)
    assert offered(client, url) == [("21", "In Progress", "In Progress")]
    r = move(client, url, "31")
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["Transition id '31' is not valid for this issue."])
    assert status(client, url) == "To Do"


@pytest.mark.assumption("J-72")
def test_two_ways_lead_to_done_and_one_back(client):
    url = create(client)
    assert move(client, url, "21").status_code == 204
    assert offered(client, url) == [("11", "To Do", "To Do"), ("31", "Close", "Done"), ("41", "Reject", "Done")]
    assert move(client, url, "21").status_code == 400  # it is there already
    assert move(client, url, "41").status_code == 204 and status(client, url) == "Done"
    assert offered(client, url) == [("11", "To Do", "To Do")]
    assert move(client, url, "31").status_code == 400
    assert move(client, url, "11").status_code == 204 and status(client, url) == "To Do"


@pytest.mark.assumption("J-72")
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
