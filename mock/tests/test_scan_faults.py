"""What can happen to a scan between two requests: issues that Jira cannot deliver, that change, move or vanish, and a
login that is revoked."""

import pytest

from conftest import API

LOOSE = {"X-Mock-Strict": "false"}


def fetch(client, ids, **more):
    r = client.post(f"{API}/issue/bulkfetch", json={"issueIdsOrKeys": ids, "fields": ["summary"], **more})
    assert r.status_code == 200, r.text
    return r.json()


def ids_of(client, *keys):
    return [client.get(f"{API}/issue/{key}").json()["id"] for key in keys]


@pytest.mark.assumption("J-35")  # the OpenAPI document (BulkIssueResults); not measured
def test_issue_errors_name_the_issues_that_jira_could_not_deliver(client, mock):
    one, two, three = ids_of(client, "SUP-1", "SUP-2", "SUP-3")
    mock.post("/faults", json=[{"path": f"{API}/issue/bulkfetch", "issue_errors": [two, "SUP-3"], "times": 2}])
    # a request that asks for none of them does not use the fault up
    assert fetch(client, [one])["issueErrors"] == []
    r = fetch(client, [one, two, three])
    assert [i["key"] for i in r["issues"]] == ["SUP-1"]
    assert r["issueErrors"] == [{"id": i, "errorMessage": "Mock: the issue could not be loaded."} for i in (two, three)]
    # asked by key, the answer names the id
    assert fetch(client, ["sup-2"])["issueErrors"] == [{"id": two, "errorMessage": "Mock: the issue could not be loaded."}]
    assert [i["key"] for i in fetch(client, [one, two, three])["issues"]] == ["SUP-1", "SUP-2", "SUP-3"]
    mock.post("/faults", json=[{"path": f"{API}/issue/bulkfetch", "issue_errors": [two], "message": "Try again."}])
    assert fetch(client, [two]) == {"expand": "names,schema", "issues": [], "issueErrors": [{"id": two, "errorMessage": "Try again."}]}
