"""POST and GET /search/jql: pages, fields, rights, and how a site treats JQL that it cannot resolve."""

import httpx
import pytest

from conftest import ADMIN, API

LOOSE = {"X-Mock-Strict": "false"}


def post(client, jql, **more):
    headers = more.pop("headers", None)
    return client.post(f"{API}/search/jql", json={"jql": jql, **more}, headers=headers)


@pytest.mark.assumption("J-13")
def test_a_wrong_token_finds_nothing_and_says_so_only_in_a_header(base_url):
    body = {"json": {"jql": "project = SUP"}}
    r = httpx.post(f"{base_url}{API}/search/jql", auth=(ADMIN[0], "wrong"), **body)
    assert (r.status_code, r.json()) == (200, {"issues": [], "isLast": True})
    assert r.headers["X-Seraph-LoginReason"] == "AUTHENTICATED_FAILED"
    r = httpx.post(f"{base_url}{API}/search/jql", **body)
    assert r.json()["issues"] == [] and "X-Seraph-LoginReason" not in r.headers


@pytest.mark.assumption("J-1")
def test_the_default_field_is_id_and_there_is_no_total(client):
    r = post(client, "project = SUP", maxResults=2).json()
    assert [set(i) for i in r["issues"]] == [{"id"}, {"id"}]
    assert set(r) == {"issues", "nextPageToken", "isLast"} and r["isLast"] is False
    assert set(post(client, "key = SUP-1").json()) == {"issues", "isLast"}
    assert len(post(client, "project IS NOT EMPTY").json()["issues"]) == 50


@pytest.mark.assumption("J-3")
def test_a_token_can_be_repeated_but_belongs_to_its_query(client):
    first = post(client, "project = SUP ORDER BY id", maxResults=30).json()
    token = first["nextPageToken"]
    second = post(client, "project = SUP ORDER BY id", maxResults=30, nextPageToken=token).json()
    assert second == post(client, "project = SUP ORDER BY id", maxResults=30, nextPageToken=token).json()
    assert not {i["id"] for i in first["issues"]} & {i["id"] for i in second["issues"]}
    for jql, bad in (("project = DEV", token), ("project = SUP ORDER BY id", "made-up")):
        r = post(client, jql, nextPageToken=bad)
        assert (r.status_code, r.json()["errorMessages"]) == (400, ["The provided next page token is invalid or expired."])


@pytest.mark.assumption("J-2")
def test_page_sizes(client, mock):
    mock.post("/config", json={"max_page": 10})
    assert len(post(client, "project = SUP", maxResults=5000, fields=["id"]).json()["issues"]) == 40
    assert len(post(client, "project = SUP", maxResults=5000, fields=["summary"]).json()["issues"]) == 10
    for size in (0, 5001):
        r = post(client, "project = SUP", maxResults=size)
        assert (r.status_code, r.json()["errorMessages"]) == (400, ["The max results parameter has to be between 1 and 5,000."])


def test_pages_of_ids_can_be_short(client, mock):
    """So that a scan of the 81 issues of the seed has a first, a middle and a last page."""
    mock.post("/config", json={"max_id_page": 30})
    ids, token, sizes = [], None, []
    while True:
        sent = {"jql": "project IS NOT EMPTY", "fields": ["id"], "maxResults": 5000}
        page = client.post(f"{API}/search/jql", json=sent | ({"nextPageToken": token} if token else {})).json()
        ids += [i["id"] for i in page["issues"]]
        sizes.append(len(page["issues"]))
        token = page.get("nextPageToken")
        if page["isLast"]:
            break
    assert sizes == [30, 30, 21]
    assert len(set(ids)) == 81


def test_fields_of_an_issue(client):
    issue = post(client, "key = DEV-4", fields=["*all"]).json()["issues"][0]
    f = issue["fields"]
    assert (issue["key"], f["summary"], f["status"]["name"], f["issuetype"]["name"]) == (
        "DEV-4", "Fernwartung per VPN (1)", "Done", "Story")
    assert f["created"] == "2026-01-05T13:50:21.345+0100"
    assert f["parent"]["key"].startswith("DEV-") and f["customfield_10020"][0]["name"] == "DEV Sprint 1"
    assert f["project"]["key"] == "DEV" and f["resolution"]["name"] == "Done"
    assert f["comment"]["total"] == 0 and f["customfield_10035"] is None
    assert "parent" not in post(client, "key = DEV-1", fields=["parent"]).json()["issues"][0]["fields"]
    assert set(post(client, "key = DEV-4", fields=["*all", "-comment", "summary"]).json()["issues"][0]["fields"]) == set(f) - {"comment"}


def test_strict_mode_names_an_unknown_field(client):
    r = post(client, "key = DEV-4", fields=["summary", "nonsense"])
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["mock strict mode: unknown field 'nonsense'"])
    r = post(client, "key = DEV-4", fields=["summary", "nonsense"], headers=LOOSE)
    assert set(r.json()["issues"][0]["fields"]) == {"summary"}


@pytest.mark.assumption("J-1")
def test_an_unknown_body_member_is_refused(client):
    r = post(client, "key = DEV-4", bogus=1, headers=LOOSE)
    assert (r.status_code, r.json()["errorMessages"]) == (
        400, ["Invalid request payload. Refer to the REST API documentation and try again."])


def test_get_answers_like_post(client):
    query = {"jql": "project = DEV ORDER BY id", "maxResults": 3, "fields": "summary,status"}
    assert client.get(f"{API}/search/jql", params=query).json()["issues"] == post(
        client, query["jql"], maxResults=3, fields=["summary", "status"]).json()["issues"]


@pytest.mark.assumption("J-11")
def test_the_old_search_is_gone(client):
    for r in (client.get(f"{API}/search", params={"jql": "project = SUP"}), client.post(f"{API}/search", json={})):
        assert r.status_code == 410
        assert "Please migrate to the /rest/api/3/search/jql API" in r.json()["errorMessages"][0]


def test_approximate_count(client):
    assert client.post(f"{API}/search/approximate-count", json={"jql": "project = SUP"}).json() == {"count": 40}


@pytest.mark.assumption("J-28")
@pytest.mark.parametrize("jql", ["", "ORDER BY key", "  order by created desc"])
def test_an_unbounded_query_is_refused(client, jql):
    for headers in ({}, LOOSE):
        r = post(client, jql, headers=headers)
        assert (r.status_code, r.json()["errorMessages"]) == (
            400, ["Unbounded JQL queries are not allowed here. Please add a search restriction to your query."])


@pytest.mark.assumption("J-27")
def test_rights_hide_a_project_and_an_issue(client, agent, search):
    assert len(search("project IS NOT EMPTY")) == 81
    seen = search("project IS NOT EMPTY", by=agent)
    assert len(seen) == 78 and not [k for k in seen if k.startswith("HR")]
    hidden = (set(search("project = SUP")) - set(seen)).pop()
    assert post(agent, f'key = "{hidden}"', headers=LOOSE).json()["issues"] == []
    assert post(agent, "project = HR").json()["issues"] == []


SILENT = [  # observed: 200 and no issue, although the query says something that Jira knows to be wrong
    ("nonsense = 1", "Field 'nonsense' does not exist or you do not have permission to view it."),
    ('summary = "x"', "The operator '=' is not supported by the 'summary' field."),
    ('created >= "2026-13-01"', "Date value '2026-13-01' for field 'created' is invalid. Valid formats include: "
                                "'yyyy/MM/dd HH:mm', 'yyyy-MM-dd HH:mm', 'yyyy/MM/dd', 'yyyy-MM-dd', or a period format e.g. '-5d', '4w 2d'."),
    ('created >= "2026-11-53"', None),
    ('created >= "2026-01-05T10:30"', None),
    ("id >= 1", "Issue does not exist or you do not have permission to see it."),
    ('cf[10016] = "x"', "Value 'x' for the 'cf[10016]' field is not a valid number."),
]


@pytest.mark.assumption("J-6")
@pytest.mark.parametrize("jql,message", SILENT)
def test_a_wrong_condition_is_silently_empty_on_a_site_and_a_400_in_strict_mode(client, jql, message):
    assert post(client, f"project = SUP AND {jql}", headers=LOOSE).json() == {"issues": [], "isLast": True}
    r = post(client, f"project = SUP AND {jql}")
    assert r.status_code == 400 and r.json()["errorMessages"][0].startswith("mock strict mode: ")
    assert message is None or r.json()["errorMessages"] == ["mock strict mode: " + message]


@pytest.mark.assumption("J-6")
def test_jql_parse_reports_what_the_search_hides(client):
    queries = [q for q, _ in SILENT] + ['status = "Nope"', 'key = "SUP-99999"', "project = SUP", "("]
    r = client.post(f"{API}/jql/parse", json={"queries": queries}, params={"validation": "strict"})
    assert r.status_code == 200
    results = r.json()["queries"]
    assert [q["query"] for q in results] == queries
    for (_, message), q in zip(SILENT, results):
        assert len(q["errors"]) == 1 and (message is None or q["errors"] == [message])
    assert results[7]["errors"] == ["The value 'Nope' does not exist for the field 'status'."]
    assert results[8]["errors"] == ["Issue does not exist or you do not have permission to see it."]
    assert "errors" not in results[9] and "structure" in results[9]
    assert "structure" not in results[10]


@pytest.mark.assumption("J-33")
def test_some_wrong_times_are_read_leniently(client):
    """The search ignores seconds and lets day 29 to 31 run into the next month; the parser and strict mode refuse both."""
    def ids(condition):
        return post(client, f"project = SUP AND created {condition}", headers=LOOSE).json()["issues"]
    for wrong, right in (("2026-01-05 13:50:59", "2026-01-05 13:50"), ("2026-02-30", "2026-03-02")):
        for operator in (">=", "<"):
            assert ids(f'{operator} "{wrong}"') == ids(f'{operator} "{right}"')
        assert ids(f'>= "{wrong}"') or ids(f'< "{wrong}"')
        assert post(client, f'project = SUP AND created >= "{wrong}"').status_code == 400
        (parsed,) = client.post(f"{API}/jql/parse", json={"queries": [f'created >= "{wrong}"']}).json()["queries"]
        assert len(parsed["errors"]) == 1


@pytest.mark.assumption("J-7")
def test_a_wrong_part_of_an_or(client):
    def count(jql):
        return len(post(client, f"project = SUP AND ({jql} OR issuetype IS NOT EMPTY)", headers=LOOSE).json()["issues"])
    assert count('status = "Nope"') == count("nonsense = 1") == count("id >= 1") == count('created >= "2026-13-01"') == 40
    assert count('cf[10016] = "x"') == 0  # observed: a malformed number empties the whole result


SYNTAX = [
    ("project = SUP AND order = 1", "Expecting a field name but got 'order'. You must surround 'order' in quotation marks to use it as a field name. (line 1, character 19)"),
    ("(project = SUP", "Expecting either 'OR' or 'AND' but got the end of the query."),
    ('summary ~ "a', "The quoted string 'a' has not been completed. (line 1, character 11)"),
    ('summary ~ "a\\q"', "'\\q' is an illegal JQL escape sequence. The valid escape sequences are \\', \\\", \\t, \\n, \\r, \\\\, '\\ ' and \\uXXXX. (line 1, character 13)"),
    ('summary ~ "a\tb"', "The character 'TAB' on line 1 at position 13 must be escaped. Use the escape '\\t' instead. (line 1, character 13)"),
    ('summary ~ "a\x07"', "The character 'U+0007' on line 1 at position 13 must be escaped. Use the escape '\\u0007' instead. (line 1, character 13)"),
    ("status = Done Done", "Expecting either 'OR' or 'AND' but got 'Done'. (line 1, character 15)"),
]


@pytest.mark.assumption("J-12")
@pytest.mark.parametrize("jql,message", SYNTAX)
def test_syntax_errors_are_a_400(client, jql, message):
    r = post(client, jql, headers=LOOSE)
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["Error in the JQL Query: " + message])


@pytest.mark.assumption("J-34")  # seen once on a real site, with three issues deleted minutes before
def test_a_deleted_issue_that_is_still_listed_comes_without_fields_not_at_all(client, mock):
    def keys(fields):
        body = {"jql": "project = DEV", "fields": fields, "maxResults": 100}
        return [i["id"] for i in client.post(f"{API}/search/jql", json=body).json()["issues"]]
    issue = client.get(f"{API}/issue/DEV-1").json()["id"]
    mock.post("/config", json={"index_lag": 30}).raise_for_status()
    mock.post("/change", json={"delete": "DEV-1"}).raise_for_status()
    assert (issue in keys(["id"]), issue in keys(["summary"])) == (True, False)


def fetched(client, key, **more):
    return client.post(f"{API}/issue/bulkfetch", json={"issueIdsOrKeys": [key], **more})


def links(client, key):
    f = fetched(client, key, fields=["issuelinks"]).json()["issues"][0]["fields"]
    return [(k, v["key"]) for link in f["issuelinks"] for k, v in link.items() if k.endswith("Issue")]


@pytest.mark.assumption("J-53")  # the OpenAPI document (IssueLink, LinkedIssue); not checked on a site
def test_subtasks_and_links_of_an_issue(client, mock):
    listed = {f["id"]: f["schema"] for f in client.get(f"{API}/field").json() if f["id"] in ("subtasks", "issuelinks")}
    assert listed == {n: {"type": "array", "items": "issuelinks", "system": n} for n in ("subtasks", "issuelinks")}
    parent = fetched(client, "DEV-4", fields=["subtasks"]).json()["issues"][0]
    (sub,) = parent["fields"]["subtasks"]
    assert set(sub) == {"id", "key", "self", "fields"} and sub["fields"]["issuetype"]["subtask"]
    assert set(sub["fields"]) == {"summary", "status", "priority", "issuetype"}
    assert fetched(client, sub["key"], fields=["parent"]).json()["issues"][0]["fields"]["parent"]["id"] == parent["id"]
    assert links(client, "DEV-4") == [("outwardIssue", "DEV-6")]
    assert links(client, "DEV-6") == [("inwardIssue", "DEV-4")]
    assert links(client, "DEV-7") == [("outwardIssue", "SUP-2")]
    assert links(client, "DEV-1") == []
    mock.post("/change", json={"delete": "SUP-2"}).raise_for_status()
    assert links(client, "DEV-7") == []
    r = client.put(f"{API}/issue/DEV-4", json={"fields": {"issuelinks": []}})
    assert r.status_code == 400 and "issuelinks" in r.json()["errors"]


def test_strict_mode_refuses_what_a_bulk_request_does_not_know(client):
    for sent, message in ((dict(fields=["worklogs"]), "unknown field 'worklogs'"),
                          (dict(field=["worklog"]), "unknown member 'field'")):
        r = fetched(client, "DEV-4", **sent)
        assert (r.status_code, r.json()["errorMessages"]) == (400, ["mock strict mode: " + message])
        loose = client.post(f"{API}/issue/bulkfetch", json={"issueIdsOrKeys": ["DEV-4"], **sent}, headers=LOOSE)
        assert loose.status_code == 200
    for sent, message in ((dict(fieldId=["status"]), "unknown member 'fieldId'"), (dict(fieldIds=["Status"]), "unknown field 'Status'")):
        r = client.post(f"{API}/changelog/bulkfetch", json={"issueIdsOrKeys": ["DEV-4"], **sent})
        assert (r.status_code, r.json()["errorMessages"]) == (400, ["mock strict mode: " + message])
        assert client.post(f"{API}/changelog/bulkfetch", json={"issueIdsOrKeys": ["DEV-4"], **sent}, headers=LOOSE).status_code == 200
