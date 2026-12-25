"""What the tests of jira_sync need of the mock: one test per line of docs/design/sync.md, 7."""

import json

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
