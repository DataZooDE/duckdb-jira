"""Search lag and injected faults."""

import time

import httpx
import pytest

from conftest import API

LAG = 2.0  # seconds; long enough for the requests in between, also on a busy machine


def new(summary):
    return {"fields": {"project": {"key": "SUP"}, "issuetype": {"name": "Task"}, "summary": summary}}


@pytest.mark.assumption("J-19")
def test_search_lags_behind_writes_unless_issues_are_reconciled(client, mock, search):
    mock.post("/config", json={"index_lag": LAG})
    made = client.post(f"{API}/issue", json=new("Brandneu")).json()
    client.put(f"{API}/issue/SUP-2", json={"fields": {"labels": ["fresh"]}})
    gone = client.get(f"{API}/issue/SUP-5").json()["id"]
    client.delete(f"{API}/issue/SUP-5")
    assert client.get(f"{API}/issue/{made['key']}").status_code == 200  # reading by id does not lag
    listed = client.post(f"{API}/search/jql", json={"jql": "project = SUP", "maxResults": 5000}).json()["issues"]
    assert made["key"] not in search("project = SUP") and {"id": gone} in listed  # without fields, a deleted one is still listed
    assert search("labels = fresh") == []
    sup2 = client.get(f"{API}/issue/SUP-2").json()["id"]
    now = search("project = SUP", reconcileIssues=[int(made["id"]), int(gone)])
    assert made["key"] in now and "SUP-5" not in now
    assert search("labels = fresh", reconcileIssues=[int(sup2)]) == ["SUP-2"]
    time.sleep(LAG)
    assert made["key"] in search("project = SUP") and "SUP-5" not in search("project = SUP")
    assert search("labels = fresh") == ["SUP-2"]


@pytest.mark.assumption("J-34")
def test_a_lagging_filter_returns_present_values(client, mock):
    """Observed: the filter still uses the old label while the issue is returned with the new one."""
    client.put(f"{API}/issue/SUP-2", json={"fields": {"labels": ["old"]}})
    mock.post("/config", json={"index_lag": LAG})
    client.put(f"{API}/issue/SUP-2", json={"fields": {"labels": ["new"]}})

    def labels(jql):
        r = client.post(f"{API}/search/jql", json={"jql": jql, "fields": ["labels"]})
        return [i["fields"]["labels"] for i in r.json()["issues"]]
    assert labels("labels = new") == []
    assert labels("labels = old") == [["new"]]
    time.sleep(LAG)
    assert labels("labels = new") == [["new"]] and labels("labels = old") == []


@pytest.mark.assumption("J-17")
def test_at_most_50_issues_are_reconciled(client):
    r = client.post(f"{API}/search/jql", json={"jql": "project = SUP", "reconcileIssues": list(range(51))})
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["The max number of issues to reconcile is 50."])


@pytest.mark.assumption("J-26")
def test_429_with_the_headers_of_a_rate_limit(client, mock):
    mock.post("/faults", json=[{"path": f"{API}/myself", "status": 429, "times": 2}])
    answers = [client.get(f"{API}/myself") for _ in range(3)]
    assert [r.status_code for r in answers] == [429, 429, 200]
    h = answers[0].headers
    assert (h["Retry-After"], h["RateLimit-Reason"], h["X-RateLimit-Remaining"]) == ("1", "jira-burst-based", "0")
    assert h["X-RateLimit-Reset"].endswith("Z")
    assert answers[2].headers["X-RateLimit-Limit"] == "25" and "Retry-After" not in answers[2].headers


def test_server_errors_match_method_and_path_and_can_wait(client, mock):
    mock.post("/faults", json=[{"path": f"{API}/issue", "method": "POST", "status": 503, "skip": 1,
                                "headers": {"Retry-After": "2"}}])
    assert client.get(f"{API}/issue/SUP-1").status_code == 200
    assert client.post(f"{API}/issue", json=new("a")).status_code == 201
    r = client.post(f"{API}/issue", json=new("b"))
    assert (r.status_code, r.headers["Retry-After"]) == (503, "2")
    assert client.post(f"{API}/issue", json=new("c")).json()["key"] == "SUP-42"  # b was not created


def test_dropped_connections_before_and_after_the_write(client, mock, search):
    for fault, exists in (({"drop": "before"}, False), ({"drop": "after"}, True)):
        mock.post("/faults", json=[{"path": f"{API}/issue", "method": "POST", **fault}])
        summary = "dropped" + fault["drop"]
        with pytest.raises(httpx.TransportError):
            client.post(f"{API}/issue", json=new(summary))
        assert bool(search(f'summary ~ "{summary}"')) == exists


def test_a_cut_off_body(client, mock):
    mock.post("/faults", json=[{"path": f"{API}/search/jql", "cut": 40}])
    r = client.post(f"{API}/search/jql", json={"jql": "project = SUP"})
    assert r.status_code == 200 and len(r.content) == 40  # complete HTTP, broken JSON
    with pytest.raises(ValueError):
        r.json()


def test_a_page_of_html(client, mock):
    mock.post("/faults", json=[{"path": f"{API}/myself", "status": 200, "html": "<html>Log in</html>"}])
    r = client.get(f"{API}/myself")
    assert r.headers["Content-Type"].startswith("text/html") and r.text == "<html>Log in</html>"


def test_broken_paging(client, mock):
    body = {"jql": "project = SUP", "maxResults": 10}
    mock.post("/faults", json=[{"path": f"{API}/search/jql", "set": {"nextPageToken": None}}])
    r = client.post(f"{API}/search/jql", json=body).json()
    assert r["isLast"] is False and "nextPageToken" not in r
    token = client.post(f"{API}/search/jql", json=body).json()["nextPageToken"]
    mock.post("/faults", json=[{"path": f"{API}/search/jql", "set": {"nextPageToken": token}}])
    assert client.post(f"{API}/search/jql", json=body | {"nextPageToken": token}).json()["nextPageToken"] == token


def test_delay_and_unknown_faults(client, mock):
    mock.post("/faults", json=[{"path": f"{API}/myself", "delay_ms": 200}])
    start = time.monotonic()
    assert client.get(f"{API}/myself").status_code == 200
    assert time.monotonic() - start >= 0.2
    r = mock.post("/faults", json=[{"path": "/", "statsu": 500}])
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["unknown member of a fault: 'statsu'"])
    mock.post("/faults", json=[{"path": "/", "status": 500, "times": 99}])
    mock.post("/reset")
    assert client.get(f"{API}/myself").status_code == 200


def test_a_fault_on_one_issue_however_it_is_named(client, mock):
    """A test writes the key, the extension asks by id, or the other way round."""
    ids = {key: client.get(f"{API}/issue/{key}").json()["id"] for key in ("DEV-1", "DEV-2")}
    mock.post("/faults", json=[{"path": f"{API}/issue/DEV-1/comment", "status": 503}])
    assert client.get(f"{API}/issue/{ids['DEV-2']}/comment").status_code == 200
    assert client.get(f"{API}/issue/{ids['DEV-1']}/worklog").status_code == 200
    assert client.get(f"{API}/issue/{ids['DEV-1']}/comment").status_code == 503
    mock.post("/faults", json=[{"path": f"{API}/issue/{ids['DEV-1']}/comment", "status": 503}])
    assert client.get(f"{API}/issue/DEV-1/comment").status_code == 503


def test_a_fault_on_exactly_one_path(client, mock):
    mock.post("/faults", json=[{"path": "/rest/agile/1.0/board", "exact": True, "status": 503},
                               {"path": f"{API}/issue/DEV-1", "exact": True, "status": 503}])
    assert client.get("/rest/agile/1.0/board/1/sprint").status_code == 200
    assert client.get("/rest/agile/1.0/board").status_code == 503
    assert client.get(f"{API}/issue/DEV-10").status_code == 200
    assert client.get(f"{API}/issue/DEV-1/comment").status_code == 200
    assert client.get(f"{API}/issue/DEV-1").status_code == 503


def test_a_board_that_is_refused_for_another_reason(client, mock):
    """Beside the kanban board's 400, which only says that it has no sprints."""
    mock.post("/faults", json=[{"path": "/rest/agile/1.0/board/1/sprint", "status": 400, "message": "Something else"}])
    answers = [client.get(f"/rest/agile/1.0/board/{board}/sprint") for board in (1, 2)]
    assert [(r.status_code, r.json()["errorMessages"][0]) for r in answers] == [
        (400, "Something else"), (400, "The board does not support sprints")]


AFTER = [{"status": 503}, {"status": 408}, {"status": 429, "headers": {"RateLimit-Reason": "jira-per-issue-on-write"}},
         {"status": 200, "html": "<html>Log in</html>"}]


@pytest.mark.assumption("J-144")
@pytest.mark.parametrize("answer", AFTER, ids=["503", "408", "429", "html"])
def test_an_answer_can_replace_the_one_to_a_change_that_was_made(client, mock, search, answer):
    mock.post("/faults", json=[{"path": f"{API}/issue", "method": "POST", "after": True, **answer}])
    r = client.post(f"{API}/issue", json=new("made anyway"))
    assert r.status_code == answer["status"]
    assert (r.text == answer["html"]) if "html" in answer else r.json()["errorMessages"] == ["Mock fault"]
    if answer["status"] == 429:
        assert (r.headers["RateLimit-Reason"], r.headers["Retry-After"]) == ("jira-per-issue-on-write", "1")
    assert len(search('summary ~ "made anyway"')) == 1


@pytest.mark.assumption("J-145")
@pytest.mark.parametrize("made", [False, True])
def test_one_element_of_a_bulk_create_can_fail(client, mock, search, made):
    mock.post("/faults", json=[{"path": f"{API}/issue/bulk", "elements": [1], "element_status": 503, "after": made}])
    r = client.post(f"{API}/issue/bulk", json={"issueUpdates": [new("el a"), new("el b"), new("el c")]})
    assert r.status_code == 201
    assert [(e["failedElementNumber"], e["status"], e["elementErrors"]) for e in r.json()["errors"]] == [
        (1, 503, {"errorMessages": ["Mock fault"], "errors": {}})]
    assert len(r.json()["issues"]) == 2 and len(search('summary ~ "el"')) == (3 if made else 2)


@pytest.mark.assumption("J-146")
def test_created_issues_can_come_in_another_order(client, mock):
    mock.post("/faults", json=[{"path": f"{API}/issue/bulk", "reorder": True}])
    r = client.post(f"{API}/issue/bulk", json={"issueUpdates": [new("first"), new("second")]})
    assert [client.get(i["self"]).json()["fields"]["summary"] for i in r.json()["issues"]] == ["second", "first"]


@pytest.mark.assumption("J-147")
def test_an_edit_can_be_accepted_and_change_nothing(client, mock):
    before = client.get(f"{API}/issue/SUP-2").json()["fields"]
    mock.post("/faults", json=[{"path": f"{API}/issue/SUP-2", "method": "PUT", "ignore": True}])
    r = client.put(f"{API}/issue/SUP-2", json={"fields": {"summary": "lost"}}, params={"returnIssue": "true"})
    assert (r.status_code, r.json()["fields"]) == (200, {"summary": before["summary"]})
    assert client.get(f"{API}/issue/SUP-2").json()["fields"]["updated"] == before["updated"]
    assert mock.get("/mails").json() == []
    assert client.put(f"{API}/issue/SUP-2", json={"fields": {"summary": "kept"}}).status_code == 204
    assert client.get(f"{API}/issue/SUP-2").json()["fields"]["summary"] == "kept"


def test_a_fault_can_replace_an_answer_that_is_a_list(client, mock):
    mock.post("/faults", json=[{"path": f"{API}/priority", "json": [{"id": "not-an-id"}]}])
    r = client.get(f"{API}/priority")
    assert r.status_code == 200 and r.json() == [{"id": "not-an-id"}]
    assert client.get(f"{API}/priority").json() != [{"id": "not-an-id"}]  # once
