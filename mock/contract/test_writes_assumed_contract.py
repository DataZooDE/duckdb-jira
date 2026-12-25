"""What the writes of the extension take for granted and no contract test has looked at yet (package 15 of design/writes.md).

The run prints nothing of the site: every assertion compares first and hands over a yes or no with a fixed text. What is
open is only recorded (`observe`): the mock has to agree with it after the next run against a real site.

Nobody is assigned to the issues that are made here. Only an edit and a worklog can be asked to mail nobody; create,
transition, comment, link and delete have no such parameter.

Run it last and by itself on a real site: it needs no other module, and the whole suite makes far more issues.
"""

from __future__ import annotations

from typing import Any

import pytest

from jira_site import API, LABEL, STABLE, refusal, settle

GONE = "Issue does not exist or you do not have permission to see it."
MARKER = "duckdb-jira"
NOBODY = ("nobody@example.com", "wrong-token")


def expect(ok: bool, what: str) -> None:
    assert ok, what


def answered(r, status: int, what: str) -> None:
    assert r.status_code == status, f"{what}: {refusal(r)}, not HTTP {status}"


def in_jiras_words(r) -> bool:
    """An error of Jira and not a page of something in between: only that makes a change `rejected` (IsRefusal)."""
    try:
        body = r.json()
        return bool(body.get("errorMessages") or body.get("errors"))
    except ValueError:
        return False


def doc(*texts: str) -> dict:
    return {"type": "doc", "version": 1,
            "content": [{"type": "paragraph", "content": [{"type": "text", "text": t}]} for t in texts]}


def make(s, what: str, issuetype: str = "Task", **fields: Any) -> dict[str, str]:
    """An issue of this run that is assigned to nobody, so that Jira has nobody to tell."""
    r = s.post(f"{API}/issue", s.fields(f"duckdb-jira contract: {what}", issuetype=issuetype, assignee=None, **fields))
    answered(r, 201, "create")
    return s.own(r.json())


def read(s, issue: str, *names: str) -> dict[str, Any]:
    r = s.get(f"{API}/issue/{issue}", fields=",".join(names))
    answered(r, 200, "read")
    return r.json().get("fields", {})


def updated(s, issue: str) -> str:
    return read(s, issue, "updated")["updated"]


def edit(s, issue: str, fields: dict[str, Any]):
    """As the flush sends an edit (`CloudWrites::Edit`)."""
    return s.request("PUT", f"{API}/issue/{issue}", {"notifyUsers": "false", "returnIssue": "true"}, {"fields": fields})


def fetch(s, ids: list[str], *names: str, **more: Any) -> dict[str, Any]:
    r = s.post(f"{API}/issue/bulkfetch", {"issueIdsOrKeys": ids, "fields": list(names), **more})
    answered(r, 200, "bulkfetch")
    return r.json()


def ways(s, issue: str) -> list[dict[str, Any]]:
    r = s.get(f"{API}/issue/{issue}/transitions", expand="transitions.fields")
    answered(r, 200, "transitions")
    return r.json()["transitions"]


def go(s, issue: str, way: dict[str, Any], **more: Any):
    return s.post(f"{API}/issue/{issue}/transitions", {"transition": {"id": way["id"]}, **more})


def status_of(s, issue: str) -> str:
    return read(s, issue, "status")["status"]["id"]


def way_to(found: list[dict[str, Any]], category: str) -> dict[str, Any]:
    way = next((w for w in found if w["to"]["statusCategory"]["key"] == category), None)
    expect(way is not None, f"no transition leads to a status of the category {category}")
    return way


def project(s) -> dict[str, Any]:
    r = s.get(f"{API}/project/{s.project}")
    answered(r, 200, "project")
    return r.json()


def standard_types(s) -> list[str]:
    """Task, Bug and Story, as far as the project has them."""
    names = {t["name"] for t in project(s)["issueTypes"] if not t["subtask"]}
    return [t for t in ("Task", "Bug", "Story") if t in names]


# ---------------------------------------------------------------- links

def link(s, source: str, target: str):
    """The body of `BodyOfLink`: inwardIssue is the source, the one that "blocks"."""
    return s.post(f"{API}/issueLink", {"type": {"name": "Blocks"}, "inwardIssue": {"id": source},
                                       "outwardIssue": {"id": target}})


def links_of(s, ids: list[str]) -> list[list[dict[str, Any]]]:
    """As the flush reads them back: issuelinks in a bulkfetch, in the order of the ids."""
    found = {i["id"]: i["fields"]["issuelinks"] for i in fetch(s, ids, "issuelinks")["issues"]}
    return [found[i] for i in ids]


@pytest.mark.assumption("J-160")
@pytest.mark.assumption("J-161")
@pytest.mark.assumption("J-53")
@pytest.mark.assumption("J-63")
def test_the_answer_to_a_new_link_and_the_same_link_again(writable, observe):
    s = writable
    source, target = make(s, "source of a link")["id"], make(s, "target of a link")["id"]
    both = [source, target]
    before = [updated(s, i) for i in both]

    r = link(s, source, target)
    answered(r, 201, "new link")
    kind = r.headers.get("content-type", "")
    expect(r.content == b"" or "json" in kind, "a 201 with a body that is no JSON is an unknown outcome for the flush")
    observe("link.answer_is_empty", r.content == b"")
    observe("link.answer_has_a_content_type", bool(kind))
    observe("link.answer_says_it_is_json", "json" in kind)

    (at_source,), (at_target,) = links_of(s, both)
    expect(at_source.get("outwardIssue", {}).get("id") == target and "inwardIssue" not in at_source,
           "the source does not show the target as outwardIssue")
    expect(at_target.get("inwardIssue", {}).get("id") == source and "outwardIssue" not in at_target,
           "the target does not show the source as inwardIssue")
    expect(at_source["id"] == at_target["id"], "the two ends name different links")
    for end in (at_source, at_target):
        expect(all(isinstance(end["type"].get(n), str) and end["type"][n] for n in ("id", "name", "inward", "outward")),
               "a link type lacks id, name, inward or outward")
    after = [updated(s, i) for i in both]
    expect([a != b for a, b in zip(after, before)] == [True, True], "a new link did not move `updated` of both ends")

    again = link(s, source, target)
    answered(again, 201, "the same link again")
    once_more = links_of(s, both)
    expect(len(once_more[0]) >= 1 and len(once_more[0]) == len(once_more[1]), "the two ends disagree about the links")
    observe("link.links_after_the_same_again", len(once_more[0]))
    observe("link.the_same_again_moves_updated", [updated(s, i) != a for i, a in zip(both, after)])


@pytest.mark.assumption("J-73")
@pytest.mark.parametrize("deleted", ["source", "target"])
def test_deleting_the_other_end_of_a_link_leaves_updated(writable, observe, deleted):
    """DELETE compares `updated` with what its statement read, so what moves it matters."""
    s = writable
    pair = {end: make(s, f"{end} of a link to a deleted issue")["id"] for end in ("source", "target")}
    answered(link(s, pair["source"], pair["target"]), 201, "new link")
    survivor = pair.pop("target" if deleted == "source" else "source")
    before = updated(s, survivor)
    expect(s.delete(pair[deleted]) == 204, "the linked issue could not be deleted")
    expect(links_of(s, [survivor]) == [[]], "the link is still there after its other end was deleted")
    observe(f"link.deleting_the_{deleted}_moves_updated_of_the_other", updated(s, survivor) != before)
    expect(updated(s, survivor) == before, "deleting the other end moved `updated`")


@pytest.mark.assumption("J-129")
def test_a_project_names_its_type(writable, observe):
    """INSERT INTO comments reads projectTypeKey, and refuses all but `software` and `business`."""
    found = project(writable)
    kind = found.get("projectTypeKey")
    expect(isinstance(kind, str) and bool(kind), "the project has no projectTypeKey")
    observe("env.project_takes_comments", kind in ("software", "business"))
    expect(found.get("style") in ("classic", "next-gen"), "the project has no style of the two known ones")


# ---------------------------------------------------------------- transitions

@pytest.mark.assumption("J-121")
def test_a_bulk_fetch_brings_the_transitions_of_each_issue(writable, observe):
    """`TransitionsOf`: without them for one issue, UPDATE of a status fails."""
    s = writable
    open_one, done = make(s, "transitions, open")["id"], make(s, "transitions, done")["id"]
    answered(go(s, done, way_to(ways(s, done), "done")), 204, "transition")
    ids = [open_one, done]
    answer = fetch(s, ids, "project", "summary", "issuetype", expand=["transitions"])
    expect(sorted(i["id"] for i in answer["issues"]) == sorted(ids) and not answer.get("issueErrors"),
           "not every issue came")
    listed = [i.get("transitions") for i in answer["issues"]]
    expect(all(isinstance(t, list) for t in listed), "an issue came without a list of transitions")
    every = [way for t in listed for way in t]
    expect(all(isinstance(w.get("id"), str) and w["id"] and w.get("to", {}).get("id") and w["to"].get("name") for w in every),
           "a transition lacks its id, or the id or name of its status")
    observe("transitions.bulk_has_hasScreen", bool(every) and all("hasScreen" in w for w in every))
    observe("transitions.bulk_has_isAvailable", bool(every) and all("isAvailable" in w for w in every))
    observe("transitions.bulk_has_fields", any("fields" in w for w in every))
    for issue in answer["issues"]:
        same = sorted(w["id"] for w in issue["transitions"]) == sorted(w["id"] for w in ways(s, issue["id"]))
        expect(same, "the bulk fetch offers other transitions than the issue by itself")
    observe("env.issues_without_any_transition", sum(not t for t in listed))

    hundred = s.post(f"{API}/issue/bulkfetch", {"issueIdsOrKeys": ids * 50, "fields": ["summary"], "expand": ["transitions"]})
    answered(hundred, 200, "bulkfetch of 100 with transitions")
    expect(all(isinstance(i.get("transitions"), list) for i in hundred.json()["issues"]), "transitions are missing")
    more = s.post(f"{API}/issue/bulkfetch", {"issueIdsOrKeys": (ids * 51)[:101], "fields": ["summary"],
                                              "expand": ["transitions"]})
    observe("transitions.bulk_of_101_status", more.status_code)


@pytest.mark.assumption("J-121")
def test_two_issues_of_one_type_and_status_have_the_same_screens(writable):
    """The flush asks for the fields of one issue per project, type and transition."""
    s = writable

    def screens(issue: str) -> list:
        return sorted((w["id"], w.get("hasScreen"), sorted((n, f.get("required")) for n, f in w.get("fields", {}).items()))
                      for w in ways(s, issue))
    expect(screens(make(s, "screens, first")["id"]) == screens(make(s, "screens, second")["id"]),
           "two issues of one type and status differ in their transitions or screens")


@pytest.mark.assumption("J-141")
def test_a_resolution_on_the_screen_of_a_transition_is_stored(writable, observe):
    s = writable
    for issuetype in standard_types(s):
        issue = make(s, "looking for a transition screen", issuetype=issuetype)["id"]
        visited = set()
        while (here := status_of(s, issue)) not in visited:
            visited.add(here)
            found = ways(s, issue)
            screen = next((w for w in found if w.get("hasScreen") and "resolution" in w.get("fields", {})), None)
            if screen:
                observe("env.a_transition_requires_a_field", any(f.get("required") for f in screen["fields"].values()))
                current = read(s, issue, "resolution").get("resolution") or {}
                wanted = next(v["id"] for v in screen["fields"]["resolution"]["allowedValues"] if v["id"] != current.get("id"))
                answered(go(s, issue, screen, fields={"resolution": {"id": wanted}}), 204, "transition with a resolution")
                expect(status_of(s, issue) == screen["to"]["id"], "the status did not change")
                expect(read(s, issue, "resolution")["resolution"]["id"] == wanted, "the resolution was not stored")
                return
            onward = next((w for w in found if w["to"]["id"] not in visited
                           and w["to"]["statusCategory"]["key"] == "indeterminate"), None)
            if not onward:
                break
            answered(go(s, issue, onward), 204, "transition")
    pytest.skip("no transition of this project has a screen with resolution")


@pytest.mark.assumption("J-140")
def test_a_transition_of_another_status_is_refused(writable):
    s = writable
    for issuetype in standard_types(s):
        issue = make(s, "looking for a closed way", issuetype=issuetype)["id"]
        seen: dict[str, set[str]] = {}
        while (here := status_of(s, issue)) not in seen:
            found = ways(s, issue)
            seen[here] = {w["id"] for w in found}
            closed = sorted(set().union(*seen.values()) - seen[here])
            if closed:
                r = go(s, issue, {"id": closed[0]})
                answered(r, 400, "a transition that is not open")
                expect(in_jiras_words(r), "the refusal is not in Jira's error form, so the flush would call it unknown")
                expect(status_of(s, issue) == here, "the status changed although the transition was refused")
                return
            onward = next((w for w in found if w["to"]["id"] not in seen), None)
            if not onward:
                break
            answered(go(s, issue, onward), 204, "transition")
    pytest.skip("every transition that was met is open from every status that was met")


@pytest.mark.assumption("J-122")
def test_a_resolution_without_a_screen_is_refused_with_the_transition(writable, observe):
    s = writable
    issue = make(s, "resolution without a screen")["id"]
    way = way_to(ways(s, issue), "done")
    if "resolution" in way.get("fields", {}):
        pytest.skip("the transition to Done of this project has resolution on its screen")
    before = status_of(s, issue)
    wanted = s.get(f"{API}/resolution").json()[0]["id"]
    r = go(s, issue, way, fields={"resolution": {"id": wanted}})
    answered(r, 400, "a resolution with a transition without a screen")
    expect(list(r.json().get("errors", {})) == ["resolution"], "the refusal does not name the field resolution alone")
    expect(status_of(s, issue) == before, "the status changed although the request was refused")
    answered(go(s, issue, way), 204, "transition")
    expect(status_of(s, issue) == way["to"]["id"], "the status did not change")
    observe("env.done_sets_a_resolution", bool(read(s, issue, "resolution")["resolution"]))
    stamp = updated(s, issue)
    if any(w["id"] == way["id"] for w in ways(s, issue)):
        answered(go(s, issue, way), 204, "the same transition again")
        observe("transitions.the_same_again_moves_updated", updated(s, issue) != stamp)


@pytest.mark.assumption("J-162")
def test_a_company_managed_project_takes_a_resolution_as_an_edit(writable, observe):
    """Step 3 of P-13 (M-W9): after the transition, an edit of resolution alone."""
    s = writable
    if not s.is_mock and project(s)["style"] != "classic":
        pytest.skip("the test project is team-managed: M-W9 needs a company-managed one")
    issue = make(s, "resolution as an edit")["id"]
    way = way_to(ways(s, issue), "done")
    answered(go(s, issue, way), 204, "transition")
    current = read(s, issue, "resolution").get("resolution") or {}
    wanted = next(v["id"] for v in s.get(f"{API}/resolution").json() if v["id"] != current.get("id"))
    r = edit(s, issue, {"resolution": {"id": wanted}})
    observe("env.company_edit_of_resolution_status", r.status_code)
    answered(r, 200, "edit of resolution")
    expect((r.json()["fields"].get("resolution") or {}).get("id") == wanted, "the answer does not show the resolution")
    expect(read(s, issue, "resolution")["resolution"]["id"] == wanted, "the resolution was not stored")


# ---------------------------------------------------------------- creates, comments, worklogs

@pytest.mark.assumption("J-120")
@pytest.mark.assumption("J-49")
def test_created_issues_keep_their_order_and_marker_and_the_search_for_lost_ones_finds_them(writable, observe):
    s = writable
    markers = [{"commit": f"{s.run_label}-commit", "row": n} for n in (1, 2, 3)]
    updates = [s.fields(f"duckdb-jira contract: row {m['row']}", assignee=None) | {"properties": [{"key": MARKER, "value": m}]}
               for m in markers]
    del updates[1]["fields"]["summary"]
    r = s.create_many(updates)
    answered(r, 201, "bulk create with a bad row")
    expect([e["failedElementNumber"] for e in r.json()["errors"]] == [1], "the bad row is not the one that is named")
    ids = [i["id"] for i in r.json()["issues"]]
    expect(len(ids) == 2, "not two issues were made")
    found = {i["id"]: i for i in fetch(s, ids, "summary", properties=[MARKER])["issues"]}
    expect([found[i]["properties"][MARKER] for i in ids] == [markers[0], markers[2]], "markers or order differ")
    expect(all(type(found[i]["properties"][MARKER]["row"]) is int for i in ids), "the row is no whole number")
    observe("bulk_create.in_the_order_sent", [found[i]["fields"]["summary"][-5:] for i in ids] == ["row 1", "row 3"])

    # `CreatedLately`, but with the key of the project: the guard of the contract suite takes no project id
    body = {"jql": f'project IN ({s.project}) AND creator = currentUser() AND created >= "-60m" ORDER BY created DESC',
            "fields": ["summary", "project", "created"], "properties": [MARKER], "maxResults": 100}

    def marked() -> bool:
        answer = s.post(f"{API}/search/jql", body)
        answered(answer, 200, "search for created issues")
        brought = {i["id"]: i.get("properties", {}).get(MARKER) for i in answer.json()["issues"]}
        return [brought.get(i) for i in ids] == [markers[0], markers[2]]
    settle(marked, 0.2 if s.is_mock else STABLE)


@pytest.mark.assumption("J-49")
def test_the_marker_of_a_comment_and_a_worklog_is_read_back_as_the_flush_reads_it(writable):
    s = writable
    issue = make(s, "comment and worklog with a marker")["id"]
    url = f"{API}/issue/{issue}"
    marker = {"commit": f"{s.run_label}-commit", "row": 1}
    for what, body, params, size in (
            ("comment", {"body": doc("marked")}, {}, 100),
            ("worklog", {"timeSpentSeconds": 60, "comment": doc("marked"), "started": "2026-01-05T09:00:00.000+0000"},
             {"notifyUsers": "false"}, 5000)):
        made = s.post(f"{url}/{what}", body | {"properties": [{"key": MARKER, "value": marker}]}, **params)
        answered(made, 201, what)
        expect(isinstance(made.json().get("id"), str), f"the answer to a new {what} has no id")
        page = s.get(f"{url}/{what}", startAt=0, maxResults=size, expand="properties")
        answered(page, 200, f"the {what}s of the issue")
        page = page.json()
        expect(type(page.get("total")) is int and page["total"] == 1, f"total of the {what}s is not 1")
        (child,) = page[what + "s"]
        expect(child["id"] == made.json()["id"], f"the {what} of the list is another one")
        values = [p["value"] for p in child.get("properties", []) if p["key"] == MARKER]
        expect(values == [marker] and type(values[0]["row"]) is int, f"the marker of the {what} is not as sent")


# ---------------------------------------------------------------- reconciled searches

@pytest.mark.assumption("J-19")
@pytest.mark.assumption("J-32")
@pytest.mark.assumption("J-75")
@pytest.mark.assumption("J-76")
def test_a_reconciled_search_places_an_issue_that_it_never_listed(writable, observe):
    s = writable
    mark = "reconciled"
    mine = f'labels = "{s.run_label}" AND labels = "{mark}"'
    older = [make(s, f"older {n}", labels=(mark,))["id"] for n in (1, 2)]
    settle(lambda: sorted(s.ids(mine)) == sorted(older), 0.2 if s.is_mock else STABLE)
    try:
        if s.is_mock:  # a search that lags: it must not know the new issue yet
            s.http.post("/__mock/config", json={"index_lag": 60}).raise_for_status()
        new = make(s, "never listed", labels=(mark,))["id"]
        with_new = {"reconcileIssues": [int(new)]}
        expect(s.ids(f"{mine} ORDER BY created DESC", **with_new) == [new, *reversed(older)], "newest first: not in place")
        expect(s.ids(f"{mine} ORDER BY created ASC", **with_new) == [*older, new], "oldest first: not in place")
        expect(s.ids(f"{mine} ORDER BY key ASC", **with_new) == [*older, new], "by key: not in place")
        first = s.page(f"{mine} ORDER BY created DESC", maxResults=1, fields=["summary"], **with_new).json()
        rest = s.page(f"{mine} ORDER BY created DESC", maxResults=5, fields=["summary"],
                      nextPageToken=first["nextPageToken"], **with_new).json()
        expect([i["id"] for i in first["issues"] + rest["issues"]] == [new, *reversed(older)], "the pages differ")
        observe("env.new_issue_listed_without_reconcile", new in s.ids(mine))

        # an edit after which the issue does not match any more (J-76), then a delete (J-75)
        answered(edit(s, older[0], {"labels": [LABEL, s.run_label]}), 200, "edit")
        expect(s.ids(mine, reconcileIssues=[int(older[0]), int(new)]).count(older[0]) == 0,
               "an edited issue that does not match is still listed")
        expect(s.delete(new) == 204, "delete")
        answer = fetch(s, [new, older[1]], "summary")
        expect([i["id"] for i in answer["issues"]] == [older[1]] and answer["issueErrors"] == [],
               "a deleted issue is not simply left out of a bulkfetch")
        expect(new not in s.ids(mine, reconcileIssues=[int(new)]), "a deleted issue is still listed")
    finally:
        if s.is_mock:
            s.http.post("/__mock/config", json={"index_lag": 0}).raise_for_status()


# ---------------------------------------------------------------- deletes

@pytest.mark.assumption("J-123")
@pytest.mark.assumption("J-53")
def test_deleting_issues_with_children(writable, observe):
    s = writable
    types = project(s)["issueTypes"]
    subtask = next((t["name"] for t in types if t["subtask"]), None)
    epic = next((t["name"] for t in types if t["name"] == "Epic"), None)
    if not subtask or not epic:
        pytest.skip("the project has no sub-task type or no Epic")
    parent = make(s, "with a sub-task")["id"]
    child = make(s, "the sub-task", issuetype=subtask, parent={"id": parent})["id"]
    expect([t["id"] for t in read(s, parent, "subtasks")["subtasks"]] == [child], "`subtasks` does not list the sub-task")
    (brought,) = fetch(s, [child], "issuetype")["issues"]
    expect(brought["fields"]["issuetype"].get("subtask") is True, "the type of a sub-task does not say so")

    r = s.request("DELETE", f"{API}/issue/{parent}")
    answered(r, 400, "delete of an issue with a sub-task")
    expect("deleteSubtasks" in " ".join(r.json()["errorMessages"]), "the refusal does not name deleteSubtasks")
    before = updated(s, parent)
    expect(s.delete(child) == 204, "delete of the sub-task")
    observe("delete.of_a_subtask_moves_updated_of_the_parent", updated(s, parent) != before)
    expect(s.delete(parent) == 204, "delete of the parent")
    for r in (s.request("DELETE", f"{API}/issue/{parent}"),
              s.request("PUT", f"{API}/issue/{parent}", {"notifyUsers": "false"}, {"fields": {"summary": "gone"}})):
        answered(r, 404, "a change of a deleted issue")
        expect(r.json()["errorMessages"] == [GONE], "other words for an issue that is gone")

    top = make(s, "an epic", issuetype=epic)["id"]
    story = make(s, "in the epic", parent={"id": top})["id"]
    before = updated(s, story)
    expect(s.delete(top) == 204, "delete of the epic")
    expect("parent" not in read(s, story, "parent", "summary"), "the story still has a parent")
    observe("delete.of_an_epic_moves_updated_of_its_story", updated(s, story) != before)


@pytest.mark.assumption("J-124")
def test_writes_with_a_wrong_token_change_nothing(writable):
    """With a user that does not exist, so that no real account collects failed logins."""
    s = writable
    issue = make(s, "not to be changed by a wrong token")["id"]
    url = f"{API}/issue/{issue}"
    stamp = updated(s, issue)
    way = ways(s, issue)[0]

    def wrong(method: str, path: str, params: dict[str, Any], body: Any):
        s.guard.check(method, path, params, body)
        r = s.http.request(method, path, params=params, json=body, auth=NOBODY)
        expect("X-AACCOUNTID" not in r.headers, "an answer to a wrong token names an account")
        expect(r.headers.get("X-Seraph-LoginReason") == "AUTHENTICATED_FAILED", "the answer does not tell of the login")
        return r

    for method, path, params, body in (
            ("PUT", url, {"notifyUsers": "false"}, {"fields": {"summary": "wrong token"}}),
            ("POST", f"{url}/comment", {}, {"body": doc("wrong token")}),
            ("POST", f"{url}/worklog", {"notifyUsers": "false"}, {"timeSpentSeconds": 60}),
            ("POST", f"{url}/transitions", {}, {"transition": {"id": way["id"]}}),
            ("DELETE", url, {}, None)):
        r = wrong(method, path, params, body)
        answered(r, 404, f"{method} with a wrong token")
        expect(r.json()["errorMessages"] == [GONE], "other words than for an issue that is gone")

    update = s.fields("duckdb-jira contract: wrong token", assignee=None)
    r = wrong("POST", f"{API}/issue/bulk", {}, {"issueUpdates": [update]})
    if r.status_code == 201:  # a project that is open to anybody: they are of this run, and go with it
        for made in r.json()["issues"]:
            s.own(made)
    answered(r, 400, "bulk create with a wrong token")
    expect(bool(r.json().get("errors")), "the refusal of a bulk create has no list of errors")
    expect(updated(s, issue) == stamp, "the issue changed")


# ---------------------------------------------------------------- values

@pytest.mark.assumption("J-130")
def test_what_null_does(writable):
    s = writable
    r = s.post(f"{API}/issue", s.fields("duckdb-jira contract: nulls", assignee=None, duedate=None, description=None,
                                        parent=None, components=None))
    answered(r, 201, "create with nulls")
    issue = s.own(r.json())["id"]
    fields = read(s, issue, "duedate", "description", "parent", "assignee", "components", "summary")
    expect(all(fields.get(n) is None for n in ("duedate", "description", "assignee")) and fields.get("components") == []
           and "parent" not in fields, "a null of a create is not stored as nothing")
    r = s.post(f"{API}/issue", s.fields("duckdb-jira contract: null priority", assignee=None, priority=None))
    if r.status_code == 201:
        s.own(r.json())
    answered(r, 400, "create with a null priority")
    expect(r.json()["errors"] == {"priority": "Specify the Priority (name) in the string format"}, "other words")


@pytest.mark.assumption("J-131")
def test_a_document_without_content(writable):
    s = writable
    empty = {"type": "doc", "version": 1, "content": []}
    issue = make(s, "empty documents", description=empty)["id"]
    expect(read(s, issue, "description")["description"] is None, "a create does not store an empty document as null")
    for value in (empty, None):
        answered(edit(s, issue, {"description": doc("full")}), 200, "edit")
        answered(edit(s, issue, {"description": value}), 200, "edit to nothing")
        stored = read(s, issue, "description")["description"]
        expect(isinstance(stored, dict) and stored.get("content") == [],
               "an edit to nothing does not give an empty document")
    r = edit(s, issue, {"description": ""})
    answered(r, 400, "an empty string as a document")
    expect(in_jiras_words(r), "the refusal is not in Jira's error form")


@pytest.mark.assumption("J-21")
def test_a_long_description(writable, observe):
    """Is there a limit, and does Jira refuse in its own words? Only recorded."""
    s = writable
    issue = make(s, "a long description")["id"]
    r = edit(s, issue, {"description": doc("x" * 40_000)})
    observe("adf.a_text_of_40000_characters_status", r.status_code)
    expect(r.status_code == 200 or (r.status_code == 400 and in_jiras_words(r)), "neither stored nor refused in Jira's words")


@pytest.mark.assumption("J-125")
def test_the_sprint_field_takes_null_and_no_list(writable):
    s = writable
    fields = s.get(f"{API}/field").json()
    sprint = next((f["id"] for f in fields if f.get("schema", {}).get("custom") == "com.pyxis.greenhopper.jira:gh-sprint"), None)
    if not sprint:
        pytest.skip("the site has no Sprint field")
    issue = make(s, "sprint values")["id"]
    r = edit(s, issue, {sprint: None})
    if r.status_code == 400 and "appropriate screen" in r.text:
        pytest.skip("the Sprint field is not on the screen of the test project")
    answered(r, 200, "Sprint set to null")
    r = edit(s, issue, {sprint: [1]})
    answered(r, 400, "Sprint as a list")
    expect("The Sprint (id) must be a number" in r.text, "other words")
