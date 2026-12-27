"""The proxy through which SQL tests reach a real site: what it lets through, what it refuses without sending, what it
hides, and that it removes what the run created. Against the mock only."""

import json
import signal
import socket
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from urllib.parse import quote, urlsplit

import httpx
import pytest

from conftest import ADMIN, AGENT, API
from guard import LABEL
from jira_site import CannotCleanUp
from proxy import PLACEHOLDER, Proxy, main

STORY = ("story@example.com", PLACEHOLDER)
SUP_ID = "10001"
ROOT = Path(__file__).resolve().parents[1]


@pytest.fixture
def lines():
    return []


@pytest.fixture
def start(base_url, lines):
    started = []

    def make(user=ADMIN, project="SUP", seed=False, **more):
        p = Proxy(base_url, *user, project, log=lines.append, **more)
        p.start(seed=seed)
        started.append(p)
        return p
    yield make
    for p in started:
        p.close()


@pytest.fixture
def proxy(start):
    return start()


@pytest.fixture
def story(proxy):
    with httpx.Client(base_url=proxy.url, auth=STORY, timeout=30.0) as c:
        yield c


@pytest.fixture
def sent(mock):
    """sent() -> what has reached the site since sent.forget()."""
    class Sent:
        def forget(self):
            mock.delete("/requests")

        def __call__(self):
            return mock.get("/requests").json()
    s = Sent()
    return s


def fields(proxy, summary="made by the run", labels=(), **more):
    return {"fields": {"project": {"key": "SUP"}, "issuetype": {"name": "Task"}, "summary": summary,
                       "labels": [LABEL, proxy.run_label, *labels], **more}}


def create(story, proxy, **more):
    r = story.post(f"{API}/issue", json=fields(proxy, **more))
    assert r.status_code == 201, r.text
    return r.json()


def find(story, jql="project = SUP", **more):
    r = story.post(f"{API}/search/jql", json={"jql": jql, "maxResults": 5000, **more})
    assert r.status_code == 200, r.text
    return r.json()


def raw(proxy, method, target, headers=(), body=b"", length=True):
    """A request as written: no client that tidies the path or the framing."""
    host, port = urlsplit(proxy.url).hostname, urlsplit(proxy.url).port
    import base64
    lines_ = [f"{method} {target} HTTP/1.1", *(headers or []), "Connection: close",
              "Authorization: Basic " + base64.b64encode(":".join(STORY).encode()).decode()]
    if not any(h.lower().startswith("host:") for h in headers):
        lines_.append(f"Host: {host}:{port}")
    if body and length:
        lines_.append(f"Content-Length: {len(body)}")
    with socket.create_connection((host, port), timeout=20) as s:
        s.sendall("\r\n".join(lines_).encode() + b"\r\n\r\n" + body)
        answer = b""
        try:
            while chunk := s.recv(65536):
                answer += chunk
        except ConnectionError:
            pass
    return int(answer.split()[1])


def left(search):
    return search(f'labels = "{LABEL}"')


# ------------------------------------------------------------------ who asks
def test_it_listens_on_loopback_only(proxy):
    assert proxy.server.server_address[0] == "127.0.0.1" and proxy.url.startswith("http://127.0.0.1:")


def test_the_placeholder_is_replaced_by_the_login_and_no_other(proxy, story, sent):
    sent.forget()
    assert story.get(f"{API}/myself").status_code == 200
    assert httpx.get(f"{proxy.url}{API}/myself", auth=(ADMIN[0], "wrong")).status_code == 401
    assert httpx.get(f"{proxy.url}{API}/myself", auth=AGENT).status_code == 200
    assert httpx.get(f"{proxy.url}{API}/myself").status_code == 401
    assert [e["user"] for e in sent()] == [ADMIN[0], "", AGENT[0], ""]


def test_a_request_for_another_host_name_is_refused(proxy, sent):
    sent.forget()
    assert raw(proxy, "GET", f"{API}/myself", ["Host: rebound.example.com"]) == 403
    assert sent() == []


# ------------------------------------------------------------------ nothing outside the project
@pytest.mark.parametrize("jql", ["project = SUP OR project = DEV", "NOT (project = SUP)", "project IN (10001, 10000)",
                                 'summary ~ "project = SUP"', "key = HR-1", "project = SUP) OR (project = HR",
                                 "project = SUP || project = HR", "", 'project = SUP /* */ OR 1'])
def test_a_search_that_could_leave_the_project_is_not_sent(story, sent, jql):
    sent.forget()
    for r in (story.post(f"{API}/search/jql", json={"jql": jql}), story.get(f"{API}/search/jql", params={"jql": jql}),
              story.post(f"{API}/search/approximate-count", json={"jql": jql})):
        assert r.status_code == 403 and r.json()["errorMessages"][0].startswith("proxy: refused, not sent: ")
    assert sent() == []


def test_a_search_in_the_project_is_sent_as_the_guard_wrote_it(story, sent):
    sent.forget()
    assert find(story, f"project IN ({SUP_ID}) ORDER BY id", fields=["id"])["issues"]
    assert sent()[0]["body"]["jql"] == f"project = {SUP_ID} AND (project IN ({SUP_ID})) ORDER BY id"
    assert story.get(f"{API}/search/jql?jql={quote('project = SUP')}&fields=id").status_code == 200


ENCODED = [
    f"{API}/issue/SUP-1%2F..%2F..%2Fuser", f"{API}/%69ssue/HR-1", f"{API}/project/%53UP", f"//rest/api/3/myself",
    f"/rest//api/3/myself", f"{API}/project/SUP/../DEV", f"{API}/project/SUP/%2e%2e/DEV", f"{API}/./myself",
    f"http://example.com{API}/myself", f"{API}/myself#x", f"{API}/myself;x=1", f"{API}/myself/", "\\rest\\api\\3\\myself",
    f"{API}/myself%00", f"{API}/search/jql%3Fjql=x", "*",
]


@pytest.mark.parametrize("target", ENCODED)
def test_a_path_that_is_not_plain_is_not_sent(proxy, sent, target):
    sent.forget()
    assert raw(proxy, "GET", target) in (400, 403)
    assert sent() == []


@pytest.mark.parametrize("method", ["PATCH", "HEAD", "OPTIONS", "TRACE", "CONNECT", "PROPFIND", "get"])
def test_an_unusual_method_is_not_sent(proxy, sent, method):
    sent.forget()
    assert raw(proxy, method, f"{API}/myself") in (403, 501)
    assert sent() == []


def test_a_header_cannot_change_the_method(proxy, story, sent):
    sent.forget()
    story.get(f"{API}/myself", headers={"X-HTTP-Method-Override": "DELETE", "X-Atlassian-Token": "no-check", "Cookie": "a=b"})
    assert [e["method"] for e in sent()] == ["GET"]


@pytest.mark.parametrize("target", [
    f"{API}/search/jql?jql=project%3DSUP&jql=project%3DDEV", "/rest/agile/1.0/board?projectKeyOrId=SUP&projectKeyOrId=DEV",
    f"{API}/search/jql?jql=project%3DSUP&JQL=project%3DDEV", f"{API}/search/jql?jql=project%3DSUP&%6Aql=project%3DDEV",
    f"{API}/search/jql?jql=project%3DSUP%zz", f"{API}/search/jql?jql=project%3DSUP%ff", f"{API}/search/jql?jql",
    f"{API}/search/jql?jql=project%3DSUP;jql=x", f"{API}/search/jql?jql=project%3DSUP&&fields=id",
])
def test_a_query_string_that_can_be_read_two_ways_is_not_sent(proxy, sent, target):
    sent.forget()
    assert raw(proxy, "GET", target) == 403
    assert sent() == []


BAD_BODIES = [
    b"not json", b'{"jql": "project = SUP", "jql": "project = HR"}', b'{"jql": "project = SUP", "a": {"b": 1, "b": 2}}',
    b'["project = SUP"]', b'"x"', b'{"jql": "project = SUP", "maxResults": NaN}', b'{"jql": "project = SUP", "maxResults": 1e999}',
    b'{"jql": "project = SUP"} {"jql": "project = HR"}', '{"jql": "project = SUP"}'.encode("utf-16"),
    b'{"a":' * 20000 + b'1' + b'}' * 20000, b"",
]


@pytest.mark.parametrize("body", BAD_BODIES, ids=lambda b: repr(b[:40]))
def test_a_body_that_is_not_one_plain_object_is_not_sent(proxy, sent, body):
    sent.forget()
    assert raw(proxy, "POST", f"{API}/search/jql", ["Content-Type: application/json"], body) == 403
    assert sent() == []


@pytest.mark.parametrize("headers,body,length,status", [
    (["Content-Length: 3000000"], b"", True, 413),
    (["Transfer-Encoding: chunked"], b"2\r\n{}\r\n0\r\n\r\n", False, 400),
    (["Content-Length: 2", "Content-Length: 40"], b"{}", False, 400),
    (["Content-Length: -1"], b"", False, 400),
])
def test_a_body_with_doubtful_framing_is_not_sent(proxy, sent, headers, body, length, status):
    sent.forget()
    assert raw(proxy, "POST", f"{API}/search/jql", headers, body, length) == status
    assert sent() == []


def test_a_get_with_a_body_is_not_sent(proxy, sent):
    sent.forget()
    assert raw(proxy, "GET", f"{API}/myself", body=b"{}") == 403
    assert sent() == []


def test_a_redirect_is_not_followed_and_not_passed_on(story, mock, sent):
    mock.post("/faults", json=[{"path": f"{API}/myself", "status": 302,
                                "headers": {"Location": "https://elsewhere.example.com/x"}}])
    sent.forget()
    r = story.get(f"{API}/myself")
    assert r.status_code == 502 and "location" not in r.headers and "elsewhere" not in r.text
    assert len(sent()) == 1


# ------------------------------------------------------------------ only listed and own issues
def test_reading_by_id_needs_a_search_that_listed_it(story, client, sent):
    theirs = client.get(f"{API}/issue/SUP-2").json()
    sent.forget()
    for r in (story.get(f"{API}/issue/SUP-2"), story.post(f"{API}/issue/bulkfetch", json={"issueIdsOrKeys": [theirs["id"]]})):
        assert r.status_code == 403
    assert sent() == []
    find(story, "project = SUP AND key = SUP-2", fields=["id"])
    assert story.get(f"{API}/issue/{theirs['id']}").status_code == 200
    assert story.post(f"{API}/issue/bulkfetch", json={"issueIdsOrKeys": [theirs["id"]], "fields": ["summary"]}).status_code == 200
    assert story.get(f"{API}/issue/SUP-2/comment").status_code == 200  # the key was in the answer to the bulkfetch


def test_only_what_the_run_created_is_changed(proxy, story, sent, search):
    before = search("project = SUP")
    theirs = find(story, "project = SUP AND key = SUP-2", fields=["summary"])["issues"][0]
    sent.forget()
    url = f"{API}/issue/{theirs['id']}"
    assert story.put(url, params={"notifyUsers": "false"}, json={"fields": {"summary": "x"}}).status_code == 403
    assert story.delete(url).status_code == 403
    assert story.post(f"{url}/comment", json={"body": {"type": "doc", "version": 1, "content": []}}).status_code == 403
    assert story.post(f"{API}/issue", json=fields(proxy, parent={"key": theirs["key"]})).status_code == 403
    assert story.post(f"{API}/issue", json={"fields": {"project": {"key": "SUP"}, "summary": "unmarked"}}).status_code == 403
    assert sent() == []
    mine = create(story, proxy)
    url = f"{API}/issue/{mine['key']}"
    assert story.put(url, params={"notifyUsers": "false"}, json={"fields": {"summary": "changed"}}).status_code == 204
    assert story.get(url).json()["fields"]["summary"] == "changed"
    assert story.delete(url).status_code == 204
    assert search("project = SUP") == before


MOVED = {"id": "0", "key": "DEV-99", "fields": {"project": {"id": "10000", "key": "DEV"}}}


def moved(mock, issue):
    """The next look at the issue finds it in another project."""
    mock.post("/faults", json=[{"path": f"{API}/issue/bulkfetch",
                                "set": {"issues": [MOVED | {"id": issue["id"]}]}}])


@pytest.mark.parametrize("method,sub,body", [
    ("PUT", "", {"fields": {"summary": "x"}}), ("DELETE", "", None), ("GET", "", None),
    ("POST", "/comment", {"body": {"type": "doc", "version": 1, "content": []}}),
])
def test_an_issue_moved_out_of_the_project_is_left_alone(proxy, story, mock, sent, method, sub, body):
    mine = create(story, proxy)
    moved(mock, mine)
    sent.forget()
    r = story.request(method, f"{API}/issue/{mine['key']}{sub}", json=body,
                      params={"notifyUsers": "false"} if method == "PUT" else None)
    assert r.status_code == 403 and "DEV" not in r.text
    assert [e["path"] for e in sent()] == [f"{API}/issue/bulkfetch"]


def test_a_search_answer_with_an_issue_of_another_project_is_not_passed_on(story, mock):
    """The index of a search lags behind a move."""
    mock.post("/faults", json=[{"path": f"{API}/issue/bulkfetch", "set": {"issues": [MOVED]}}])
    r = story.post(f"{API}/search/jql", json={"jql": "project = SUP", "fields": ["summary"]})
    assert r.status_code == 403 and "issues" not in r.json()


def test_a_delete_that_would_touch_a_foreign_subtask_or_child_is_refused(proxy, story, client, search):
    for kind, parent_kind in (("Sub-task", "Task"), ("Story", "Epic")):
        mine = create(story, proxy, issuetype={"name": parent_kind})
        theirs = client.post(f"{API}/issue", json={"fields": {
            "project": {"key": "SUP"}, "issuetype": {"name": kind}, "summary": "of somebody else",
            "parent": {"id": mine["id"]}}}).json()
        r = story.delete(f"{API}/issue/{mine['id']}", params={"deleteSubtasks": "true"})
        assert r.status_code == 403, (kind, r.text)
        assert client.get(f"{API}/issue/{theirs['id']}").status_code == 200
        assert client.delete(f"{API}/issue/{theirs['id']}").status_code == 204
        assert story.delete(f"{API}/issue/{mine['id']}", params={"deleteSubtasks": "true"}).status_code == 204


# ------------------------------------------------------------------ what comes back
def test_answers_name_the_proxy_and_hold_no_addresses(base_url, proxy, story, client):
    find(story, "project = SUP AND key = SUP-2", fields=["summary", "reporter"])
    for r in (story.get(f"{API}/issue/SUP-2"), story.get(f"{API}/myself"), story.get(f"{API}/users/search"),
              story.get(f"{API}/serverInfo")):
        assert r.status_code == 200 and str(urlsplit(base_url).port) not in r.text and "emailAddress" not in r.text
    assert story.get(f"{API}/serverInfo").json()["baseUrl"] == proxy.url


def test_stubs_of_issues_in_other_projects_are_taken_out(story, mock):
    find(story, "project = SUP AND key = SUP-2", fields=["id"])
    foreign = {"id": "1", "key": "HR-1", "fields": {"summary": "salaries"}}
    ours = {"id": "2", "key": "SUP-3", "fields": {"summary": "seal"}}
    mock.post("/faults", json=[{"path": f"{API}/issue/SUP-2", "set": {"fields": {
        "parent": foreign, "subtasks": [foreign, ours],
        "issuelinks": [{"id": "5", "outwardIssue": foreign}, {"id": "6", "inwardIssue": ours}]}}}])
    find(story, "project = SUP AND key = SUP-2", fields=["summary"])
    r = story.get(f"{API}/issue/SUP-2")
    assert r.status_code == 200 and "salaries" not in r.text and "HR-1" not in r.text
    assert r.json()["fields"]["subtasks"] == [ours]
    assert r.json()["fields"]["issuelinks"] == [{"id": "6", "inwardIssue": ours}]


def test_the_list_of_projects_holds_the_test_project_alone(story):
    r = story.get(f"{API}/project/search").json()
    assert [p["key"] for p in r["values"]] == ["SUP"] and r["total"] == 1 and r["isLast"] is True
    assert story.get(f"{API}/project/search", params={"startAt": "1"}).json()["values"] == []


def test_the_list_of_projects_is_asked_for_the_test_project_and_names_the_login(story, sent):
    """jira_sync ends a run if an answer does not name the user, so the header must be the site's own."""
    sent.forget()
    r = story.get(f"{API}/project/search")
    assert r.status_code == 200
    assert r.headers["X-AACCOUNTID"] == story.get(f"{API}/myself").headers["X-AACCOUNTID"]
    assert sent()[0]["path"] == f"{API}/project/search" and SUP_ID in json.dumps(sent()[0])


def test_a_page_that_is_no_json_is_not_passed_on(story, mock):
    mock.post("/faults", json=[{"path": f"{API}/myself", "html": "<html>secret page</html>"}])
    r = story.get(f"{API}/myself")
    assert r.status_code == 502 and "secret page" not in r.text


def test_a_429_keeps_its_wait(story, mock):
    mock.post("/faults", json=[{"path": f"{API}/myself", "status": 429}])
    r = story.get(f"{API}/myself")
    assert r.status_code == 429 and r.headers["Retry-After"] == "1"


def test_the_log_holds_methods_and_paths_only(base_url, proxy, story, lines):
    mine = create(story, proxy, summary="Very private words")
    find(story, 'project = SUP AND summary ~ "private"', fields=["summary"])
    story.get(f"{API}/issue/{mine['id']}")
    story.get(f"{API}/issue/HR-1")
    story.get(f"{API}/project/Secretname")
    assert f"GET {API}/issue/N -> 200" in lines
    text = "\n".join(lines)
    for word in ("private", "SUP", "HR-", "Secretname", PLACEHOLDER, "mock-token", "admin@", "jql=",
                 str(urlsplit(base_url).port)):
        assert word not in text, word


# ------------------------------------------------------------------ the end of a run
def test_cleanup_removes_what_the_run_created_and_nothing_else(proxy, story, search):
    before = search("project IS NOT EMPTY")
    epic = create(story, proxy, issuetype={"name": "Epic"})
    create(story, proxy, issuetype={"name": "Story"}, parent={"key": epic["key"]})
    r = story.post(f"{API}/issue/bulk", json={"issueUpdates": [fields(proxy) for _ in range(5)]})
    assert r.status_code == 201
    assert proxy.cleanup() == 0 and left(search) == []
    assert search("project IS NOT EMPTY") == before


def test_cleanup_carries_on_after_an_error_and_reports_what_is_left(proxy, story, mock, search, lines):
    for _ in range(4):
        create(story, proxy)
    mock.post("/faults", json=[{"path": f"{API}/issue/", "method": "DELETE", "status": 403, "times": 2}])
    assert proxy.cleanup() == 0 or len(left(search)) == 1  # one retry of what failed
    mock.post("/faults", json=[])
    assert proxy.cleanup() == 0 and left(search) == []


def test_cleanup_reports_an_issue_that_cannot_be_deleted(proxy, story, mock, search, lines):
    create(story, proxy)
    create(story, proxy)
    mock.post("/faults", json=[{"path": f"{API}/issue/", "method": "DELETE", "status": 403, "times": 100}])
    assert proxy.cleanup() == 2 and len(left(search)) == 2
    assert any("2 issue(s) left" in line and proxy.run_label in line for line in lines)


def test_cleanup_leaves_an_issue_that_was_moved(proxy, story, mock, sent):
    mine = create(story, proxy)
    mock.post("/faults", json=[{"path": f"{API}/issue/{mine['id']}", "method": "GET", "times": 2,
                                "set": {"fields": MOVED["fields"]}}])
    sent.forget()
    assert proxy.cleanup() == 1
    assert [e for e in sent() if e["method"] == "DELETE"] == []


def test_cleanup_finds_an_issue_whose_answer_was_lost(proxy, story, mock, search):
    mock.post("/faults", json=[{"path": f"{API}/issue", "method": "POST", "drop": "after"}])
    assert story.post(f"{API}/issue", json=fields(proxy)).status_code == 502
    assert len(left(search)) == 1
    assert proxy.cleanup() == 0 and left(search) == []


def test_a_failing_search_does_not_stop_the_cleanup(proxy, story, mock, search, lines):
    create(story, proxy)
    mock.post("/faults", json=[{"path": f"{API}/search/jql", "status": 503, "times": 20}])
    assert proxy.cleanup() == 0 and not proxy.complete
    mock.post("/faults", json=[])
    assert left(search) == []
    assert any("could not search" in line for line in lines)


def test_nothing_is_sent_after_the_cleanup(proxy, story, sent):
    assert proxy.cleanup() == 0
    sent.forget()
    for r in (story.get(f"{API}/myself"), story.post(f"{API}/issue", json=fields(proxy))):
        assert r.status_code == 503
    assert sent() == []


def test_cleanup_waits_for_a_request_that_is_on_its_way(proxy, story, mock, search):
    mock.post("/faults", json=[{"path": f"{API}/issue", "method": "POST", "delay_ms": 500}])
    with ThreadPoolExecutor(1) as pool:
        answer = pool.submit(story.post, f"{API}/issue", json=fields(proxy))
        time.sleep(0.2)
        assert proxy.cleanup() == 0
        assert answer.result().status_code == 201
    assert left(search) == []


def test_requests_at_once(proxy, search):
    def one(n):
        with httpx.Client(base_url=proxy.url, auth=STORY, timeout=30.0) as c:
            mine = create(c, proxy, summary=f"parallel {n}")
            find(c, "project = SUP", fields=["id"])
            return c.get(f"{API}/issue/{mine['id']}").status_code
    with ThreadPoolExecutor(8) as pool:
        assert list(pool.map(one, range(16))) == [200] * 16
    assert proxy.cleanup() == 0 and left(search) == []


# ------------------------------------------------------------------ start
def test_without_the_right_to_delete_nothing_but_one_issue_is_created(base_url, search, lines):
    p = Proxy(base_url, *AGENT, "SUP", log=lines.append)
    with pytest.raises(CannotCleanUp, match="HTTP 403"):
        p.start(seed=True)
    assert len(left(search)) == 1


def test_the_words_for_a_wrong_token_are_passed_on_and_other_texts_are_not(proxy, story, mock):
    """A wrong token gets a plain sentence, not JSON. It is the same on every site, and a story expects it."""
    r = httpx.get(f"{proxy.url}{API}/myself", auth=("story@example.com", "wrong"))
    assert (r.status_code, r.text) == (401, "Client must be authenticated to access this resource.")
    mock.post("/faults", json=[{"path": f"{API}/myself", "status": 401, "html": "content of the site"}])
    r = story.get(f"{API}/myself")
    assert r.status_code == 401 and "content" not in r.text and "was not JSON" in r.text


@pytest.mark.parametrize("url", ["http://jira.example.com", "https://jira.example.com/jira", "ftp://127.0.0.1",
                                 "https://user@jira.example.com"])
def test_the_login_is_sent_over_https_to_a_bare_site_only(url):
    with pytest.raises(ValueError):
        Proxy(url, *ADMIN, "SUP")


def test_the_issues_that_the_reading_stories_need(start, client, search):
    p = start(seed=True)
    keys = search(f'labels = "{p.run_label}"')
    assert len(keys) >= 10
    issues = [client.get(f"{API}/issue/{k}").json()["fields"] for k in keys]
    assert {"new", "indeterminate", "done"} <= {i["status"]["statusCategory"]["key"] for i in issues}
    assert {"Task", "Bug", "Story", "Epic"} <= {i["issuetype"]["name"] for i in issues}
    assert any("leak" in i["labels"] for i in issues) and any(i["priority"]["name"] == "High" for i in issues)
    assert any(i.get("parent") for i in issues)
    assert sum(client.get(f"{API}/issue/{k}/comment").json()["total"] for k in keys) > 0
    assert sum(client.get(f"{API}/issue/{k}/worklog").json()["total"] for k in keys) > 0
    waits = [(i, entry["inwardIssue"]) for i in issues for entry in i["issuelinks"] if "inwardIssue" in entry]
    assert [(i["status"]["statusCategory"]["key"], other["fields"]["status"]["statusCategory"]["key"], other["key"] in keys)
            for i, other in waits] == [("new", "new", True)]
    assert p.cleanup() == 0 and left(search) == []


def test_story_issues_are_put_into_a_sprint_of_the_project(start, mock, client, search, lines):
    mock.post("/change", json={"add_board": "SUP", "type": "simple", "sprints": ["Sprint 1"]}).raise_for_status()
    p = start(seed=True)
    keys = search(f'labels = "{p.run_label}"')
    sprints = [client.get(f"{API}/issue/{k}").json()["fields"]["customfield_10020"] for k in keys]
    assert [s[0]["name"] for s in sprints if s] == ["Sprint 1"] * 3, lines[-4:]
    # a client still may not: the guard does not know whose sprint a number is
    assert httpx.put(f"{p.url}{API}/issue/{keys[0]}", auth=STORY, params={"notifyUsers": "false"},
                     json={"fields": {"customfield_10020": 1}}).status_code == 403


def test_a_project_without_a_sprint_is_no_reason_to_stop(start, lines):
    start(seed=True)  # SUP has a kanban board only
    assert "no sprint for the story issues" in lines


def test_the_command_gets_the_proxy_and_never_the_token(base_url, search, monkeypatch, tmp_path):
    monkeypatch.setenv("JIRA_TEST_API_TOKEN", "must-not-be-inherited")
    out = tmp_path / "env.json"
    code = f"import json, os; json.dump(dict(os.environ), open({str(out)!r}, 'w')); raise SystemExit(7)"
    status = main(["--", sys.executable, "-c", code],
                  credentials={"URL": base_url, "EMAIL": ADMIN[0], "API_TOKEN": ADMIN[1], "PROJECT": "SUP"})
    env = json.loads(out.read_text())
    assert status == 7
    assert env["JIRA_STORY_API_TOKEN"] == PLACEHOLDER and env["JIRA_STORY_PROJECT"] == "SUP"
    assert env["JIRA_STORY_SPRINT_PROJECT"] == "SUP"  # there is one test project on a site
    assert env["JIRA_STORY_URL"].startswith("http://127.0.0.1:") and env["JIRA_STORY_URL"].endswith(env["JIRA_STORY_HOST"])
    assert env["JIRA_STORY_LABEL"].startswith("duckdb-jira-run-") and env["JIRA_STORY_EMAIL"] == "story@example.com"
    assert env["JIRA_STORY_POINTS_FIELD"].startswith("customfield_")
    assert not [n for n in env if n.startswith("JIRA_TEST_")] and ADMIN[1] not in env.values()
    assert left(search) == []


@pytest.mark.parametrize("more", [{"expand": "changelog"}, {"properties": ["duckdb-jira"]}])
def test_a_search_that_brings_more_than_ids_is_checked(story, mock, more):
    mock.post("/faults", json=[{"path": f"{API}/issue/bulkfetch", "set": {"issues": [MOVED]}}])
    assert story.post(f"{API}/search/jql", json={"jql": "project = SUP", "fields": ["id"], **more}).status_code == 403


def test_boards_and_sprints_of_other_projects_are_taken_out(story, mock):
    place = {"projectKey": "SUP", "projectId": int(SUP_ID)}
    ours = {"id": 1, "name": "ours", "type": "scrum", "location": place}
    theirs = {"id": 9, "name": "their roadmap", "type": "scrum", "location": {"projectKey": "DEV", "projectId": 10000}}
    mock.post("/faults", json=[{"path": "/rest/agile/1.0/board", "set": {"values": [theirs, ours, {"id": 3, "name": "no place"}]}}])
    r = story.get("/rest/agile/1.0/board", params={"projectKeyOrId": "SUP"})
    assert [b["id"] for b in r.json()["values"]] == [1]
    assert story.get("/rest/agile/1.0/board/9/sprint").status_code == 403
    mock.post("/faults", json=[{"path": "/rest/agile/1.0/board/1/sprint", "set": {"values": [
        {"id": 5, "originBoardId": 1, "name": "ours"}, {"id": 6, "originBoardId": 9, "goal": "their secret"}]}}])
    r = story.get("/rest/agile/1.0/board/1/sprint")
    assert r.status_code == 200 and [s["id"] for s in r.json()["values"]] == [5], r.text


def test_fields_of_other_projects_and_pictures_of_people_are_taken_out(story, mock):
    mock.post("/faults", json=[{"path": f"{API}/myself", "set": {"avatarUrls": {"48x48": "https://pictures.example.com/hash"}, "x": [
        {"id": "a"}, {"id": "b", "scope": {"type": "PROJECT", "project": {"id": "10000"}}},
        {"id": "c", "scope": {"type": "PROJECT", "project": {"id": SUP_ID}}}]}}])
    r = story.get(f"{API}/myself")
    assert "avatarUrls" not in r.json() and [e["id"] for e in r.json()["x"]] == ["a", "c"]


def test_a_site_that_cannot_be_reached_is_not_named(capsys):
    with socket.socket() as free:
        free.bind(("127.0.0.1", 0))
        port = free.getsockname()[1]
    status = main(["--", "true"], credentials={"URL": f"http://localhost:{port}", "EMAIL": ADMIN[0], "API_TOKEN": ADMIN[1],
                                               "PROJECT": "SUP"})
    out = capsys.readouterr()
    assert status == 1 and str(port) not in out.out + out.err and "cannot be reached" in out.err


def test_a_signal_ends_the_run_with_a_cleanup(base_url, search):
    code = ("import sys; sys.path[:0] = ['contract', '.']; from proxy import main; "
            f"sys.exit(main([], credentials={{'URL': {base_url!r}, 'EMAIL': {ADMIN[0]!r}, "
            f"'API_TOKEN': {ADMIN[1]!r}, 'PROJECT': 'SUP'}}))")
    process = subprocess.Popen([sys.executable, "-c", code], cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                               text=True)
    try:
        assert any(line.startswith("export JIRA_STORY_URL=") for line in iter(process.stdout.readline, ""))
        process.stdout.readline()
        assert left(search)
        process.send_signal(signal.SIGTERM)
        assert process.wait(timeout=30) == 0
    finally:
        process.kill()
        process.wait()
        process.stdout.close()
    assert left(search) == []


def test_an_optional_value_that_the_project_refuses_is_left_out(start, mock, search, lines):
    # the tenth POST under /issue is the create of the first bug, the first with a priority
    mock.post("/faults", json=[{"path": f"{API}/issue", "method": "POST", "skip": 9, "status": 400}])
    p = start(seed=True)
    assert f"POST {API}/issue -> 400" in lines and len(search(f'labels = "{p.run_label}"')) == 12


def test_another_login_reads_only_what_the_proxy_can_still_see(proxy, story, mock):
    """What the proxy's login cannot find, it cannot vouch for: the other login may see more."""
    find(story, "project = SUP AND key = SUP-2", fields=["summary"])
    gone = {"path": f"{API}/issue/bulkfetch", "set": {"issues": []}}
    mock.post("/faults", json=[gone])
    assert story.get(f"{API}/issue/SUP-2/comment").status_code == 200  # the same login: the site answers itself
    mock.post("/faults", json=[gone])
    assert httpx.get(f"{proxy.url}{API}/issue/SUP-2/comment", auth=AGENT).status_code == 403


# ---------------------------------------------------------------- how much a run may create
def test_a_run_creates_no_more_issues_than_allowed(start, sent):
    p = start(max_issues=3)  # the issue that proves the clean-up counts too
    with httpx.Client(base_url=p.url, auth=STORY, timeout=30.0) as c:
        create(c, p)
        sent.forget()
        two = c.post(f"{API}/issue/bulk", json={"issueUpdates": [fields(p), fields(p)]})
        assert (two.status_code, sent()) == (403, [])
        assert "at most 3 issues" in two.text
        made = create(c, p)
        assert c.delete(f"{API}/issue/{made['id']}").status_code == 204
        assert c.post(f"{API}/issue", json=fields(p)).status_code == 403  # a deleted one still counts
    assert p.cleanup() == 0


def test_the_limit_holds_for_requests_at_the_same_time(start):
    p = start(max_issues=6, streams=4)
    with httpx.Client(base_url=p.url, auth=STORY, timeout=30.0) as c, ThreadPoolExecutor(8) as pool:
        codes = list(pool.map(lambda _: c.post(f"{API}/issue", json=fields(p)).status_code, range(12)))
        assert sorted(codes) == [201] * 5 + [403] * 7
    assert p.cleanup() == 0


# ------------------------------------------------------------------ files
CHECKED = {"X-Atlassian-Token": "no-check"}
NOT_OURS = "proxy: refused, not sent: "


def attach(story, issue, content=b"a;b\n", name="a.csv", headers=CHECKED, kind="text/csv"):
    return story.post(f"{API}/issue/{issue}/attachments", files=[("file", (name, content, kind))], headers=headers)


def download(story, file_id, **params):
    return story.get(f"{API}/attachment/content/{file_id}", params=params or {"redirect": "false"})


@pytest.mark.parametrize("content, kind", [
    (b"", "text/plain"), (bytes(range(256)), "application/pdf"), (b'{"self": "as it is"', "application/json"),
    ("Müller".encode("iso-8859-1"), "application/octet-stream"), (b"x" * (3 << 20), "text/plain")],
    ids=["empty", "binary", "json", "latin-1", "larger than a body"])
def test_a_file_of_the_run_goes_up_and_comes_down_as_it_is(proxy, story, content, kind):
    mine = create(story, proxy)
    r = attach(story, mine["key"], content, "R&D.bin", kind=kind)
    assert r.status_code == 200, r.text
    (made,) = r.json()
    assert made["filename"] == "R&D.bin" and made["content"].startswith(proxy.url) and "emailAddress" not in r.text
    r = download(story, made["id"])
    assert (r.status_code, r.content, r.headers["Content-Type"]) == (200, content, kind)
    assert r.headers["Content-Length"] == str(len(content)) and r.headers["X-AACCOUNTID"]
    assert r.headers["Content-Disposition"].startswith("attachment;") and r.headers["Accept-Ranges"] == "bytes"
    assert story.get(f"{API}/attachment/{made['id']}").json()["size"] == len(content)
    assert story.get(f"{API}/attachment/meta").json()["enabled"] is True


def test_a_file_that_holds_the_address_of_the_site_is_not_rewritten(base_url, proxy, story):
    mine = create(story, proxy)
    content = base_url.encode()
    assert download(story, attach(story, mine["id"], content).json()[0]["id"]).content == content


def test_the_proxy_does_not_add_the_header_of_an_upload(proxy, story, mock, sent):
    mine = create(story, proxy)
    r = attach(story, mine["key"], headers={})
    assert r.status_code == 404 and "not JSON" in r.json()["errorMessages"][0]
    assert mock.get("/attachments").json()[-1]["issue"] != mine["key"]


def test_the_header_of_an_upload_goes_out_for_an_upload_alone(proxy, story, monkeypatch):
    mine = create(story, proxy)
    seen, stream = [], proxy._http.stream

    def watched(method, url, **more):
        seen.append((method, urlsplit(url).path, more["headers"].get("X-Atlassian-Token")))
        return stream(method, url, **more)
    monkeypatch.setattr(proxy._http, "stream", watched)
    (made,) = attach(story, mine["key"]).json()
    story.get(f"{API}/myself", headers=CHECKED)
    story.get(f"{API}/attachment/content/{made['id']}?redirect=false", headers=CHECKED)
    story.put(f"{API}/issue/{mine['key']}?notifyUsers=false", json={"fields": {"summary": "x"}}, headers=CHECKED)
    assert [token for _, _, token in seen if token] == ["no-check"]
    assert [path for _, path, token in seen if token] == [f"{API}/issue/{mine['key']}/attachments"]


def test_files_go_to_issues_of_the_run_only(story, client, sent):
    theirs = client.get(f"{API}/issue/SUP-2").json()
    find(story, "project = SUP AND key = SUP-2", fields=["id"])  # listed is not made
    sent.forget()
    for issue in ("SUP-2", theirs["id"], "SUP-999"):
        r = attach(story, issue)
        assert r.status_code == 403 and r.json()["errorMessages"][0].startswith(NOT_OURS)
    assert sent() == []


@pytest.mark.parametrize("content_type, body", [
    ("application/json", b"{}"), ("multipart/form-data", b""), ("multipart/form-data; boundary=b", b"--b\r\n"),
    ("multipart/form-data; boundary=b", b"--b--\r\n"),
    ("multipart/form-data; boundary=b",
     b'--b\r\nContent-Disposition: form-data; name="other"; filename="a"\r\n\r\nx\r\n--b--\r\n'),
    ("multipart/form-data; boundary=b", b'--b\r\nContent-Disposition: form-data; name="file"\r\n\r\nx\r\n--b--\r\n'),
])
def test_an_upload_that_is_not_one_of_files_is_not_sent(proxy, story, sent, content_type, body):
    mine = create(story, proxy)
    sent.forget()
    r = story.post(f"{API}/issue/{mine['key']}/attachments", content=body, headers=CHECKED | {"Content-Type": content_type})
    assert r.status_code == 403 and sent() == []


def test_an_upload_with_a_query_or_of_too_many_bytes_is_not_sent(proxy, story, sent):
    mine = create(story, proxy)
    sent.forget()
    r = story.post(f"{API}/issue/{mine['key']}/attachments?x=1", files=[("file", ("a", b"x"))], headers=CHECKED)
    assert r.status_code == 403
    assert attach(story, mine["key"], b"x" * ((8 << 20) + 1)).status_code == 403
    assert sent() == []


def test_an_upload_to_an_issue_that_was_moved_is_not_sent(proxy, story, mock, sent):
    mine = create(story, proxy)
    moved(mock, mine)
    sent.forget()
    assert attach(story, mine["key"]).status_code == 403
    assert [e["path"] for e in sent()] == [f"{API}/issue/bulkfetch"]


def test_only_files_of_the_run_come_down_and_only_without_a_redirect(proxy, story, mock, sent):
    mine = create(story, proxy)
    (made,) = attach(story, mine["key"]).json()
    theirs = mock.get("/attachments").json()[0]["id"]
    sent.forget()
    for r in (download(story, theirs), story.get(f"{API}/attachment/{theirs}"), download(story, made["id"], redirect="true"),
              story.get(f"{API}/attachment/content/{made['id']}"), story.delete(f"{API}/attachment/{made['id']}")):
        assert r.status_code == 403
    assert sent() == []


def test_a_bulkfetch_of_an_own_issue_shows_files_that_may_be_read(proxy, story, mock):
    mine = create(story, proxy)
    mock.post("/change", json={"add_attachment": mine["key"], "filename": "theirs", "content": "t"}).raise_for_status()
    file_id = mock.get("/attachments").json()[-1]["id"]
    assert download(story, file_id).status_code == 403
    r = story.post(f"{API}/issue/bulkfetch", json={"issueIdsOrKeys": [mine["id"]], "fields": ["attachment"]})
    assert r.status_code == 200 and download(story, file_id).content == b"t"


def test_a_download_is_never_redirected(proxy, story, mock, sent):
    (made,) = attach(story, create(story, proxy)["key"]).json()
    mock.post("/faults", json=[{"path": f"{API}/attachment/content/", "status": 303,
                                "headers": {"Location": "https://elsewhere.example.com/x"}}])
    sent.forget()
    r = download(story, made["id"])
    assert r.status_code == 502 and "location" not in r.headers and len(sent()) == 1


def test_what_the_site_refuses_of_files_reaches_the_client(proxy, story, mock):
    mine = create(story, proxy)
    r = attach(story, mine["key"], name="a" * 600)
    assert (r.status_code, r.json()["detail"]) == (413, "Maximum upload size exceeded")
    (made,) = attach(story, mine["key"]).json()
    mock.post("/faults", json=[{"path": f"{API}/attachment/content/", "drop": "after", "cut": 1}])
    assert download(story, made["id"]).status_code == 502


def test_the_log_holds_no_file_names(proxy, story, lines):
    mine = create(story, proxy)
    (made,) = attach(story, mine["id"], name="private.csv").json()
    download(story, made["id"])
    assert f"POST {API}/issue/N/attachments -> 200" in lines and f"GET {API}/attachment/content/N -> 200" in lines
    assert "private" not in "\n".join(lines)
