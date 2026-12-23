"""J-14, J-15, J-18, J-19, J-21 .. J-25, J-31, J-34: writes, how soon they are seen, and records read by id."""

from __future__ import annotations

import pytest

from jira_site import API, LABEL, STABLE, settle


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


@pytest.mark.assumption("J-19")
def test_reconciled_issues_are_seen_at_once(writable, observe):
    s = writable
    new = s.create("fresh")
    number, find = int(new["id"]), f'labels = "{s.run_label}" AND id = {new["id"]}'
    assert s.ids(find, reconcileIssues=[number]) == [new["id"]]
    s.edit(new["id"], labels=[LABEL, s.run_label, "changed"])
    changed = f'{find} AND labels = "changed"'
    assert s.ids(changed, reconcileIssues=[number]) == [new["id"]]
    settle(lambda: s.ids(changed), 0)
    assert s.delete(new["id"]) == 204
    by_label = f'labels = "{s.run_label}" AND labels = "changed"'
    observe("delete.gone_at_once_if_reconciled", s.ids(by_label, reconcileIssues=[number]) == [])
    settle(lambda: not s.ids(by_label), 0 if s.is_mock else STABLE)


@pytest.mark.assumption("J-34")
def test_filters_lag_behind_the_values_that_a_search_returns(writable, observe):
    """After each edit: does the first search return the new value, and does a filter find it? Only recorded."""
    s = writable
    stable = 0 if s.is_mock else STABLE
    new = s.create("lag")
    find = f'labels = "{s.run_label}" AND id = {new["id"]}'
    lag = {"created": settle(lambda: s.ids(find), stable)}
    values = filters = 0
    for n in range(5):
        s.edit(new["id"], labels=[LABEL, s.run_label, f"round-{n}"])
        issues = s.page(find, fields=["labels"]).json()["issues"]
        values += bool(issues) and f"round-{n}" in issues[0]["fields"]["labels"]
        filters += s.ids(f'{find} AND labels = "round-{n}"') == [new["id"]]
        lag["edited"] = settle(lambda n=n: s.ids(f'{find} AND labels = "round-{n}"'), 0)
    observe("env.first_search_after_5_edits_returns_the_new_value", values)
    observe("env.first_search_after_5_edits_filters_by_the_new_value", filters)
    assert s.delete(new["id"]) == 204
    lag["deleted"] = settle(lambda: not s.ids(find.partition(" AND ")[0] + ' AND labels = "round-4"'), stable)
    for what, (seconds, relapses) in lag.items():
        observe(f"env.seconds_until_{what}_is_seen", seconds)
        observe(f"env.relapses_after_{what}", relapses)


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
    assert log["isLast"] and [{i["field"] for i in h["items"]} for h in log["values"]] == [{"summary"}, {"status", "resolution"}]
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


@pytest.mark.assumption("J-24")
def test_bulk_fetch_limits(writable, issues):
    """100 issues, or 1000 if only simple fields are named. Repeated ids count, so that few issues are enough here."""
    def fetch(n, **body):
        return writable.post(f"{API}/issue/bulkfetch", {"issueIdsOrKeys": (list(issues) * 10)[:n], **body})
    for fields in (["summary"], ["description"]):
        assert len(fetch(101, fields=fields).json()["issues"]) == 101
    assert len(fetch(1000, fields=["summary"]).json()["issues"]) == len(issues)
    assert len(fetch(100, fields=["*all"]).json()["issues"]) == 100
    too_many = [(101, {}), (101, {"fields": ["*all"]}), (101, {"fields": ["*navigable"]}), (101, {"fields": ["-summary"]}),
                (101, {"fields": ["comment"]}), (101, {"fields": ["summary"], "expand": ["changelog"]}),
                (1001, {"fields": ["summary"]})]
    for n, body in too_many:
        r = fetch(n, **body)
        limit = "1,000" if n > 1000 else "100"
        assert (r.status_code, r.json()) == (400, [
            f"You are requesting to load too many issues. You may only load a maximum of {limit} issues by ID or key at a time."])


@pytest.mark.assumption("J-25")
def test_a_field_that_cannot_be_set_hides_other_errors(writable, issues):
    r = writable.request("PUT", f"{API}/issue/{min(issues, key=int)}", {"notifyUsers": "false"},
                         {"fields": {"summary": "", "nonsense": 1}})
    assert (r.status_code, r.json()["errors"]) == (
        400, {"nonsense": "Field 'nonsense' cannot be set. It is not on the appropriate screen, or unknown."})


@pytest.mark.assumption("J-14")
@pytest.mark.assumption("J-31")
def test_fields(site, issues, observe):
    observe("env.team_managed_project", bool(site.get(f"{API}/project/{site.project}").json().get("simplified")))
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
