"""J-14, J-15, J-18, J-19, J-21 .. J-25: writes, how soon they are seen, and records read by id."""

from __future__ import annotations

import time

import pytest

from jira_site import API, LABEL


@pytest.mark.assumption("J-18")
def test_bulk_create_keeps_what_is_valid(writable):
    s = writable
    no_summary, bad_type = s.fields("x"), s.fields("x", issuetype="Nope")
    del no_summary["fields"]["summary"]
    r = s.create_many([s.fields("valid 1"), no_summary, s.fields("valid 2"), bad_type])
    body = r.json()
    assert (r.status_code, len(body["issues"])) == (201, 2)
    assert [(e["failedElementNumber"], e["status"], list(e["elementErrors"]["errors"])) for e in body["errors"]] == [
        (1, 400, ["summary"]), (3, 400, ["issuetype"])]
    summaries = [s.get(f"{API}/issue/{i['id']}", fields="summary").json()["fields"]["summary"] for i in body["issues"]]
    assert summaries == ["valid 1", "valid 2"]
    for i in body["issues"]:
        assert s.delete(i["id"]) == 204
    r = s.create_many([no_summary, bad_type])
    assert r.status_code == 400 and r.json()["issues"] == [] and len(r.json()["errors"]) == 2
    r = s.create_many([no_summary] * 51)
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["No more than 50 issues can be created in a single request."])


def seconds_until(condition) -> float:
    start = time.monotonic()
    while not condition():
        assert time.monotonic() - start < 60, "not visible after a minute"
        time.sleep(0.2)
    return round(time.monotonic() - start, 1)


@pytest.mark.assumption("J-19")
def test_reconciled_issues_are_seen_at_once(writable, observe):
    s = writable
    new = s.create("fresh")
    number, find = int(new["id"]), f'labels = "{s.run_label}" AND id = {new["id"]}'
    assert s.ids(find, reconcileIssues=[number]) == [new["id"]]
    observe("env.seconds_until_created_is_found", seconds_until(lambda: s.ids(find)))
    s.edit(new["id"], labels=[LABEL, s.run_label, "changed"])
    changed = f'{find} AND labels = "changed"'
    assert s.ids(changed, reconcileIssues=[number]) == [new["id"]]
    observe("env.seconds_until_edit_is_found", seconds_until(lambda: s.ids(changed)))
    assert s.delete(new["id"]) == 204
    by_label = f'labels = "{s.run_label}" AND labels = "changed"'
    assert s.ids(by_label, reconcileIssues=[number]) == []
    observe("env.seconds_until_deleted_is_gone", seconds_until(lambda: not s.ids(by_label)))


@pytest.mark.assumption("J-21")
def test_documents_are_stored(writable):
    s = writable
    line = {"type": "paragraph", "content": [{"type": "text", "text": 'He said "hi" \\ 😀'}, {"type": "hardBreak"},
                                             {"type": "text", "text": "b"}]}
    doc = {"type": "doc", "version": 1, "content": [line, {"type": "paragraph", "content": []}, line]}
    new = s.create("document", description=doc)
    stored = s.get(f"{API}/issue/{new['id']}").json()["fields"]["description"]
    assert [p.get("content", []) for p in stored["content"]] == [p["content"] for p in doc["content"]]
    r = s.post(f"{API}/issue", s.fields("x", description="plain"))
    assert (r.status_code, r.json()["errors"]) == (
        400, {"description": "The field value is not valid Atlassian Document Format (ADF) content."})
    assert s.delete(new["id"]) == 204


@pytest.mark.assumption("J-22")
@pytest.mark.assumption("J-23")
def test_transition_and_changelog(writable, observe):
    s = writable
    new = s.create("old summary")
    url = f"{API}/issue/{new['id']}"
    s.edit(new["id"], summary="new summary")
    offered = s.get(f"{url}/transitions").json()["transitions"]
    done = next(t["id"] for t in offered if t["to"]["name"] == "Done")
    assert s.post(f"{url}/transitions", {"transition": {"id": done}}).status_code == 204
    fields = s.get(url).json()["fields"]
    assert (fields["status"]["name"], fields["resolution"]["name"]) == ("Done", "Done") and fields["resolutiondate"]
    assert s.post(f"{url}/transitions", {"transition": {"id": "999"}}).status_code == 400
    log = s.get(f"{url}/changelog").json()
    assert log["isLast"] and [[i["field"] for i in h["items"]] for h in log["values"]] == [["summary"], ["status", "resolution"]]
    assert isinstance(log["values"][0]["created"], str) and log["values"][0]["items"][0]["from"] is None
    (bulk,) = s.post(f"{API}/changelog/bulkfetch", {"issueIdsOrKeys": [new["id"]]}).json()["issueChangeLogs"]
    histories = bulk["changeHistories"]
    observe("changelog.bulk_newest_first", [h["id"] for h in histories] == [h["id"] for h in reversed(log["values"])])
    observe("changelog.bulk_time_digits", len(str(histories[0]["created"])))
    observe("changelog.bulk_leaves_out_nulls", "from" not in histories[-1]["items"][0])
    assert s.delete(new["id"]) == 204


@pytest.mark.assumption("J-24")
def test_bulk_fetch(writable, issues, observe):
    ids = sorted(issues, key=int)
    gone = writable.create("deleted")
    assert writable.delete(gone["id"]) == 204
    r = writable.post(f"{API}/issue/bulkfetch", {"issueIdsOrKeys": [ids[2], gone["id"], ids[0]], "fields": ["summary"]})
    assert [i["id"] for i in r.json()["issues"]] == [ids[0], ids[2]]
    observe("bulkfetch.missing_issue_is_an_error", len(r.json()["issueErrors"]) > 0)
    r = writable.post(f"{API}/issue/bulkfetch", {"issueIdsOrKeys": ids[:101], "fields": ["*all"]})
    assert r.status_code == 400
    r = writable.post(f"{API}/issue/bulkfetch", {"issueIdsOrKeys": ids[:101], "fields": ["summary"]})
    assert len(r.json()["issues"]) == 101


@pytest.mark.assumption("J-25")
def test_a_field_that_cannot_be_set_hides_other_errors(writable, issues):
    r = writable.request("PUT", f"{API}/issue/{min(issues, key=int)}", {"notifyUsers": "false"},
                         {"fields": {"summary": "", "nonsense": 1}})
    assert (r.status_code, r.json()["errors"]) == (
        400, {"nonsense": "Field 'nonsense' cannot be set. It is not on the appropriate screen, or unknown."})


@pytest.mark.assumption("J-14")
def test_fields(site, issues):
    fields = {f["id"]: f for f in site.get(f"{API}/field").json()}
    assert "schema" not in fields["parent"] and "schema" not in fields["issuekey"]
    types = {i: fields[i]["schema"]["type"] for i in ("summary", "description", "duedate", "created", "assignee", "status", "labels")}
    assert types == {"summary": "string", "description": "string", "duedate": "date", "created": "datetime", "assignee": "user",
                     "status": "status", "labels": "array"}
    sprint = [f for f in fields.values() if f.get("schema", {}).get("custom") == "com.pyxis.greenhopper.jira:gh-sprint"]
    assert [f["schema"]["items"] for f in sprint] == ["json"]
    without_parent = [f for f in issues.values() if "parent" not in f]
    assert len(without_parent) == len(issues)


@pytest.mark.assumption("J-15")
def test_boards_and_sprints(site):
    boards = site.get("/rest/agile/1.0/board", projectKeyOrId=site.project).json()
    assert {"maxResults", "startAt", "total", "isLast", "values"} <= set(boards)
    assert all({"id", "name", "type"} <= set(b) for b in boards["values"])
    for board in boards["values"]:
        if board["type"] == "scrum":
            sprints = site.get(f"/rest/agile/1.0/board/{board['id']}/sprint").json()
            assert all({"id", "name", "state", "originBoardId"} <= set(s) for s in sprints["values"])
