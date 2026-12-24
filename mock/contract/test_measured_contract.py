"""J-3, J-6, J-20, J-22, J-38, J-43, J-45 .. J-50: what was measured for the slices 1 to 4, on a few issues of their own."""

from __future__ import annotations

from datetime import datetime

import pytest

from jira_site import API, LABEL, STABLE, settle


def doc(text: str) -> dict:
    return {"type": "doc", "version": 1, "content": [{"type": "paragraph", "content": [{"type": "text", "text": text}]}]}


@pytest.fixture(scope="module")
def few(writable):
    """Six issues made one after another. The paging test deletes the second and takes the first out of the filter.
    They are deleted at the end: other tests count the issues of the run."""
    made = [writable.create(f"measured {n}", labels=("paged",))["id"] for n in range(6)]
    yield made
    for issue in made:  # a proxy refuses to delete what is gone already
        assert writable.delete(issue) in (204, 404) or writable.get(f"{API}/issue/{issue}").status_code == 404
    stable(writable, lambda: not set(made) & set(writable.ids(f'labels = "{writable.run_label}"')))


def stable(site, condition) -> None:
    settle(condition, 0.2 if site.is_mock else STABLE)


def move(site, issue: str, category: str) -> None:
    url = f"{API}/issue/{issue}/transitions"
    wanted = next(t["id"] for t in site.get(url).json()["transitions"] if t["to"]["statusCategory"]["key"] == category)
    assert site.post(url, {"transition": {"id": wanted}}).status_code == 204


@pytest.mark.assumption("J-45")
def test_every_answer_of_a_login_names_the_user(site, run):
    """An empty search too; a wrong token and no login never."""
    me = site.get(f"{API}/myself").json()["accountId"]
    asks = [("POST", f"{API}/search/jql", {"jql": site.guard.scope(f'{run} AND labels = "nothing-here"')}),
            ("POST", f"{API}/search/jql", {"jql": site.guard.scope(run), "fields": ["summary"]}),
            ("GET", f"{API}/field", None)]
    for method, path, body in asks:
        assert site.request(method, path, body=body).headers.get("X-AACCOUNTID") == me
        wrong = site.http.request(method, path, json=body, auth=("nobody@example.com", "wrong-token"))
        assert wrong.status_code == 200 and "X-AACCOUNTID" not in wrong.headers
        assert wrong.headers["X-Seraph-LoginReason"] == "AUTHENTICATED_FAILED"


@pytest.mark.assumption("J-20")
def test_a_page_token_continues_behind_the_last_issue(site, run, few):
    """The last issue of a page is deleted and another one leaves the filter: nothing is skipped or comes twice."""
    where = f'{run} AND labels = "paged"'
    orders = ("created ASC, key ASC", "key ASC")
    stable(site, lambda: site.ids(f"{where} ORDER BY key ASC") == few)
    first = {o: site.page(f"{where} ORDER BY {o}", maxResults=2).json() for o in orders}
    site.edit(few[0], labels=[LABEL, site.run_label])
    assert site.delete(few[1]) == 204
    stable(site, lambda: site.ids(f"{where} ORDER BY key ASC") == few[2:])
    for order, page in first.items():
        assert [i["id"] for i in page["issues"]] == few[:2]
        rest, token = [], page["nextPageToken"]
        while token:
            page = site.page(f"{where} ORDER BY {order}", maxResults=2, nextPageToken=token).json()
            rest += [i["id"] for i in page["issues"]]
            token = page.get("nextPageToken")
        assert rest == few[2:], order


@pytest.mark.assumption("J-3")
def test_a_token_goes_on_with_other_fields_and_page_size(site, run, few):
    jql = f"{run} ORDER BY key ASC"
    stable(site, lambda: set(few[2:]) <= set(site.ids(run)))
    every = site.ids(jql)
    token = site.page(jql, maxResults=2, fields=["summary"]).json()["nextPageToken"]
    assert [i["id"] for i in site.page(jql, maxResults=5000, fields=["id"], nextPageToken=token).json()["issues"]] == every[2:]
    token = site.page(jql, maxResults=2).json()["nextPageToken"]
    rest = site.page(jql, maxResults=100, fields=["summary"], nextPageToken=token).json()["issues"]
    assert [i["id"] for i in rest] == every[2:102] and all(i["fields"]["summary"] for i in rest)


@pytest.mark.assumption("J-38")
@pytest.mark.assumption("J-50")
def test_status_category_by_id_and_an_empty_resolution(site, run, few):
    todo, progress, done = few[2], few[3], few[4]
    mine = f"{run} AND id IN ({todo}, {progress}, {done})"

    def finds(condition):
        return set(site.ids(f"{mine} AND {condition}"))
    move(site, progress, "indeterminate")
    move(site, done, "done")
    stable(site, lambda: finds("resolution IS NOT EMPTY") == {done} and finds("statusCategory = 4") == {progress})
    expected = {"statusCategory = 2": {todo}, "statusCategory = 3": {done}, "statusCategory = 4": {progress},
                "statusCategory = 1": set(), "statusCategory IN (1, 2, 4)": {todo, progress}, "statusCategory != 3": {todo, progress},
                "statusCategory = indeterminate": {progress}, "statusCategory IN (99, 3)": {done},
                "resolution IS EMPTY": {todo, progress}}
    for condition, ids in expected.items():
        assert finds(condition) == ids, condition
    move(site, done, "new")
    stable(site, lambda: finds("resolution IS EMPTY") == {todo, progress, done})
    assert site.get(f"{API}/issue/{done}", fields="resolution").json()["fields"]["resolution"] is None


@pytest.mark.assumption("J-6")
def test_what_jql_parse_does_not_complain_about(site, few):
    """An account nobody has, and an unknown issue next to a known one in a list."""
    nobody, gone = '"712020:00000000-0000-0000-0000-000000000000"', f"{site.project}-999999"
    known = site.get(f"{API}/issue/{few[2]}", fields="summary").json()["key"]
    queries = [f"assignee = {nobody}", f"reporter IN ({nobody}, currentUser())", f"parent IN ({gone}, {known})",
               f"id IN (999999999, {few[2]})", f"parent = {gone}", 'status IN ("No such status", "To Do")']
    parsed = site.post(f"{API}/jql/parse", {"queries": queries}, validation="strict").json()["queries"]
    assert [len(p.get("errors", [])) for p in parsed] == [0, 0, 0, 0, 1, 1]


@pytest.mark.assumption("J-43")
def test_comments_and_worklogs_inside_an_issue(site, few):
    """bulkfetch brings the newest 20 comments and the oldest 20 worklogs; one issue by itself brings up to 100 comments,
    and names as maxResults how many it brought."""
    issue = few[2]
    url = f"{API}/issue/{issue}"
    comments, worklogs = [], []
    for n in range(21):
        r = site.post(f"{url}/comment", {"body": doc(f"comment {n}")})
        w = site.post(f"{url}/worklog", {"timeSpentSeconds": 60}, notifyUsers="false")
        assert (r.status_code, w.status_code) == (201, 201)
        comments.append(r.json()["id"])
        worklogs.append(w.json()["id"])
    fields = site.post(f"{API}/issue/bulkfetch", {"issueIdsOrKeys": [issue], "fields": ["comment", "worklog"]}
                       ).json()["issues"][0]["fields"]
    c, w = fields["comment"], fields["worklog"]
    assert (c["startAt"], c["maxResults"], c["total"], [x["id"] for x in c["comments"]]) == (1, 20, 21, comments[1:])
    assert (w["startAt"], w["maxResults"], w["total"], [x["id"] for x in w["worklogs"]]) == (0, 20, 21, worklogs[:20])
    alone = site.get(url, fields="comment").json()["fields"]["comment"]
    assert (alone["startAt"], alone["maxResults"], [x["id"] for x in alone["comments"]]) == (0, 21, comments)
    for what, size, ids in (("comment", 100, comments), ("worklog", 5000, worklogs)):
        page = site.get(f"{url}/{what}").json()
        assert (page["startAt"], page["maxResults"], [x["id"] for x in page[what + "s"]]) == (0, size, ids)


@pytest.mark.assumption("J-47")
def test_what_moves_updated(site, few):
    issue = few[3]
    url = f"{API}/issue/{issue}"

    def moves(change) -> bool:
        before = site.get(url, fields="updated").json()["fields"]["updated"]
        settle(lambda: True, 0.01)
        assert change().status_code in (201, 204)
        return site.get(url, fields="updated").json()["fields"]["updated"] != before

    def edit():
        return site.request("PUT", url, {"notifyUsers": "false"}, {"fields": {"duedate": "2027-01-05"}})
    assert moves(edit)
    assert not moves(edit)  # the same value again
    assert moves(lambda: site.post(f"{url}/comment", {"body": doc("moves")}))
    assert moves(lambda: site.post(f"{url}/worklog", {"timeSpentSeconds": 60}, notifyUsers="false"))


@pytest.mark.assumption("J-47")
def test_an_issue_is_never_older_than_its_newest_comment(site, few):
    """A filter on `created` of comments asks for issues that were updated then or later."""
    url = f"{API}/issue/{few[4]}"
    early = {}
    for what, body, params in (("comment", {"body": doc("time")}, {}), ("worklog", {"timeSpentSeconds": 60}, {"notifyUsers": "false"})):
        early[what] = []
        for _ in range(8):
            made = datetime.fromisoformat(site.post(f"{url}/{what}", body, **params).json()["created"])
            issue = datetime.fromisoformat(site.get(url, fields="updated").json()["fields"]["updated"])
            early[what].append(round((made - issue).total_seconds() * 1000))
    print("the comment is younger than its issue by ms:", early)
    assert max(early["comment"] + early["worklog"]) <= 0, early


@pytest.mark.assumption("J-48")
def test_return_issue_answers_with_the_edited_fields(site, few):
    url = f"{API}/issue/{few[3]}"
    fields = {"summary": " padded ", "duedate": "2027-02-01"}
    r = site.request("PUT", url, {"notifyUsers": "false", "returnIssue": "true"}, {"fields": fields})
    assert r.status_code == 200 and r.json()["id"] == few[3] and r.json()["fields"] == fields
    assert site.get(url, fields="summary,duedate").json()["fields"] == fields


@pytest.mark.assumption("J-49")
def test_a_marker_in_the_properties(site, run, writable):
    marker = {"marker": "m-1"}
    update = writable.fields("marked") | {"properties": [{"key": "duckdb-jira", "value": marker}]}
    r = site.post(f"{API}/issue", update)
    assert r.status_code == 201
    new = writable.own(r.json())
    want = {"duckdb-jira": marker}
    fetched = site.post(f"{API}/issue/bulkfetch", {"issueIdsOrKeys": [new["id"]], "fields": ["summary"],
                                                   "properties": ["duckdb-jira"]}).json()["issues"]
    assert fetched[0]["properties"] == want
    stable(site, lambda: new["id"] in site.ids(run))
    found = site.page(f"{run} AND id = {new['id']}", fields=["summary"], properties=["duckdb-jira"]).json()["issues"]
    assert found[0]["properties"] == want
    url = f"{API}/issue/{new['id']}"
    for what, body, params in (("comment", {"body": doc("marked")}, {}), ("worklog", {"timeSpentSeconds": 60}, {"notifyUsers": "false"})):
        sent = body | {"properties": [{"key": "duckdb-jira", "value": marker}]}
        assert site.post(f"{url}/{what}", sent, **params).status_code == 201
        (plain,) = site.get(f"{url}/{what}").json()[what + "s"]
        (expanded,) = site.get(f"{url}/{what}", expand="properties").json()[what + "s"]
        assert "properties" not in plain and expanded["properties"] == [{"key": "duckdb-jira", "value": marker}]
    assert writable.delete(new["id"]) == 204


@pytest.mark.assumption("J-22")
def test_pages_of_the_bulk_changelog_count_changes(site, few):
    """maxResults counts changes, not issues: an issue can be split; pages go by issue id, the changes newest first."""
    first, second = few[4], few[5]
    for issue, count in ((second, 2), (first, 3)):
        for n in range(count):
            site.edit(issue, summary=f"changed {n}")
    body = {"issueIdsOrKeys": [second, first], "fieldIds": ["summary"], "maxResults": 2}
    pages, token = [], None
    while True:
        r = site.post(f"{API}/changelog/bulkfetch", body | ({"nextPageToken": token} if token else {})).json()
        # the issues of one page come in no fixed order
        pages.append(sorted(((log["issueId"], [h["created"] for h in log["changeHistories"]]) for log in r["issueChangeLogs"]),
                            key=lambda log: int(log[0])))
        token = r.get("nextPageToken")
        if not token:
            break
    assert [[(i, len(times)) for i, times in page] for page in pages] == [[(first, 2)], [(first, 1), (second, 1)], [(second, 1)]]
    times = [t for page in pages for i, ts in page if i == first for t in ts]
    assert times == sorted(times, reverse=True)


@pytest.mark.assumption("J-62")
@pytest.mark.parametrize("meanwhile", ["another change", "deleted"])
def test_a_page_token_of_the_changelog_goes_on_behind_the_last_change(site, writable, meanwhile):
    """It is no position: neither a new change nor an issue that is gone moves the changes of the pages to come."""
    first, second = (writable.own(site.post(f"{API}/issue", writable.fields("paged")).json())["id"] for _ in range(2))
    for issue in (first, second):
        for n in range(4):
            site.edit(issue, summary=f"changed {n}")
    body = {"issueIdsOrKeys": [first, second], "fieldIds": ["summary"]}

    def ids(answer: dict) -> list[tuple[str, str]]:
        return [(log["issueId"], h["id"]) for log in answer["issueChangeLogs"] for h in log["changeHistories"]]

    every = ids(site.post(f"{API}/changelog/bulkfetch", body).json())
    page = site.post(f"{API}/changelog/bulkfetch", body | {"maxResults": 3}).json()
    got = ids(page)
    assert (len(every), {i for i, _ in got}) == (8, {first})
    if meanwhile == "deleted":
        assert writable.delete(first) == 204
        every = [c for c in every if c[0] == second]
        got = []
    else:
        site.edit(first, summary="changed once more")
    while token := page.get("nextPageToken"):
        page = site.post(f"{API}/changelog/bulkfetch", body | {"maxResults": 3, "nextPageToken": token}).json()
        got += ids(page)
    left = [second] if meanwhile == "deleted" else [first, second]  # other tests count the issues of the run
    assert [writable.delete(issue) for issue in left] == [204] * len(left)
    assert sorted(got) == sorted(every)


@pytest.mark.assumption("J-54")
def test_an_issue_without_any_of_the_fields_has_no_object_for_them(site, run, few):
    """It is not broken: its row has NULL. An empty value of a field that the issue does have comes as null."""
    def brought(*fields: str) -> list:
        r = site.post(f"{API}/issue/bulkfetch", {"issueIdsOrKeys": [few[-1]], "fields": list(fields)})
        found = site.page(f"id = {few[-1]}", fields=list(fields))
        assert (r.status_code, found.status_code) == (200, 200)
        return [i.get("fields", "none") for i in r.json()["issues"] + found.json()["issues"]]

    stable(site, lambda: brought("resolution") == [{"resolution": None}] * 2)
    assert brought("customfield_99999999") == ["none"] * 2
    assert brought("customfield_99999999", "resolution") == [{"resolution": None}] * 2


@pytest.mark.assumption("J-64")
def test_the_statuses_of_the_project_are_in_the_list_of_statuses(site):
    """Also those of a team-managed project: its own name it, the shared ones that it uses name no project."""
    if site.is_mock:  # its seed has no team-managed project: a status of its own makes it one
        sent = {"add_status": "Waiting for the customer", "project": site.project}
        assert site.http.post("/__mock/change", json=sent).status_code == 200
    project = site.get(f"{API}/project/{site.project}").json()
    listed = {s["id"]: s for s in site.get(f"{API}/status").json()}
    own = {s["id"] for t in site.get(f"{API}/project/{site.project}/statuses").json() for s in t["statuses"]}
    assert own and own <= set(listed)
    scopes = {listed[i].get("scope", {}).get("project", {}).get("id") for i in own}
    if project["style"] == "next-gen":  # team-managed: never another project's id
        assert scopes <= {None, project["id"]}
    else:
        assert scopes == {None}


@pytest.mark.assumption("J-68")  # a deleted status is not tried
def test_every_status_of_an_issue_and_of_its_history_is_in_the_list_of_statuses(site, few):
    issue = few[5]
    move(site, issue, "indeterminate")
    move(site, issue, "done")
    listed = {s["id"] for s in site.get(f"{API}/status").json()}
    shown = {site.get(f"{API}/issue/{i}", fields="status").json()["fields"]["status"]["id"] for i in few[2:]}
    r = site.post(f"{API}/changelog/bulkfetch", {"issueIdsOrKeys": [issue], "fieldIds": ["status"]}).json()
    entered = {item["to"] for log in r["issueChangeLogs"] for h in log["changeHistories"] for item in h["items"]
               if item.get("fieldId") == "status"}
    assert len(entered) >= 2 and shown | entered <= listed
