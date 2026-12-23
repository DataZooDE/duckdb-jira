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


def search_ids(client, jql):
    r = client.post(f"{API}/search/jql", json={"jql": jql})
    assert r.status_code == 200, r.text
    return [i["id"] for i in r.json()["issues"]]


def test_an_issue_moves_between_listing_and_fetching(client, mock):
    two = ids_of(client, "SUP-2")[0]
    mock.post("/faults", json=[{"path": f"{API}/issue/bulkfetch", "do": {"move": "SUP-2", "to": "DEV"}}])
    assert two in search_ids(client, "project = SUP")
    r = client.post(f"{API}/issue/bulkfetch", json={"issueIdsOrKeys": [two], "fields": ["project", "summary"]}).json()
    (issue,) = r["issues"]
    assert (issue["id"], issue["fields"]["project"]["key"]) == (two, "DEV")
    assert issue["key"].startswith("DEV-") and r["issueErrors"] == []
    assert two not in search_ids(client, "project = SUP") and two in search_ids(client, "project = DEV")


@pytest.mark.assumption("J-36")  # the OpenAPI document: a moved issue is found by its old key; the changelog is assumed (M-18)
def test_a_moved_issue_is_found_by_its_old_key(client, mock):
    before = client.get(f"{API}/issue/SUP-40").json()
    mock.post("/change", json={"move": "SUP-40", "to": "DEV"}).raise_for_status()
    after = fetch(client, ["sup-40"])["issues"][0]
    assert after["id"] == before["id"] and after["key"].startswith("DEV-")
    assert client.get(f"{API}/issue/SUP-40").json()["key"] == after["key"]
    history = client.get(f"{API}/issue/{after['key']}/changelog").json()["values"][-1]["items"]
    assert [(i["field"], i["fromString"], i["toString"]) for i in history] == [
        ("project", "Kundendienst & Support", "Pump Controller"), ("Key", "SUP-40", after["key"])]
    # the number is not given away again
    made = client.post(f"{API}/issue", json={"fields": {"project": {"key": "SUP"}, "issuetype": {"name": "Task"},
                                                        "summary": "next"}}).json()
    assert made["key"] == "SUP-41"


def test_issues_change_and_vanish_between_two_pages(client, mock):
    body = {"jql": "project = SUP ORDER BY key", "maxResults": 2, "fields": ["summary"]}
    gone = ids_of(client, "SUP-4")[0]
    mock.post("/faults", json=[{"path": f"{API}/search/jql", "skip": 1, "do": [
        {"delete": "SUP-4"}, {"edit": "SUP-3", "fields": {"summary": "changed meanwhile"}}]}])
    first = client.post(f"{API}/search/jql", json=body).json()
    second = client.post(f"{API}/search/jql", json=body | {"nextPageToken": first["nextPageToken"]}).json()
    assert [(i["key"], i["fields"]["summary"]) for i in second["issues"]][0] == ("SUP-3", "changed meanwhile")
    assert "SUP-4" not in [i["key"] for i in second["issues"]]
    assert fetch(client, [gone]) == {"expand": "names,schema", "issues": [], "issueErrors": []}


def test_changes_lag_in_the_search_like_writes(client, mock):
    two = ids_of(client, "SUP-2")[0]
    mock.post("/config", json={"index_lag": 30})
    mock.post("/change", json=[{"delete": "SUP-2"}]).raise_for_status()
    assert two in search_ids(client, "project = SUP")
    assert fetch(client, [two])["issues"] == []


@pytest.mark.assumption("J-37")  # /field after a rename, not measured; the clause names are those of the new label
def test_a_field_is_renamed(client, mock):
    mock.post("/change", json={"rename_field": "customfield_10038", "name": "Coolant"}).raise_for_status()
    field = next(f for f in client.get(f"{API}/field").json() if f["id"] == "customfield_10038")
    assert (field["name"], field["clauseNames"]) == ("Coolant", ["cf[10038]", "Coolant"])
    assert search_ids(client, "Coolant IS NOT EMPTY ORDER BY Coolant")
    assert client.post(f"{API}/search/jql", json={"jql": '"Kühlmittel-Typ" IS NOT EMPTY'}).status_code == 400
    mock.post("/reset")
    assert "Kühlmittel-Typ" in [f["name"] for f in client.get(f"{API}/field").json()]


@pytest.mark.parametrize("change,message", [
    ({"rename": "x"}, "unknown change: rename"),
    ({"delete": "SUP-999"}, "no issue 'SUP-999'"),
    ({"move": "SUP-2", "to": "NOPE"}, "no project 'NOPE'"),
])
def test_a_wrong_change_is_refused(mock, change, message):
    r = mock.post("/change", json=change)
    assert (r.status_code, r.json()["errorMessages"]) == (400, [message])


@pytest.mark.assumption("J-13")  # as a wrong token: nobody, and only a header says so
def test_a_login_is_revoked_in_mid_scan(client, mock):
    mock.post("/faults", json=[{"path": f"{API}/search/jql", "skip": 1, "revoke": True}])
    body = {"jql": "project = SUP", "maxResults": 2}
    first = client.post(f"{API}/search/jql", json=body)
    assert len(first.json()["issues"]) == 2 and "X-Seraph-LoginReason" not in first.headers
    second = client.post(f"{API}/search/jql", json=body | {"nextPageToken": first.json()["nextPageToken"]})
    assert second.headers["X-Seraph-LoginReason"] == "AUTHENTICATED_FAILED"
    assert client.get(f"{API}/myself").status_code == 401  # it stays revoked
    mock.post("/reset")
    assert client.get(f"{API}/myself").status_code == 200
