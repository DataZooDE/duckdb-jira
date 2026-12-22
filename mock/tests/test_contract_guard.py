"""The limits of the contract suite on a real site hold before any request is sent."""

import pytest

from guard import LABEL, Forbidden, Guard

API = "/rest/api/3"


@pytest.fixture
def guard():
    return Guard("DUCK", "run-1", {"10001", "DUCK-1"})


def create(**fields):
    return {"fields": {"project": {"key": "DUCK"}, "summary": "x", "labels": [LABEL, "run-1"], **fields}}


ALLOWED = [
    ("GET", f"{API}/myself", {}, None),
    ("GET", f"{API}/project/DUCK/versions", {}, None),
    ("GET", "/rest/agile/1.0/board", {"projectKeyOrId": "DUCK"}, None),
    ("GET", f"{API}/issue/10001", {}, None),
    ("GET", f"{API}/search/jql", {"jql": 'project = "DUCK" AND (key = "DUCK-1")'}, None),
    ("POST", f"{API}/search/jql", {}, {"jql": 'project = "DUCK" AND (key = "DUCK-1")'}),
    ("POST", f"{API}/search/jql", {}, {"jql": 'project = "DUCK" AND (a = ")\\"" OR (b = 1)) ORDER BY id'}),
    ("POST", f"{API}/jql/parse", {"validation": "strict"}, {"queries": ["nonsense = 1"]}),
    ("POST", f"{API}/issue", {}, create()),
    ("POST", f"{API}/issue", {}, create(assignee=None)),
    ("POST", f"{API}/issue/bulk", {}, {"issueUpdates": [create(), create()]}),
    ("POST", f"{API}/issue/bulkfetch", {}, {"issueIdsOrKeys": ["10001"]}),
    ("PUT", f"{API}/issue/10001", {"notifyUsers": "false"}, {"fields": {"summary": "y"}}),
    ("POST", f"{API}/issue/DUCK-1/transitions", {}, {"transition": {"id": "11"}}),
    ("DELETE", f"{API}/issue/10001", {}, None),
]

REFUSED = [
    ("GET", f"{API}/project/TEST", {}, None),
    ("GET", f"{API}/project/search", {}, None),
    ("GET", f"{API}/users/search", {}, None),
    ("GET", "/rest/agile/1.0/board", {}, None),
    ("GET", f"{API}/issue/TEST-1", {}, None),
    ("GET", f"{API}/search/jql", {"jql": "ORDER BY key"}, None),
    ("POST", f"{API}/search/jql", {}, {"jql": 'project = "TEST"'}),
    ("POST", f"{API}/search/jql", {}, {"jql": 'project = "DUCK" AND (a = 1) OR (project = "TEST")'}),
    ("POST", f"{API}/search/jql", {}, {"jql": 'project = "DUCK" AND (a = "\\")"'}),
    ("POST", f"{API}/search/approximate-count", {}, {"jql": "project IS NOT EMPTY"}),
    ("POST", f"{API}/issue", {}, create(project={"key": "TEST"})),
    ("POST", f"{API}/issue", {}, create(labels=[LABEL])),
    ("POST", f"{API}/issue", {}, create(assignee={"accountId": "5b10"})),
    ("POST", f"{API}/issue", {}, create(description={"content": [{"type": "mention", "attrs": {"id": "5b10"}}]})),
    ("POST", f"{API}/issue/bulk", {}, {"issueUpdates": [create(), create(project={"key": "TEST"})]}),
    ("POST", f"{API}/issue/bulkfetch", {}, {"issueIdsOrKeys": ["10001", "10002"]}),
    ("PUT", f"{API}/issue/10001", {}, {"fields": {"summary": "notifies"}}),
    ("PUT", f"{API}/issue/10002", {"notifyUsers": "false"}, {"fields": {}}),
    ("DELETE", f"{API}/issue/10002", {}, None),
    ("DELETE", f"{API}/project/DUCK", {}, None),
    ("PUT", f"{API}/project/DUCK", {}, {}),
    ("POST", f"{API}/field", {}, {}),
    ("POST", f"{API}/user", {}, {}),
    ("POST", f"{API}/webhook", {}, {}),
    ("POST", f"{API}/issue/DUCK-1/watchers", {}, {}),
]


@pytest.mark.parametrize("request_", ALLOWED, ids=lambda r: f"{r[0]} {r[1]}")
def test_allowed(guard, request_):
    guard.check(*request_)


@pytest.mark.parametrize("request_", REFUSED, ids=lambda r: f"{r[0]} {r[1]}")
def test_refused(guard, request_):
    with pytest.raises(Forbidden):
        guard.check(*request_)


def test_scope_keeps_the_order(guard):
    assert guard.scope("a = 1 OR b = 2 ORDER BY id") == 'project = "DUCK" AND (a = 1 OR b = 2) ORDER BY id'
