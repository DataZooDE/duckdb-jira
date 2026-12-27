"""The limits of the contract suite on a real site hold before any request is sent."""

import pytest

from guard import LABEL, Forbidden, Guard
from proxy import read_params

API = "/rest/api/3"


@pytest.fixture
def guard():
    return Guard("DUCK", "run-1", {"10001", "DUCK-1"})


def create(**fields):
    return {"fields": {"project": {"key": "DUCK"}, "summary": "x", "labels": [LABEL, "run-1"], **fields}}


def link(source, target, **more):
    return {"type": {"name": "Blocks"}, "inwardIssue": source, "outwardIssue": target, **more}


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
    ("GET", f"{API}/issue/10001/comment", {}, None),
    ("POST", f"{API}/issue/10001/comment", {}, {"body": {"type": "doc"}}),
    ("POST", f"{API}/issue/10001/worklog", {"notifyUsers": "false"}, {"timeSpentSeconds": 60}),
    ("POST", f"{API}/issueLink", {}, link({"id": "10001"}, {"key": "DUCK-1"})),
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
    ("POST", f"{API}/issue/10002/comment", {}, {"body": {"type": "doc"}}),
    ("POST", f"{API}/issue/10001/comment", {}, {"body": {"content": [{"type": "mention", "attrs": {"id": "5b10"}}]}}),
    ("POST", f"{API}/issue/10001/worklog", {}, {"timeSpentSeconds": 60}),
    ("DELETE", f"{API}/issue/10001/comment", {}, None),
    ("POST", f"{API}/issueLink", {}, link({"id": "10001"}, {"key": "TEST-1"})),
    ("POST", f"{API}/issueLink", {}, link({"id": "10002"}, {"key": "DUCK-1"})),
    ("POST", f"{API}/issueLink", {}, link({"id": "10001", "key": "TEST-1"}, {"key": "DUCK-1"})),
    ("POST", f"{API}/issueLink", {}, link({"id": "10001"}, {})),
    ("POST", f"{API}/issueLink", {}, link({"id": "10001"}, {"key": "DUCK-1"}, comment={"body": "x"})),
    ("POST", f"{API}/issueLinkType", {}, {"name": "x"}),
    ("DELETE", f"{API}/issueLink/10001", {}, None),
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


# ------------------------------------------------------------------ both modes
@pytest.mark.parametrize("jql", [
    """project = "DUCK" AND (a = '(') OR project = "TEST" OR b = ')')""",
    'project = "DUCK" AND (a = 1) OR project = "TEST" OR (b = 2)',
])
def test_a_quoted_parenthesis_does_not_open_the_scope(guard, jql):
    with pytest.raises(Forbidden):
        guard.check("POST", f"{API}/search/jql", {}, {"jql": jql})


@pytest.mark.parametrize("path", [
    f"{API}/issue/10001/../10002", f"{API}//issue/10001", f"{API}/issue/10001%2F..", f"{API}/project/DUCK/..",
    f"{API}/issue/10001;a=b", f"{API}/issue/10001/", f"{API}/project/.", "rest/api/3/myself", f"{API}\\issue\\10001",
])
def test_a_path_that_is_not_plain_is_refused(guard, path):
    with pytest.raises(Forbidden):
        guard.check("GET", path, {}, None)


@pytest.mark.parametrize("request_", [
    ("POST", f"{API}/issue/10001/changelog", {}, {}),
    ("DELETE", f"{API}/issue/10001/transitions", {}, None),
    ("POST", f"{API}/issue/10001/transitions", {}, {"transition": {"id": "11"}, "update": {"issuelinks": []}}),
    ("POST", f"{API}/issue/10001/transitions", {}, {"transition": {"id": "11"}, "fields": {"parent": {"key": "TEST-1"}}}),
    ("PATCH", f"{API}/issue/10001", {"notifyUsers": "false"}, {}),
    ("POST", f"{API}/issue", {}, create(parent={"key": "TEST-1"})),
    ("POST", f"{API}/issue", {}, {**create(), "update": {"issuelinks": [{"add": {"outwardIssue": {"key": "TEST-1"}}}]}}),
    ("PUT", f"{API}/issue/10001", {"notifyUsers": "false"}, {"update": {"issuelinks": []}}),
    ("PUT", f"{API}/issue/10001", {"notifyUsers": "false"}, {"fields": {"project": {"key": "TEST"}}}),
    ("PUT", f"{API}/issue/10001", {"notifyUsers": "false"}, {"fields": {"parent": {"id": "999"}}}),
], ids=lambda r: f"{r[0]} {r[1]}")
def test_refused_in_every_mode(guard, request_):
    with pytest.raises(Forbidden):
        guard.check(*request_)


# ------------------------------------------------------------------ strict: what the proxy asks
@pytest.fixture
def strict():
    return Guard("DUCK", "run-1", {"10001", "DUCK-1"}, strict=True, project_id="10000", listed={"10002", "DUCK-2"}, boards={"7"})


def search(jql):
    return ("POST", f"{API}/search/jql", {}, {"jql": jql})


SCOPED = [
    'project = DUCK', 'project = "DUCK"', "project = 'duck'", "project = 10000", "project IN (10000)", 'project in (DUCK, "10000")',
    "a = 1 AND project = 10000 AND (b = 2 OR c = 3)", "project IN (10000) AND (x = 1) ORDER BY created DESC, key",
    '(project = 10000 AND a = 1) AND b = 2', 'summary ~ "project = TEST" AND project = DUCK',
]
UNSCOPED = [
    "", "ORDER BY created", "a = 1", "project = TEST", "project IN (10000, 10001)", "project != DUCK", "NOT project = DUCK",
    "project NOT IN (10000)", "project = DUCK OR a = 1", "a = 1 OR project = DUCK", "project = DUCK AND a = 1 OR b = 2",
    "(project = DUCK OR project = TEST) AND a = 1", "NOT (project = DUCK AND a = 1)", "a = 1 AND (project = DUCK OR b = 2)",
    'summary ~ "x AND project = DUCK"', "project = DUCK || project = TEST", "project = DUCK AND a = 1 || b = 2",
    "project = DUCK && a = 1", "project = DUCK AND a = 1 /* x */", "project = DUCK) OR (project = TEST",
    'project = DUCK AND a = "x', "project = currentProject()", "project = EMPTY", "project is EMPTY",
    "project = DUCK AND issue in linkedIssues(TEST-1)", "project = DUCK AND status WAS Done", "(" * 3000 + "project = DUCK",
    "project = DUCK AND a = " + "x" * 30000, 'project = DUCK AND a = "\\uZZZZ"', "project=DUCK AND a=1|project=TEST",
]


@pytest.mark.parametrize("jql", SCOPED)
def test_a_search_inside_the_project_passes(strict, jql):
    for request_ in (search(jql), ("GET", f"{API}/search/jql", {"jql": jql}, None),
                     ("POST", f"{API}/search/approximate-count", {}, {"jql": jql})):
        _, body = strict.admit(*request_)


@pytest.mark.parametrize("jql", UNSCOPED, ids=lambda j: j[:40])
def test_a_search_that_could_leave_the_project_is_refused(strict, jql):
    for request_ in (search(jql), ("GET", f"{API}/search/jql", {"jql": jql}, None)):
        with pytest.raises(Forbidden):
            strict.admit(*request_)


def test_the_site_gets_a_jql_that_the_guard_wrote(strict):
    _, body = strict.admit(*search("""project in (DUCK) AND (labels='a "b" \\\\' OR key >= DUCK-3) AND resolution is empty
                                      order by "Story Points" desc, created"""))
    assert body["jql"] == ('project = 10000 AND (project IN (DUCK) AND (labels = "a \\"b\\" \\\\" OR key >= DUCK-3) '
                           'AND resolution IS empty) ORDER BY "Story Points" DESC, created')
    params, _ = strict.admit("GET", f"{API}/search/jql", {"jql": "project = DUCK"}, None)
    assert params["jql"] == "project = 10000 AND (project = DUCK)"


STRICT_ALLOWED = [
    ("GET", f"{API}/issue/10002", {"fields": "summary,project"}, None),
    ("GET", f"{API}/issue/DUCK-2/comment", {"startAt": "0"}, None),
    ("GET", f"{API}/issue/10002/worklog", {}, None),
    ("GET", f"{API}/issue/10002/changelog", {}, None),
    ("GET", f"{API}/priority/search", {}, None),
    ("GET", f"{API}/resolution/search", {}, None),
    ("GET", f"{API}/users/search", {"startAt": "50"}, None),
    ("GET", f"{API}/mypermissions", {"projectKey": "DUCK", "permissions": "BROWSE_PROJECTS"}, None),
    ("GET", f"{API}/project/search", {}, None),
    ("GET", f"{API}/project/search", read_params("startAt=0&status=live&status=archived&expand=lead"), None),
    ("GET", f"{API}/project/10000/components", {}, None),
    ("GET", "/rest/agile/1.0/board", {"projectKeyOrId": "10000"}, None),
    ("GET", "/rest/agile/1.0/board/7/sprint", {}, None),
    ("POST", f"{API}/issue/bulkfetch", {}, {"issueIdsOrKeys": ["10001", "DUCK-2"], "fields": ["summary"]}),
    ("POST", f"{API}/changelog/bulkfetch", {}, {"issueIdsOrKeys": ["10002"], "fieldIds": ["status"]}),
    ("POST", f"{API}/issue", {}, create(project={"id": "10000"}, parent={"key": "DUCK-1"}, duedate="2026-01-01")),
    ("POST", f"{API}/issue", {}, {**create(), "properties": [{"key": "duckdb-jira", "value": {"marker": 5}}]}),
    ("PUT", f"{API}/issue/10001", {"notifyUsers": "false"}, {"fields": {"labels": [LABEL, "run-1", "x"]}}),
    ("POST", f"{API}/issue/10001/transitions", {}, {"transition": {"id": "11"}, "fields": {"resolution": {"name": "Done"}}}),
    ("POST", f"{API}/issue/10001/comment", {}, {"body": {"type": "doc", "version": 1, "content": []}}),
    ("POST", f"{API}/issue/DUCK-1/worklog", {"notifyUsers": "false"}, {"timeSpentSeconds": 60}),
]

STRICT_REFUSED = [
    ("GET", f"{API}/issue/10003", {}, None),
    ("GET", f"{API}/issue/duck-1", {}, None),
    ("GET", f"{API}/issue/10001", {"jql": "x"}, None),
    ("GET", f"{API}/project/search", {"status": "deleted"}, None),
    ("GET", f"{API}/issue/10001", read_params("status=live&status=archived"), None),
    ("GET", f"{API}/issue/10001/watchers", {}, None),
    ("GET", f"{API}/issue/10001/remotelink", {}, None),
    ("GET", f"{API}/project/DUCK/role", {}, None),
    ("GET", f"{API}/project/10001", {}, None),
    ("GET", f"{API}/mypermissions", {}, None),
    ("GET", f"{API}/mypermissions", {"projectKey": "DUCK", "projectId": "10001"}, None),
    ("GET", f"{API}/search", {"jql": "project = DUCK"}, None),
    ("GET", "/rest/agile/1.0/board/8/sprint", {}, None),
    ("GET", "/rest/agile/1.0/board", {"projectKeyOrId": "TEST"}, None),
    ("GET", f"{API}/myself", {}, {"a": 1}),
    ("GET", "/_edge/tenant_info", {}, None),
    ("POST", f"{API}/issue/bulkfetch", {}, {"issueIdsOrKeys": ["10003"]}),
    ("POST", f"{API}/issue/bulkfetch", {}, {"issueIdsOrKeys": [10001]}),
    ("POST", f"{API}/issue/bulkfetch", {}, {"issueIdsOrKeys": "10001"}),
    ("POST", f"{API}/changelog/bulkfetch", {}, {"issueIdsOrKeys": ["10003"]}),
    ("POST", f"{API}/changelog/bulkfetch", {}, {"issueIdsOrKeys": ["10001"], "nextPageToken": "made-up"}),
    ("POST", f"{API}/search/jql", {}, {"jql": "project = DUCK", "nextPageToken": "made-up"}),
    ("POST", f"{API}/search/jql", {}, {"jql": "project = DUCK", "reconcileIssues": [10003]}),
    ("POST", f"{API}/search/jql", {}, {"jql": "project = DUCK", "bogus": 1}),
    ("POST", f"{API}/search/jql", {"jql": "project = TEST"}, {"jql": "project = DUCK"}),
    ("POST", f"{API}/search/jql", {}, {}),
    ("POST", f"{API}/jql/parse", {}, {"queries": "x"}),
    ("POST", f"{API}/comment/list", {}, {"ids": [1]}),
    ("POST", f"{API}/issue/10002/comment", {}, {"body": {}}),
    ("PUT", f"{API}/issue/10002", {"notifyUsers": "false"}, {"fields": {"summary": "listed, not made by this run"}}),
    ("DELETE", f"{API}/issue/10002", {}, None),
    ("DELETE", f"{API}/issue/10001", {"enableSomething": "1"}, None),
    ("POST", f"{API}/issue/10001/comment", {}, {"body": {}, "visibility": {"type": "role", "value": "x"}}),
    ("POST", f"{API}/issue/10001/worklog", {}, {"timeSpentSeconds": 60}),
    ("POST", f"{API}/issue/10001/transitions", {}, {"transition": {"id": "11"}, "update": {"comment": []}}),
    ("POST", f"{API}/issue/10001/transitions", {}, {"transition": {"id": "11"}, "fields": {"parent": {"key": "DUCK-1"}}}),
    ("POST", f"{API}/issue", {}, create(customfield_10020=42)),
    ("POST", f"{API}/issue", {}, create(customfield_10032={"id": "5b10"})),
    ("POST", f"{API}/issue", {}, create(security={"id": "1"})),
    ("POST", f"{API}/issue", {}, create(project={"id": "10001"})),
    ("POST", f"{API}/issue", {}, {**create(), "transition": {"id": "31"}}),
    ("POST", f"{API}/issue", {}, {**create(), "historyMetadata": {}}),
    ("POST", f"{API}/issue/bulk", {}, {"issueUpdates": [create()] * 51}),
    ("POST", f"{API}/issue/bulk", {}, {"issueUpdates": []}),
    ("PUT", f"{API}/issue/10001", {"notifyUsers": "false"}, {"fields": {"labels": ["mine no more"]}}),
    ("PUT", f"{API}/issue/10001", {"notifyUsers": "false"}, {"fields": {"nonsense": 1}}),
    ("PUT", f"{API}/issue/10001", {"notifyUsers": "false", "overrideScreenSecurity": "true"}, {"fields": {}}),
]


@pytest.mark.parametrize("request_", STRICT_ALLOWED, ids=lambda r: f"{r[0]} {r[1]}")
def test_strict_allows(strict, request_):
    strict.admit(*request_)


@pytest.mark.parametrize("request_", STRICT_REFUSED, ids=lambda r: f"{r[0]} {r[1]}")
def test_strict_refuses(strict, request_):
    with pytest.raises(Forbidden):
        strict.admit(*request_)


def test_what_answers_teach(strict):
    jql = strict.admit(*search("project = DUCK"))[1]["jql"]
    strict.learn("POST", f"{API}/search/jql", {}, {"jql": jql}, 200,
                 {"issues": [{"id": "10005", "key": "DUCK-5"}, {"id": "10006"}], "nextPageToken": "t1"})
    strict.admit("GET", f"{API}/issue/DUCK-5", {}, None)
    strict.admit("POST", f"{API}/search/jql", {}, {"jql": "project = DUCK", "nextPageToken": "t1"})
    with pytest.raises(Forbidden):  # the token belongs to another query
        strict.admit("POST", f"{API}/search/jql", {}, {"jql": "project = DUCK AND a = 1", "nextPageToken": "t1"})
    with pytest.raises(Forbidden):  # listed is not made
        strict.admit("DELETE", f"{API}/issue/10006", {}, None)
    strict.learn("POST", f"{API}/issue/bulkfetch", {}, {}, 200, {"issues": [{"id": "10006", "key": "DUCK-6"}, {"id": "9", "key": "X-1"}]})
    strict.admit("GET", f"{API}/issue/DUCK-6", {}, None)
    with pytest.raises(Forbidden):  # a read brings no new ids
        strict.admit("GET", f"{API}/issue/9", {}, None)
    strict.learn("POST", f"{API}/issue", {}, {}, 201, {"id": "10007", "key": "DUCK-7"})
    strict.admit("DELETE", f"{API}/issue/DUCK-7", {}, None)
    strict.learn("POST", f"{API}/issue/bulk", {}, {}, 201, {"issues": [{"id": "10008", "key": "DUCK-8"}], "errors": [{}]})
    strict.admit("DELETE", f"{API}/issue/10008", {}, None)
    strict.learn("GET", "/rest/agile/1.0/board", {"projectKeyOrId": "DUCK"}, None, 200, {"values": [{"id": 9}]})
    strict.admit("GET", "/rest/agile/1.0/board/9/sprint", {}, None)
    strict.learn("POST", f"{API}/search/jql", {}, {"jql": jql}, 400, {"issues": [{"id": "10099"}]})
    with pytest.raises(Forbidden):
        strict.admit("GET", f"{API}/issue/10099", {}, None)


# ---------------------------------------------------------------- files
@pytest.mark.parametrize("path, files", [
    (f"{API}/issue/99/attachments", [("a.txt", b"x")]),  # not an issue of this run
    (f"{API}/issue/OTHER-1/attachments", [("a.txt", b"x")]),
    (f"{API}/issue/10001/attachments/", [("a.txt", b"x")]),
    (f"{API}/issue/10001/comment", [("a.txt", b"x")]),
    (f"{API}/issue/10001/attachments", []),
    (f"{API}/issue/10001/attachments", [("a.txt", b"x" * (8 << 20) + b"x")]),
])
def test_files_go_to_issues_of_the_run_only(path, files):
    with pytest.raises(Forbidden):
        files_guard().check_upload(path, files)


def test_a_file_for_an_issue_of_the_run():
    files_guard().check_upload(f"{API}/issue/10001/attachments", [("a.txt", b"x"), ("b.txt", b"")])


def test_only_files_of_the_run_are_read():
    g = files_guard()
    for path in (f"{API}/attachment/content/7", f"{API}/attachment/7"):
        with pytest.raises(Forbidden):
            g.check("GET", path, {}, None)
        g.attachments.add("7")
        g.check("GET", path, {}, None)
        for method in ("DELETE", "PUT", "POST"):
            with pytest.raises(Forbidden):
                g.check(method, path, {}, None)
        g.attachments.clear()
    g.check("GET", f"{API}/attachment/meta", {}, None)


@pytest.mark.parametrize("path, params", [
    (f"{API}/attachment/content/7", {}), (f"{API}/attachment/content/7", {"redirect": "true"}),
    (f"{API}/attachment/content/7", {"redirect": "false", "x": "1"}), (f"{API}/attachment/content/8", {"redirect": "false"}),
    (f"{API}/attachment/8", {}), (f"{API}/attachment/7", {"redirect": "false"}), (f"{API}/attachment/thumbnail/7", {}),
])
def test_the_proxy_downloads_only_files_of_the_run_and_without_a_redirect(path, params):
    g = files_guard()
    g.strict = True
    g.attachments.add("7")
    with pytest.raises(Forbidden):
        g.admit("GET", path, params, None)


def test_what_the_proxy_may_ask_of_files():
    g = files_guard()
    g.strict = True
    g.attachments.add("7")
    g.admit("GET", f"{API}/attachment/content/7", {"redirect": "false"}, None)
    g.admit("GET", f"{API}/attachment/7", {}, None)
    g.admit("GET", f"{API}/attachment/meta", {}, None)
    for method, path in (("DELETE", f"{API}/attachment/7"), ("POST", f"{API}/issue/10001/attachments")):
        with pytest.raises(Forbidden):  # an upload is no JSON request: check_upload decides on it
            g.admit(method, path, {}, {} if method == "POST" else None)


def test_which_files_an_answer_makes_the_runs_own():
    g = files_guard()
    g.strict = True
    g.listed |= {"10002"}
    g.learn("POST", f"{API}/issue/10001/attachments", {}, None, 200, [{"id": "1"}, {"id": "2"}])
    g.learn("POST", f"{API}/issue/10001/attachments", {}, None, 413, [{"id": "3"}])
    g.learn("POST", f"{API}/issue/bulkfetch", {}, {}, 200, {"issues": [
        {"id": "10001", "fields": {"attachment": [{"id": "4"}]}},
        {"id": "10002", "fields": {"attachment": [{"id": "5"}]}}]})  # listed, not of the run
    g.learn("POST", f"{API}/search/jql", {}, {"jql": "x"}, 200, {"issues": [
        {"id": "10002", "fields": {"attachment": [{"id": "6"}]}}]})
    assert g.attachments == {"1", "2", "4"}


def files_guard() -> Guard:
    g = Guard("DUCKT", "run-1")
    g.issues |= {"10001", "DUCKT-1"}
    return g
