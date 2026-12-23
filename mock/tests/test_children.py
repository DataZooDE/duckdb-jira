"""Comments, worklogs and changelogs, in the development project too and more of them than an issue brings."""

import pytest

from conftest import API


def dev_issues(client, *fields):
    r = client.post(f"{API}/search/jql", json={"jql": "project = DEV ORDER BY created ASC, key ASC", "maxResults": 100,
                                              "fields": list(fields)})
    return r.json()["issues"]


def test_the_development_project_has_comments_and_worklogs(client):
    """So that a story over one project does not compare empty tables."""
    issues = dev_issues(client, "comment", "worklog")
    first = issues[:20]
    assert sum(i["fields"]["comment"]["total"] for i in first) >= 5
    assert sum(i["fields"]["worklog"]["total"] for i in first) >= 3
    ids = [c["id"] for i in issues for c in i["fields"]["comment"]["comments"]]
    assert len(ids) == len(set(ids))


def read(client, key, *fields):
    r = client.post(f"{API}/issue/bulkfetch", json={"issueIdsOrKeys": [key], "fields": list(fields)})
    return r.json()["issues"][0]["fields"]


@pytest.mark.assumption("J-43")  # measured: the newest 20 comments, the oldest 20 worklogs
def test_an_issue_brings_only_some_comments_and_worklogs(client, mock):
    mock.post("/change", json=[{"add_comment": "DEV-4", "count": 30}, {"add_worklog": "DEV-4", "count": 125}]).raise_for_status()
    f = read(client, "DEV-4", "comment", "worklog")
    total = f["comment"]["total"]
    assert (f["comment"]["startAt"], f["comment"]["maxResults"], len(f["comment"]["comments"])) == (total - 20, 20, 20)
    assert (f["worklog"]["startAt"], f["worklog"]["maxResults"], len(f["worklog"]["worklogs"])) == (0, 20, 20)
    # one page of the worklogs holds more than one of the comments does
    assert len(client.get(f"{API}/issue/DEV-4/worklog").json()["worklogs"]) == f["worklog"]["total"]
    mock.post("/config", json={"comments_inside": 10, "worklogs_inside": 5}).raise_for_status()
    f = read(client, "DEV-4", "comment", "worklog")
    assert [(f[n]["total"], len(f[n][n + "s"])) for n in ("comment", "worklog")] == [(30, 10), (125, 5)]
    for what in ("comment", "worklog"):
        r = client.get(f"{API}/issue/DEV-4/{what}", params={"startAt": 10, "maxResults": 5000 if what == "worklog" else 100}).json()
        assert (r["total"], len(r[what + "s"])) == (f[what]["total"], f[what]["total"] - 10)


def test_a_comment_appears_between_two_requests(client, mock):
    mock.post("/faults", json=[{"path": f"{API}/issue/DEV-1/comment", "do": {"add_comment": "DEV-1"}}])
    before = read(client, "DEV-1", "comment")["comment"]["total"]
    assert client.get(f"{API}/issue/DEV-1/comment").json()["total"] == before + 1


def test_a_history_spread_over_pages(client, mock):
    mock.post("/change", json=[{"edit": "DEV-1", "fields": {"summary": f"name {n}"}} for n in range(3)]).raise_for_status()
    issue = client.get(f"{API}/issue/DEV-1").json()["id"]
    body = {"issueIdsOrKeys": [issue], "fieldIds": ["summary"], "maxResults": 2}
    first = client.post(f"{API}/changelog/bulkfetch", json=body).json()
    second = client.post(f"{API}/changelog/bulkfetch", json=body | {"nextPageToken": first["nextPageToken"]}).json()
    assert [[c["issueId"] for c in p["issueChangeLogs"]] for p in (first, second)] == [[issue], [issue]]
    assert [len(p["issueChangeLogs"][0]["changeHistories"]) for p in (first, second)] == [2, 1]
    assert "nextPageToken" not in second


@pytest.mark.assumption("J-44")  # the OpenAPI document (BulkChangelogRequestBean); the text is invented
def test_at_most_10_fields_of_a_changelog(client):
    body = {"issueIdsOrKeys": ["DEV-1"], "fieldIds": [f"customfield_{n}" for n in range(11)]}
    r = client.post(f"{API}/changelog/bulkfetch", json=body)
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["Mock: at most 10 field ids can be given."])
