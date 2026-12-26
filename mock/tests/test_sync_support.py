"""What the tests of jira_sync need of the mock: one test per line of docs/design/sync.md, 7."""

import datetime as dt
import json
from email.utils import parsedate_to_datetime

import pytest

from conftest import API


def change(mock, *changes):
    r = mock.post("/change", json=list(changes))
    assert r.status_code == 200, r.text


def updated(client, key):
    return client.get(f"{API}/issue/{key}", params={"fields": "updated"}).json()["fields"]["updated"]


def fields_of(client, key, *names):
    return client.get(f"{API}/issue/{key}", params={"fields": ",".join(names)}).json()["fields"]


# ---------------------------------------------------------------- what moves `updated`, and what does not

@pytest.mark.assumption("J-72")
@pytest.mark.parametrize("what", ["comment", "worklog"])
def test_editing_and_deleting_a_child_moves_updated(client, mock, what):
    def children():
        return client.get(f"{API}/issue/DEV-5/{what}").json()[what + "s"]
    first, newest = children()[0], children()[-1]
    changed = {"body": "Neu"} if what == "comment" else {"seconds": 1234, "comment": "Neu"}
    before = updated(client, "DEV-5")
    change(mock, {f"edit_{what}": "DEV-5", **changed})  # without an id: the newest
    after = children()[-1]
    assert after["id"] == newest["id"] and "Neu" in json.dumps(after)
    assert what == "comment" or after["timeSpentSeconds"] == 1234
    assert updated(client, "DEV-5") > before
    before = updated(client, "DEV-5")
    change(mock, {f"delete_{what}": "DEV-5", "id": first["id"]})
    assert first["id"] not in [c["id"] for c in children()]
    assert updated(client, "DEV-5") > before


@pytest.mark.parametrize("wanted", [{"delete_comment": "DEV-4"}, {"edit_worklog": "DEV-5", "id": "1", "seconds": 60}])
def test_a_child_that_is_not_there_is_refused(mock, wanted):
    r = mock.post("/change", json=wanted)
    assert r.status_code == 400 and "no " in r.json()["errorMessages"][0] and "unknown change" not in r.text


@pytest.mark.assumption("J-73")
def test_deleting_the_other_end_of_a_link_leaves_updated(client, mock):
    before = updated(client, "DEV-4")
    change(mock, {"delete": "DEV-6"})
    assert fields_of(client, "DEV-4", "issuelinks")["issuelinks"] == []
    assert updated(client, "DEV-4") == before


@pytest.mark.assumption("J-150")
def test_a_silent_edit_and_renamed_names_leave_updated(client, mock, search):
    change(mock, {"add_comment": "DEV-1"})  # not the silent part: the clock is past the seed
    before = {key: updated(client, key) for key in ("SUP-2", "DEV-5")}
    history = client.get(f"{API}/issue/SUP-2/changelog").json()["total"]
    status = fields_of(client, "SUP-2", "status")["status"]["name"]
    change(mock, {"edit_silently": "SUP-2", "fields": {"labels": ["quiet"]}},
           {"rename_status": status, "to": "Wartet"}, {"rename_sprint": "DEV Sprint 1", "to": "Erster Sprint"})
    assert fields_of(client, "SUP-2", "labels")["labels"] == ["quiet"] and search("labels = quiet") == ["SUP-2"]
    assert fields_of(client, "SUP-2", "status")["status"]["name"] == "Wartet"
    assert client.get(f"{API}/issue/SUP-2/changelog").json()["total"] == history
    assert "Erster Sprint" in [s["name"] for s in client.get("/rest/agile/1.0/board/1/sprint").json()["values"]]
    assert {key: updated(client, key) for key in before} == before


def test_updated_can_be_set_also_to_the_future(client, mock, search):
    change(mock, {"set_updated": {"SUP-1": "2031-05-06T07:08:00.000+0000", "SUP-2": "2020-01-01T00:00:00Z"}})
    assert updated(client, "SUP-1") == "2031-05-06T09:08:00.000+0200"  # in the zone of who asks
    assert search('project = SUP AND updated >= "2031-01-01"') == ["SUP-1"]
    assert search('project = SUP AND updated < "2021-01-01"') == ["SUP-2"]


# ---------------------------------------------------------------- an index that is behind, without sleeping

def ids(client, *keys):
    return [int(client.get(f"{API}/issue/{key}").json()["id"]) for key in keys]


def test_a_frozen_index_sees_no_write_until_it_is_thawed(client, mock, search):
    sup2, sup5 = ids(client, "SUP-2", "SUP-5")
    change(mock, {"freeze_index": True})
    change(mock, {"edit": "SUP-2", "fields": {"labels": ["fresh"]}}, {"delete": "SUP-5"}, {"add_issues": 1, "project": "SUP"})
    assert fields_of(client, "SUP-2", "labels")["labels"] == ["fresh"]  # reading by id does not lag
    assert search("labels = fresh") == [] and "SUP-41" not in search("project = SUP")
    listed = client.post(f"{API}/search/jql", json={"jql": "project = SUP", "maxResults": 5000}).json()["issues"]
    assert {"id": str(sup5)} in listed
    assert search("labels = fresh", reconcileIssues=[sup2, sup5]) == ["SUP-2"]
    change(mock, {"thaw_index": True})
    assert search("labels = fresh") == ["SUP-2"]
    assert "SUP-41" in search("project = SUP") and "SUP-5" not in search("project = SUP")


def test_an_unlisted_issue_is_found_only_when_it_is_reconciled(client, mock, search):
    sup1, = ids(client, "SUP-1")
    count = lambda: client.post(f"{API}/search/approximate-count", json={"jql": "project = SUP"}).json()["count"]
    before = count()
    change(mock, {"unlist": ["SUP-1"]})
    assert "SUP-1" not in search("project = SUP") and count() == before - 1
    assert "SUP-1" in search("project = SUP", reconcileIssues=[sup1])
    assert client.post(f"{API}/issue/bulkfetch", json={"issueIdsOrKeys": ["SUP-1"]}).json()["issues"][0]["key"] == "SUP-1"
    change(mock, {"unlist": []})
    assert "SUP-1" in search("project = SUP")


def test_reset_shows_the_index_everything_again(client, mock, search):
    change(mock, {"freeze_index": True}, {"unlist": ["SUP-1"]})
    mock.post("/reset")
    change(mock, {"edit": "SUP-2", "fields": {"labels": ["after"]}})
    assert "SUP-1" in search("project = SUP") and search("labels = after") == ["SUP-2"]


# ---------------------------------------------------------------- what the login of now may see

def projects(by, **params):
    return [p["key"] for p in by.get(f"{API}/project/search", params=params).json()["values"]]


def bulk(by, *keys):
    r = by.post(f"{API}/issue/bulkfetch", json={"issueIdsOrKeys": list(keys), "fields": ["summary"]})
    assert r.status_code == 200, r.text
    return [i["key"] for i in r.json()["issues"]], r.json()["issueErrors"]


@pytest.mark.assumption("J-27")
def test_hidden_projects_and_issues(client, mock, search):
    change(mock, {"hide_projects": ["DEV"]}, {"hide_issues": ["SUP-2"]})
    assert projects(client, action="browse") == ["HR", "SUP"] == projects(client)
    assert bulk(client, "DEV-1", "SUP-2", "SUP-3") == (["SUP-3"], [])
    assert search("project in (SUP, DEV)").count("SUP-2") == 0 and search("project = SUP AND key != SUP-3")
    assert client.get(f"{API}/issue/SUP-2").status_code == 404
    change(mock, {"edit": "SUP-2", "fields": {"labels": ["unseen"]}})  # the changes of a test still reach them
    change(mock, {"hide_projects": []}, {"hide_issues": []})
    assert projects(client) == ["DEV", "HR", "SUP"]
    assert bulk(client, "DEV-1", "SUP-2")[0] == ["DEV-1", "SUP-2"]


def test_a_fault_can_hide_a_project_between_two_requests(client, mock):
    mock.post("/faults", json=[{"path": f"{API}/issue/bulkfetch", "do": {"hide_projects": ["SUP"]}}])
    assert bulk(client, "SUP-3") == ([], [])


@pytest.mark.assumption("J-77")
def test_browse_leaves_out_a_project_that_the_user_only_administers(client, mock):
    change(mock, {"administer_only": ["DEV"]})
    assert projects(client) == ["DEV", "HR", "SUP"] == projects(client, action="view")
    assert projects(client, action="browse") == ["HR", "SUP"]
    assert bulk(client, "DEV-1") == ([], [])
    r = client.get(f"{API}/project/search", params={"action": "rule"})
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["mock strict mode: unknown action 'rule'"])


# ---------------------------------------------------------------- issues that an answer leaves out without saying so

def changelog_of(client, *keys):
    r = client.post(f"{API}/changelog/bulkfetch", json={"issueIdsOrKeys": list(keys)})
    assert r.status_code == 200, r.text
    return {int(i["issueId"]) for i in r.json()["issueChangeLogs"]}


@pytest.mark.assumption("J-35")
def test_a_bulk_fetch_can_leave_issues_out_without_an_error(client, mock):
    mock.post("/faults", json=[{"path": f"{API}/issue/bulkfetch", "omit": ["SUP-2"], "times": 2}])
    assert bulk(client, "SUP-3") == (["SUP-3"], [])  # does not ask for it, and does not count
    sup2, = ids(client, "SUP-2")
    assert bulk(client, "SUP-2", "SUP-3") == (["SUP-3"], [])
    assert bulk(client, str(sup2)) == ([], [])
    assert bulk(client, "SUP-2") == (["SUP-2"], [])


@pytest.mark.assumption("J-79")
def test_the_bulk_changelog_can_leave_issues_out_on_its_own(client, mock):
    two, three = ids(client, "DEV-2", "DEV-3")
    assert changelog_of(client, "DEV-2", "DEV-3") == {two, three}
    mock.post("/faults", json=[{"path": f"{API}/changelog/bulkfetch", "omit": [str(two)]}])
    assert bulk(client, "DEV-2")[0] == ["DEV-2"]
    assert changelog_of(client, "DEV-2", "DEV-3") == {three}
    assert changelog_of(client, "DEV-2", "DEV-3") == {two, three}


# ---------------------------------------------------------------- archived

@pytest.mark.assumption("J-78")
def test_an_archived_issue_is_read_by_id_and_found_by_no_search(client, mock, search):
    sup2, = ids(client, "SUP-2")
    asked = {"issueIdsOrKeys": ["SUP-2", "SUP-3"], "fields": ["project", "archiveddate"]}
    change(mock, {"archive_issue": "SUP-2"})
    assert "SUP-2" not in search("project = SUP") and "SUP-2" not in search("project = SUP", reconcileIssues=[sup2])
    listed = client.post(f"{API}/search/jql", json={"jql": "project = SUP", "maxResults": 5000}).json()["issues"]
    assert {"id": str(sup2)} not in listed
    two, three = client.post(f"{API}/issue/bulkfetch", json=asked).json()["issues"]
    assert two["fields"]["archiveddate"][:2] == "20" and three["fields"]["archiveddate"] is None
    assert "archiveddate" in fields_of(client, "SUP-2", "*all") and "archiveddate" not in fields_of(client, "SUP-3", "*all")


@pytest.mark.assumption("J-151")
def test_an_archived_project_is_listed_only_on_request_and_keeps_its_issues(client, mock, search):
    sup1, = ids(client, "SUP-1")
    change(mock, {"archive_project": "SUP"})
    assert projects(client, action="browse") == ["DEV", "HR"]
    r = client.get(f"{API}/project/search", params={"status": ["live", "archived"], "action": "browse"}).json()["values"]
    assert [p["key"] for p in r if p.get("archived")] == ["OLD", "SUP"]
    assert search("project in (SUP, HR)", reconcileIssues=[sup1]) == search("project = HR")
    assert client.post(f"{API}/search/approximate-count", json={"jql": "project = SUP"}).json() == {"count": 0}
    assert bulk(client, "SUP-1") == (["SUP-1"], [])
    assert fields_of(client, "SUP-1", "project", "archiveddate")["archiveddate"] is None
    mock.post("/reset")
    assert "SUP-1" in search("project = SUP")


# ---------------------------------------------------------------- a field that goes and comes back

COOLANT = "customfield_10038"


def field_ids(client):
    return [f["id"] for f in client.get(f"{API}/field").json()]


@pytest.mark.assumption("J-152")
def test_a_hidden_field_is_nowhere_until_it_is_shown_again(client, mock, search):
    key = search(f"cf[10038] IS NOT EMPTY")[0]
    value = fields_of(client, key, COOLANT)[COOLANT]
    change(mock, {"hide_field": COOLANT})
    assert COOLANT not in field_ids(client)
    assert COOLANT not in client.get(f"{API}/issue/{key}").json()["fields"]
    one = client.post(f"{API}/issue/bulkfetch", json={"issueIdsOrKeys": [key], "fields": ["summary", COOLANT]}).json()["issues"][0]
    assert list(one["fields"]) == ["summary"]
    r = client.post(f"{API}/jql/parse", json={"queries": ["cf[10038] IS NOT EMPTY"]}).json()["queries"][0]
    assert "does not exist" in r["errors"][0]
    change(mock, {"show_field": COOLANT})
    assert COOLANT in field_ids(client) and fields_of(client, key, COOLANT)[COOLANT] == value
    r = mock.post("/change", json={"hide_field": "summary"})
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["no custom field 'summary'"])


# ---------------------------------------------------------------- Jira's clock

def clock(response):
    return parsedate_to_datetime(response.headers["Date"])


def test_the_clock_of_the_site_can_differ(client, mock):
    mock.post("/config", json={"clock_offset": -7200}).raise_for_status()
    before = clock(client.get(f"{API}/myself"))
    assert -7300 < (before - dt.datetime.now(dt.timezone.utc)).total_seconds() < -7100
    change(mock, {"edit": "SUP-2", "fields": {"labels": ["late"]}})
    written = dt.datetime.strptime(updated(client, "SUP-2"), "%Y-%m-%dT%H:%M:%S.%f%z")
    assert before <= written <= clock(client.get(f"{API}/myself")) + dt.timedelta(seconds=1)  # Date has no milliseconds (J-74)
    mock.post("/reset")
    assert abs((clock(client.get(f"{API}/myself")) - dt.datetime.now(dt.timezone.utc)).total_seconds()) < 100


@pytest.mark.parametrize("path", [f"{API}/myself", f"{API}/search/jql?jql=project%3DSUP"])
def test_an_answer_can_come_without_date(client, mock, path):
    mock.post("/faults", json=[{"path": path.split("?")[0], "no_date": True}]).raise_for_status()
    first, second = client.get(path), client.get(path)
    assert first.status_code == 200 and "Date" not in first.headers
    assert len(second.headers.get_list("Date")) == 1


# ---------------------------------------------------------------- an answer for somebody else

def test_an_answer_can_name_another_user_or_nobody(client, mock):
    mock.post("/faults", json=[{"path": f"{API}/search/jql", "headers": {"X-AACCOUNTID": who}} for who in ("somebody", "")])
    answers = [client.post(f"{API}/search/jql", json={"jql": "project = SUP"}) for _ in range(3)]
    assert [a.headers["X-AACCOUNTID"] for a in answers] == ["somebody", "", "712020:a0000001"]
    assert answers[0].json()["issues"] == answers[1].json()["issues"] == answers[2].json()["issues"] != []
