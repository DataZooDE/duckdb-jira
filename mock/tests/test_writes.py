"""Creates, edits, deletes, transitions, comments, worklogs, changelogs, and issues read by id."""

import pytest

from conftest import API

DOC = {"type": "doc", "version": 1, "content": [{"type": "paragraph", "content": [{"type": "text", "text": "Prüfen ✅"}]}]}


def new(summary="Neue Pumpe", project="SUP", issuetype="Task", **fields):
    return {"fields": {"project": {"key": project}, "issuetype": {"name": issuetype}, "summary": summary, **fields}}


def create(client, **fields):
    r = client.post(f"{API}/issue", json=new(**fields))
    assert r.status_code == 201, r.text
    return r.json()


def read(client, key, **params):
    r = client.get(f"{API}/issue/{key}", params=params)
    assert r.status_code == 200
    return r.json()["fields"]


def test_create_and_read_back(client):
    fields = {"description": DOC, "labels": ["leak"], "priority": {"name": "High"}, "duedate": "2026-07-01",
              "customfield_10016": 2.5, "customfield_10030": {"value": "Gold"}, "customfield_10038": "R-290",
              "customfield_10031": [{"value": "APAC"}, {"value": "EMEA"}], "customfield_10034": "2026-07-01T10:00:00.000+0200",
              "assignee": {"accountId": "712020:a0000005"}, "parent": {"key": "SUP-1"}}
    made = create(client, issuetype="Sub-task", **fields)
    assert set(made) == {"id", "key", "self"} and made["key"] == "SUP-41"
    f = read(client, made["key"])
    assert f["description"] == DOC and f["labels"] == ["leak"] and f["priority"]["name"] == "High"
    assert (f["duedate"], f["customfield_10016"], f["customfield_10030"]["value"]) == ("2026-07-01", 2.5, "Gold")
    assert [o["value"] for o in f["customfield_10031"]] == ["APAC", "EMEA"]
    assert f["customfield_10034"] == "2026-07-01T10:00:00.000+0200"
    assert (f["assignee"]["displayName"], f["parent"]["key"]) == ("Priya Raman", "SUP-1")
    assert (f["status"]["name"], f["reporter"]["displayName"], f["resolution"]) == ("To Do", "Mara Lindqvist", None)


INVALID = [
    (new(summary=""), {"summary": "Summary is required."}),
    (new(issuetype="Nope"), {"issuetype": "Specify a valid issue type"}),
    (new(description="plain"), {"description": "The field value is not valid Atlassian Document Format (ADF) content."}),
    (new(customfield_10042=1), {"customfield_10042": "Field 'customfield_10042' cannot be set. It is not on the appropriate screen, or unknown."}),
    (new(nonsense=1), {"nonsense": "Field 'nonsense' cannot be set. It is not on the appropriate screen, or unknown."}),
    (new(customfield_10016="x"), {"customfield_10016": "Operation value must be a number"}),
    (new(customfield_10030={"value": "Iron"}), {"customfield_10030": "Option value 'Iron' is not valid"}),
    (new(labels=["two words"]), {"labels": "The label 'two words' contains spaces which is invalid."}),
    (new(duedate="soon"), {"duedate": "Operation value must be a string in the format \"yyyy-MM-dd\""}),
    (new(issuetype="Sub-task"), {"parent": "Issue type is a sub-task but parent issue key or id not specified."}),
]


@pytest.mark.assumption("J-25")
@pytest.mark.parametrize("body,errors", INVALID, ids=lambda x: next(iter(x)) if isinstance(x, dict) else None)
def test_an_invalid_create_names_the_field(client, body, errors):
    r = client.post(f"{API}/issue", json=body)
    assert (r.status_code, r.json()["errors"]) == (400, errors)


@pytest.mark.assumption("J-18")
def test_bulk_create_keeps_what_is_valid(client):
    updates = [new("ok 1"), new(""), new("ok 2"), new("bad", issuetype="Nope")]
    r = client.post(f"{API}/issue/bulk", json={"issueUpdates": updates})
    assert r.status_code == 201
    assert [i["key"] for i in r.json()["issues"]] == ["SUP-41", "SUP-42"]
    assert r.json()["errors"] == [
        {"status": 400, "failedElementNumber": 1, "elementErrors": {
            "errorMessages": ["Summary: Summary is required."], "errors": {"summary": "Summary is required."}}},
        {"status": 400, "failedElementNumber": 3, "elementErrors": {
            "errorMessages": [], "errors": {"issuetype": "Specify a valid issue type"}}}]
    assert read(client, "SUP-42")["summary"] == "ok 2"
    r = client.post(f"{API}/issue/bulk", json={"issueUpdates": [new(""), new("")]})
    assert r.status_code == 400 and r.json()["issues"] == [] and len(r.json()["errors"]) == 2
    r = client.post(f"{API}/issue/bulk", json={"issueUpdates": [new()] * 51})
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["No more than 50 issues can be created in a single request."])


def test_edit(client):
    before = read(client, "SUP-2")
    r = client.put(f"{API}/issue/SUP-2", json={"fields": {"summary": "Neu", "labels": [], "assignee": None, "description": None}},
                   params={"notifyUsers": "false"})
    assert (r.status_code, r.content) == (204, b"")
    after = read(client, "SUP-2")
    assert (after["summary"], after["labels"], after["assignee"], after["description"]) == (
        "Neu", [], None, {"type": "doc", "version": 1, "content": []})  # J-131
    assert after["updated"] > before["updated"] and after["status"] == before["status"]
    assert client.put(f"{API}/issue/SUP-2", json={"fields": {"status": {"name": "Done"}}}).status_code == 400
    assert client.put(f"{API}/issue/SUP-99999", json={"fields": {}}).status_code == 404


@pytest.mark.assumption("J-27")
def test_a_hidden_issue_is_not_found(agent):
    for method in ("GET", "PUT", "DELETE"):
        r = agent.request(method, f"{API}/issue/HR-1", json={"fields": {}})
        assert (r.status_code, r.json()["errorMessages"]) == (404, ["Issue does not exist or you do not have permission to see it."])
    r = agent.post(f"{API}/issue", json=new(project="HR"))
    assert (r.status_code, r.json()["errors"]) == (400, {"project": "valid project is required"})


def test_delete(client):
    assert client.delete(f"{API}/issue/SUP-3").status_code == 204
    assert client.get(f"{API}/issue/SUP-3").status_code == 404
    r = client.delete(f"{API}/issue/DEV-4")  # has a sub-task
    assert r.status_code == 400 and "subtasks" in r.json()["errorMessages"][0]
    assert client.delete(f"{API}/issue/DEV-4", params={"deleteSubtasks": "true"}).status_code == 204
    assert client.get(f"{API}/issue/DEV-5").status_code == 404


def test_a_user_without_the_right_cannot_delete(agent):
    r = agent.delete(f"{API}/issue/SUP-1")
    assert (r.status_code, r.json()["errorMessages"]) == (403, ["You do not have permission to delete issues in this project."])


@pytest.mark.assumption("J-23")
def test_transitions_change_status_and_resolution(client):
    made = create(client)
    url = f"{API}/issue/{made['key']}/transitions"
    offered = client.get(url).json()["transitions"]
    assert [(t["id"], t["name"], t["to"]["name"]) for t in offered] == [
        ("11", "To Do", "To Do"), ("21", "In Progress", "In Progress"), ("31", "Done", "Done")]
    r = client.post(url, json={"transition": {"id": "31"}})
    assert (r.status_code, r.content) == (204, b"")
    f = read(client, made["key"])
    assert (f["status"]["name"], f["resolution"]["name"]) == ("Done", "Done") and f["resolutiondate"]
    client.post(url, json={"transition": {"id": "11"}})
    f = read(client, made["key"])
    assert (f["status"]["name"], f["resolution"], f["resolutiondate"]) == ("To Do", None, None)
    r = client.post(url, json={"transition": {"id": "999"}})
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["Transition id '999' is not valid for this issue."])


@pytest.mark.assumption("J-22")
def test_changelog_in_both_shapes(client):
    made = create(client, summary="alt")
    client.put(f"{API}/issue/{made['key']}", json={"fields": {"summary": "neu ü", "duedate": "2026-08-01"}})
    client.post(f"{API}/issue/{made['key']}/transitions", json={"transition": {"id": "31"}})
    log = client.get(f"{API}/issue/{made['key']}/changelog").json()
    assert (log["total"], log["isLast"]) == (2, True)
    first, second = log["values"]
    assert first["items"][0] == {"field": "summary", "fieldtype": "jira", "fieldId": "summary", "from": None,
                                 "fromString": "alt", "to": None, "toString": "neu ü"}
    assert [i["field"] for i in second["items"]] == ["resolution", "status"]
    assert first["created"].endswith(("+0100", "+0200"))
    bulk = client.post(f"{API}/changelog/bulkfetch", json={"issueIdsOrKeys": [made["key"], "SUP-99999"]}).json()
    (issue,) = bulk["issueChangeLogs"]
    assert issue["issueId"] == made["id"]
    newest, oldest = issue["changeHistories"]  # observed: newest first, times as milliseconds, no null members
    assert (newest["id"], oldest["id"]) == (second["id"], first["id"])
    assert isinstance(oldest["created"], int) and oldest["created"] > 1_700_000_000_000
    assert "from" not in oldest["items"][0]
    assert "nextPageToken" not in bulk


def test_changelog_pages(client):
    keys = [f"SUP-{n}" for n in range(1, 41)]
    seen, token = [], None
    while True:
        r = client.post(f"{API}/changelog/bulkfetch", json={"issueIdsOrKeys": keys, "maxResults": 7,
                                                            **({"nextPageToken": token} if token else {})}).json()
        seen += [h["id"] for i in r["issueChangeLogs"] for h in i["changeHistories"]]
        token = r.get("nextPageToken")
        if not token:
            break
    assert len(seen) == len(set(seen)) > 14
    r = client.post(f"{API}/changelog/bulkfetch", json={"issueIdsOrKeys": keys, "fieldIds": ["resolution"]}).json()
    assert all("resolution" in [x["field"] for x in h["items"]] for i in r["issueChangeLogs"] for h in i["changeHistories"])
    assert client.post(f"{API}/changelog/bulkfetch", json={"issueIdsOrKeys": ["1"] * 1001}).status_code == 400


@pytest.mark.assumption("J-24")
def test_bulk_fetch_leaves_out_what_it_does_not_find(client, agent):
    r = client.post(f"{API}/issue/bulkfetch", json={"issueIdsOrKeys": ["SUP-2", "DEV-1", "99999999"], "fields": ["summary"]})
    assert [i["key"] for i in r.json()["issues"]] == ["DEV-1", "SUP-2"] and r.json()["issueErrors"] == []
    r = agent.post(f"{API}/issue/bulkfetch", json={"issueIdsOrKeys": ["HR-1"], "fields": ["summary"]})
    assert r.json()["issues"] == []


@pytest.mark.assumption("J-24")
def test_bulk_fetch_limits(client):
    def status(n, **body):
        ids = {"issueIdsOrKeys": [str(i) for i in range(1, n + 1)]}
        r = client.post(f"{API}/issue/bulkfetch", json=ids | body)
        limit = "1,000" if n > 1000 else "100"
        assert r.status_code == 200 or r.json() == [  # observed: a bare list
            f"You are requesting to load too many issues. You may only load a maximum of {limit} issues by ID or key at a time."]
        return r.status_code
    assert status(101, fields=["description"]) == 200
    assert status(100) == 200 and status(101) == 400
    assert status(1000, fields=["summary", "status"]) == 200 and status(1001, fields=["summary"]) == 400
    assert status(101, fields=["*all"]) == status(101, fields=["-summary"]) == status(101, fields=["comment"]) == 400
    assert status(101, fields=["summary"], expand=["changelog"]) == 400


def test_comments_and_worklogs(client):
    made = create(client)
    url = f"{API}/issue/{made['key']}"
    r = client.post(f"{url}/comment", json={"body": DOC})
    assert r.status_code == 201 and r.json()["body"] == DOC and r.json()["author"]["displayName"] == "Mara Lindqvist"
    r = client.post(f"{url}/comment", json={"body": "plain"})
    assert r.status_code == 400
    client.post(f"{url}/comment", json={"body": DOC})
    page = client.get(f"{url}/comment", params={"maxResults": 1}).json()
    assert (page["total"], len(page["comments"])) == (2, 1) and "isLast" not in page
    r = client.post(f"{url}/worklog", json={"timeSpentSeconds": 5400, "started": "2026-03-02T09:00:00.000+0100"})
    assert r.status_code == 201 and r.json()["timeSpent"] == "1h 30m"
    page = client.get(f"{url}/worklog").json()
    assert page["worklogs"][0]["started"] == "2026-03-02T09:00:00.000+0100" and page["total"] == 1


def test_seeded_children_are_found(client, search):
    rows = [client.get(f"{API}/issue/{k}/comment").json()["total"] for k in search("project = SUP")]
    assert sum(rows) > 20
