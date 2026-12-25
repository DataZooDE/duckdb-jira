"""Who Jira mails about a change, and notifyUsers=false without the right to it (J-128)."""

import pytest

from conftest import API

REFUSED = "To discard the user notification either admin or project admin permissions are required."
SILENT = {"notifyUsers": "false"}
DOC = {"type": "doc", "version": 1, "content": []}


def mails(mock):
    return [(m["issue"], m["what"], m["by"]) for m in mock.get("/mails").json()]


def due(client, key="SUP-2"):
    return client.get(f"{API}/issue/{key}").json()["fields"]["duedate"]


def edit(client, value="2027-01-05", key="SUP-2", **params):
    return client.put(f"{API}/issue/{key}", params=params, json={"fields": {"duedate": value}})


@pytest.mark.assumption("J-128")
def test_every_change_mails_and_the_administrator_can_edit_silently(client, mock):
    made = client.post(f"{API}/issue", json={"fields": {"project": {"key": "SUP"}, "issuetype": {"name": "Task"},
                                                        "summary": "mail"}}).json()["key"]
    url = f"{API}/issue/{made}"
    assert edit(client, key=made, **SILENT).status_code == 204
    assert edit(client, "2027-01-06", key=made).status_code == 204
    assert edit(client, "2027-01-06", key=made).status_code == 204  # nothing changed: no mail
    client.post(f"{url}/transitions", json={"transition": {"id": "31"}}).raise_for_status()
    client.post(f"{url}/comment", json={"body": DOC}).raise_for_status()
    client.post(f"{url}/worklog", params=SILENT, json={"timeSpentSeconds": 60}).raise_for_status()
    client.post(f"{url}/worklog", json={"timeSpentSeconds": 60}).raise_for_status()
    client.post(f"{API}/issueLink", json={"type": {"name": "Blocks"}, "inwardIssue": {"key": made},
                                          "outwardIssue": {"key": "SUP-2"}}).raise_for_status()
    client.delete(url).raise_for_status()
    me = "712020:a0000001"
    assert mails(mock) == [(made, what, me) for what in
                           ("create", "edit", "transition", "comment", "worklog", "link", "delete")]
    mock.delete("/mails")
    assert mails(mock) == []


@pytest.mark.assumption("J-128")
def test_what_a_test_changes_mails_nobody_and_a_reset_forgets(client, mock):
    mock.post("/change", json={"edit": "SUP-2", "fields": {"duedate": "2027-02-01"}}).raise_for_status()
    assert mails(mock) == []
    edit(client)
    assert len(mails(mock)) == 1
    mock.post("/reset")
    assert mails(mock) == []


@pytest.mark.assumption("J-128")
@pytest.mark.parametrize("answer,status,stored,mailed", [
    (None, 204, True, True),  # the default: the parameter is ignored
    ("parameter_ignored", 204, True, True), ("refused", 403, False, False), ("edit_ignored", 204, False, False)])
def test_silent_without_the_right(agent, mock, answer, status, stored, mailed):
    if answer:
        mock.post("/config", json={"silent_without_right": answer}).raise_for_status()
    before = due(agent)
    r = edit(agent, **SILENT)
    assert r.status_code == status, r.text
    assert due(agent) == ("2027-01-05" if stored else before)
    assert bool(mails(mock)) == mailed
    if status == 403:
        assert r.json()["errorMessages"] == [REFUSED]
    r = agent.post(f"{API}/issue/SUP-2/worklog", params=SILENT, json={"timeSpentSeconds": 60})
    assert r.status_code == (403 if answer == "refused" else 201)
    assert agent.get(f"{API}/issue/SUP-2/worklog").json()["total"] == (1 if stored else 0)
    assert edit(agent, "2027-01-07").status_code == 204 and due(agent) == "2027-01-07"  # asked normally, it works


@pytest.mark.assumption("J-128")
def test_an_ignored_edit_answers_with_the_issue_as_it_was(agent, mock):
    mock.post("/config", json={"silent_without_right": "edit_ignored"}).raise_for_status()
    before = due(agent)
    r = edit(agent, returnIssue="true", **SILENT)
    assert (r.status_code, r.json()["fields"]) == (200, {"duedate": before})
    r = mock.post("/config", json={"silent_without_right": "loudly"})
    assert (r.status_code, r.json()["errorMessages"]) == (
        400, ["silent_without_right is refused, parameter_ignored or edit_ignored, not 'loudly'"])
