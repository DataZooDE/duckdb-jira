"""Writes as a site answered them on 2026-12-25 (J-121 to J-126)."""

import httpx
import pytest

from conftest import ADMIN, API

GONE = "Issue does not exist or you do not have permission to see it."


def create(client, issuetype="Task", **fields):
    r = client.post(f"{API}/issue", json={"fields": {"project": {"key": "SUP"}, "issuetype": {"name": issuetype},
                                                     "summary": "m", **fields}})
    assert r.status_code == 201, r.text
    return f"{API}/issue/{r.json()['key']}"


def fields(client, url):
    return client.get(url).json()["fields"]


def move(client, url, transition, **more):
    return client.post(f"{url}/transitions", json={"transition": {"id": transition}, **more})


@pytest.mark.assumption("J-122")
def test_a_transition_without_a_screen_refuses_the_resolution(client):
    url = create(client)
    offered = client.get(f"{url}/transitions", params={"expand": "transitions.fields"}).json()["transitions"]
    assert [(t["hasScreen"], t["fields"]) for t in offered] == [(False, {})] * 3
    r = move(client, url, "31", fields={"resolution": {"name": "Won't Do"}})
    assert (r.status_code, r.json()["errors"]) == (
        400, {"resolution": "Field 'resolution' cannot be set. It is not on the appropriate screen, or unknown."})
    assert fields(client, url)["status"]["name"] == "To Do"
    assert move(client, url, "31").status_code == 204
    assert fields(client, url)["resolution"]["name"] == "Done"


@pytest.mark.assumption("J-122")
def test_an_edit_stores_the_resolution_and_the_transition_again_is_accepted(client):
    url = create(client)
    move(client, url, "31")
    r = client.put(url, params={"returnIssue": "true"}, json={"fields": {"resolution": {"name": "Won't Do"}}})
    assert (r.status_code, r.json()["fields"]["resolution"]["name"]) == (200, "Won't Do")
    before = fields(client, url)
    assert move(client, url, "31").status_code == 204
    after = fields(client, url)
    assert after["resolution"]["name"] == "Won't Do"
    assert after["updated"] > before["updated"]  # measured on 2026-12-25
    r = client.put(url, json={"fields": {"resolution": {"name": "Nope"}}})
    assert (r.status_code, r.json()["errors"]) == (400, {"resolution": "The resolution selected is invalid."})


@pytest.mark.assumption("J-121")
def test_a_bulk_fetch_brings_no_fields_of_transitions(client):
    key = create(client).rsplit("/", 1)[1]
    ask = {"issueIdsOrKeys": [key], "fields": ["status"], "expand": ["transitions.fields"]}
    r = client.post(f"{API}/issue/bulkfetch", json=ask)
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["mock strict mode: unknown expand 'transitions.fields'"])


@pytest.mark.assumption("J-123")
def test_the_words_for_a_sub_task_and_an_epic_that_goes(client):
    parent = create(client)
    key = parent.rsplit("/", 1)[1]
    create(client, "Sub-task", parent={"key": key})
    r = client.delete(parent)
    assert r.json()["errorMessages"] == [f"The issue '{key}' has subtasks.  You must specify the 'deleteSubtasks' parameter to "
                                         "delete this issue and all its subtasks."]
    epic = create(client, "Epic")
    story = create(client, "Story", parent={"key": epic.rsplit("/", 1)[1]})
    assert client.delete(epic).status_code == 204
    assert "parent" not in fields(client, story) or fields(client, story)["parent"] is None
    assert client.delete(epic).json()["errorMessages"] == [GONE]


@pytest.mark.assumption("J-124")
@pytest.mark.parametrize("method,sub,body", [
    ("PUT", "", {"fields": {"summary": "x"}}), ("DELETE", "", None), ("POST", "/comment", {"body": {}}),
    ("POST", "/transitions", {"transition": {"id": "31"}}), ("POST", "/worklog", {"timeSpentSeconds": 60})])
def test_a_wrong_token_finds_no_issue_to_write(base_url, method, sub, body):
    with httpx.Client(base_url=base_url, auth=(ADMIN[0], "wrong")) as wrong:
        r = wrong.request(method, f"{API}/issue/SUP-2{sub}", json=body)
    assert (r.status_code, r.json()["errorMessages"]) == (404, [GONE])
    assert r.headers["X-Seraph-LoginReason"] == "AUTHENTICATED_FAILED" and "X-AACCOUNTID" not in r.headers


@pytest.mark.assumption("J-124")
def test_a_wrong_token_creates_nothing_and_the_error_names_the_project(base_url, search):
    one = {"fields": {"project": {"key": "SUP"}, "issuetype": {"name": "Task"}, "summary": "from nobody"}}
    with httpx.Client(base_url=base_url, auth=(ADMIN[0], "wrong")) as wrong:
        r = wrong.post(f"{API}/issue/bulk", json={"issueUpdates": [one, one]})
    assert r.status_code == 400 and r.json()["issues"] == []
    assert [(e["failedElementNumber"], e["elementErrors"]["errors"]) for e in r.json()["errors"]] == [
        (n, {"project": "valid project is required"}) for n in (0, 1)]
    assert r.headers["X-Seraph-LoginReason"] == "AUTHENTICATED_FAILED" and "X-AACCOUNTID" not in r.headers
    assert search('summary ~ "from nobody"') == []


@pytest.mark.assumption("J-125")
def test_a_list_is_no_sprint(client):
    url = create(client)
    r = client.put(url, json={"fields": {"customfield_10020": [2]}})
    assert (r.status_code, r.json()["errors"]) == (400, {"customfield_10020": "The Sprint (id) must be a number"})
    assert client.put(url, json={"fields": {"customfield_10020": 2}}).status_code == 204
    assert [s["id"] for s in fields(client, url)["customfield_10020"]] == [2]
    assert client.put(url, json={"fields": {"customfield_10020": None}}).status_code == 204


def test_a_removed_link_moves_both_ends(client, mock):
    before = [fields(client, f"{API}/issue/{k}")["updated"] for k in ("DEV-4", "DEV-6")]
    mock.post("/change", json={"delete_link": "DEV-4", "to": "DEV-6"}).raise_for_status()
    after = [fields(client, f"{API}/issue/{k}")["updated"] for k in ("DEV-4", "DEV-6")]
    assert all(a > b for a, b in zip(after, before))


@pytest.mark.assumption("J-126")
def test_permissions_by_the_id_of_a_project(client):
    r = client.get(f"{API}/mypermissions", params={"projectId": "10001", "permissions": "ADMINISTER_PROJECTS"})
    assert r.status_code == 200 and r.json()["permissions"]["ADMINISTER_PROJECTS"]["havePermission"]


EMPTY = {"type": "doc", "version": 1, "content": []}


@pytest.mark.assumption("J-130")
def test_a_create_refuses_a_null_priority(client):
    new = {"project": {"key": "SUP"}, "issuetype": {"name": "Task"}, "summary": "m", "priority": None}
    r = client.post(f"{API}/issue", json={"fields": new})
    assert (r.status_code, r.json()["errors"]) == (400, {"priority": "Specify the Priority (name) in the string format"})
    r = client.post(f"{API}/issue/bulk", json={"issueUpdates": [{"fields": new}]})
    assert (r.status_code, list(r.json()["errors"][0]["elementErrors"]["errors"])) == (400, ["priority"])


@pytest.mark.assumption("J-131")
def test_a_create_stores_an_empty_document_as_null(client):
    assert fields(client, create(client, description=EMPTY))["description"] is None


@pytest.mark.assumption("J-131")
def test_an_edit_to_nothing_gives_an_empty_document(client):
    full = {"type": "doc", "version": 1, "content": [{"type": "paragraph", "content": [{"type": "text", "text": "x"}]}]}
    url = create(client)
    for nothing in (None, EMPTY):
        assert client.put(url, json={"fields": {"description": full}}).status_code == 204
        assert client.put(url, json={"fields": {"description": nothing}}).status_code == 204
        assert fields(client, url)["description"] == EMPTY
    assert client.put(url, json={"fields": {"description": ""}}).status_code == 400
