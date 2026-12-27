"""`update` in an edit and in a transition: it can add, and also remove, what hangs on an issue (J-148)."""

import pytest

from conftest import API


def doc(text):
    return {"type": "doc", "version": 1, "content": [{"type": "paragraph", "content": [{"type": "text", "text": text}]}]}


@pytest.fixture
def url(client):
    r = client.post(f"{API}/issue", json={"fields": {"project": {"key": "SUP"}, "issuetype": {"name": "Task"}, "summary": "u"}})
    return f"{API}/issue/{r.json()['key']}"


def edit(client, url, **update):
    return client.put(url, json={"update": update})


def listed(client, url, what):
    return client.get(f"{url}/{what}").json()[what + "s"]


def links(client, url):
    return client.get(url).json()["fields"]["issuelinks"]


def updated(client, url):
    return client.get(url).json()["fields"]["updated"]


@pytest.mark.assumption("J-148")
@pytest.mark.parametrize("what,add,change", [
    ("comment", {"body": doc("one")}, {"body": doc("two")}),
    ("worklog", {"timeSpentSeconds": 60}, {"timeSpentSeconds": 120})])
def test_comments_and_worklogs_are_added_changed_and_removed(client, mock, url, what, add, change):
    assert edit(client, url, **{what: [{"add": add}]}).status_code == 204
    (made,) = listed(client, url, what)
    before = updated(client, url)
    assert edit(client, url, **{what: [{"edit": {"id": made["id"]} | change}]}).status_code == 204
    (now,) = listed(client, url, what)
    assert {k: now[k] for k in change} == change and updated(client, url) > before
    before = updated(client, url)
    assert edit(client, url, **{what: [{"remove": {"id": made["id"]}}]}).status_code == 204
    assert listed(client, url, what) == [] and updated(client, url) > before
    assert [m["what"] for m in mock.get("/mails").json()][1:] == ["edit"] * 3


@pytest.mark.assumption("J-148")
def test_links_are_added_and_removed(client, url):
    assert edit(client, url, issuelinks=[{"add": {"type": {"name": "Blocks"}, "outwardIssue": {"key": "SUP-2"}}}]).status_code == 204
    (link,) = links(client, url)
    assert link["outwardIssue"]["key"] == "SUP-2"
    other = updated(client, f"{API}/issue/SUP-2")
    assert edit(client, url, issuelinks=[{"remove": {"id": link["id"]}}]).status_code == 204
    assert links(client, url) == [] and updated(client, f"{API}/issue/SUP-2") > other


@pytest.mark.assumption("J-148")
def test_an_attachment_can_be_removed(client, mock, url):
    key = url.rsplit("/", 1)[1]
    mock.post("/change", json={"add_attachment": key, "filename": "photo.jpg"}).raise_for_status()
    def of_the_issue():
        return [f for f in mock.get("/attachments").json() if f["issue"] == key]
    (file,) = of_the_issue()
    assert file["filename"] == "photo.jpg"
    assert edit(client, url, attachment=[{"remove": {"id": file["id"]}}]).status_code == 204
    assert of_the_issue() == []


@pytest.mark.assumption("J-148")
def test_a_transition_takes_an_update_too(client, url):
    r = client.post(f"{url}/transitions", json={"transition": {"id": "31"}, "update": {"comment": [{"add": {"body": doc("done")}}]}})
    assert r.status_code == 204, r.text
    assert [c["body"] for c in listed(client, url, "comment")] == [doc("done")]


@pytest.mark.parametrize("update,message", [
    ({"labels": [{"add": "x"}]}, "mock strict mode: unknown field 'labels' in update"),
    ({"comment": [{"set": []}]}, "mock strict mode: unknown operation 'set' of 'comment'"),
    ({"comment": [{"remove": {"id": "99999999"}}]}, "Mock: the issue has no comment '99999999'."),
    ({"comment": [{"add": {"body": "plain"}}]}, "The field value is not valid Atlassian Document Format (ADF) content.")])
def test_a_wrong_update_changes_nothing(client, url, update, message):
    first = {"worklog": [{"add": {"timeSpentSeconds": 60}}]}
    r = client.put(url, json={"fields": {"summary": "changed"}, "update": first | update})
    assert (r.status_code, r.json()["errorMessages"]) == (400, [message])
    assert listed(client, url, "worklog") == [] and client.get(url).json()["fields"]["summary"] == "u"
