"""The field issuelinks, and what a test can set up about links."""

import pytest

API = "/rest/api/3"


def change(mock, *changes):
    r = mock.post("/change", json=list(changes))
    assert r.status_code == 200, r.text


def configure(mock, **settings):
    r = mock.post("/config", json=settings)
    assert r.status_code == 200, r.text


def entries(client, key):
    r = client.post(f"{API}/issue/bulkfetch", json={"issueIdsOrKeys": [key], "fields": ["issuelinks"]})
    return r.json()["issues"][0]["fields"]["issuelinks"]


def ends(client, key):
    return [(e["type"]["name"], name, v["key"]) for e in entries(client, key) for name, v in e.items() if name.endswith("Issue")]


@pytest.mark.assumption("J-53")
def test_a_link_is_added_and_removed(client, mock):
    change(mock, {"add_link": "DEV-1", "to": "DEV-2"}, {"add_link": "DEV-1", "to": ["DEV-3", "DEV-2"], "type": "Relates"})
    assert ends(client, "DEV-1") == [("Blocks", "outwardIssue", "DEV-2"), ("Relates", "outwardIssue", "DEV-3"),
                                     ("Relates", "outwardIssue", "DEV-2")]
    assert ends(client, "DEV-2") == [("Blocks", "inwardIssue", "DEV-1"), ("Relates", "inwardIssue", "DEV-1")]
    change(mock, {"delete_link": "DEV-1", "to": "DEV-2"})
    assert ends(client, "DEV-1") == [("Relates", "outwardIssue", "DEV-3")] and ends(client, "DEV-2") == []


@pytest.mark.assumption("J-69")  # not measured: Jira refuses it; the change verb makes one, for what a reader does with it
def test_a_link_to_itself(client, mock):
    body = {"type": {"name": "Blocks"}, "inwardIssue": {"key": "DEV-1"}, "outwardIssue": {"key": "DEV-1"}}
    assert client.post(f"{API}/issueLink", json=body).status_code == 400
    change(mock, {"add_link": "DEV-1", "to": "DEV-1"})
    assert ends(client, "DEV-1") == [("Blocks", "outwardIssue", "DEV-1"), ("Blocks", "inwardIssue", "DEV-1")]
    one, two = entries(client, "DEV-1")
    assert one["id"] == two["id"]


@pytest.mark.assumption("J-65")  # which of the three Jira does is not measured
def test_a_link_to_an_issue_that_the_login_cannot_see(client, agent, mock):
    change(mock, {"add_link": "DEV-1", "to": "HR-1"})
    assert ends(client, "DEV-1") == [("Blocks", "outwardIssue", "HR-1")]
    assert entries(agent, "DEV-1") == []  # left out
    configure(mock, hidden_ends="bare")
    (bare,) = entries(agent, "DEV-1")
    assert set(bare) == {"id", "self", "type"}
    configure(mock, hidden_ends="shown")
    assert ends(agent, "DEV-1") == [("Blocks", "outwardIssue", "HR-1")]
    assert mock.post("/config", json={"hidden_ends": "gone"}).status_code == 400


@pytest.mark.assumption("J-66")
def test_links_are_fetched_for_100_issues_at_a_time(client, mock):
    def status(count, field):
        body = {"issueIdsOrKeys": ["DEV-1"] * count, "fields": ["project", field]}
        return client.post(f"{API}/issue/bulkfetch", json=body).status_code

    assert [status(n, "issuelinks") for n in (100, 101)] == [200, 400]
    assert status(101, "summary") == 200
    configure(mock, multi_valued=["summary"])  # such as a field of an app that is not known here
    assert [status(n, "summary") for n in (100, 101)] == [200, 400]


@pytest.mark.assumption("J-71")  # not measured
def test_a_site_without_issue_linking(client, mock):
    configure(mock, linking=False)
    assert "issuelinks" not in [f["id"] for f in client.get(f"{API}/field").json()]
    issue = client.post(f"{API}/issue/bulkfetch",
                        json={"issueIdsOrKeys": ["DEV-4"], "fields": ["project", "issuelinks"]}).json()["issues"][0]
    assert set(issue["fields"]) == {"project"}


def test_many_issues_can_be_added(mock, search):
    before = len(search("project = DEV"))
    change(mock, {"add_issues": 120, "project": "DEV"})
    found = search("project = DEV")
    assert len(found) == before + 120 and len(set(found)) == len(found)


def test_the_story_has_an_open_issue_that_waits_for_an_open_one(client, search):
    open_ones = set(search("statusCategory != done"))
    assert any(kind == "Blocks" and end == "inwardIssue" and other in open_ones
               for key in open_ones if key.startswith("SUP-") for kind, end, other in ends(client, key))


@pytest.mark.assumption("J-53")
def test_the_link_types_of_a_site(client):
    """Each with its name and the two phrases, which a new link is named by."""
    types = client.get(f"{API}/issueLinkType").json()["issueLinkTypes"]
    assert [(t["name"], t["outward"], t["inward"]) for t in types][:2] == [
        ("Blocks", "blocks", "is blocked by"), ("Relates", "relates to", "relates to")]
    assert all(t["id"] for t in types)


@pytest.mark.assumption("J-160")
def test_the_same_link_again_is_answered_alike_and_makes_none(client):
    """Measured: the answer is a 201 again, there is still one link, and neither issue moves."""
    body = {"type": {"name": "Blocks"}, "inwardIssue": {"key": "DEV-2"}, "outwardIssue": {"key": "DEV-3"}}

    def state():
        found = [client.get(f"{API}/issue/{key}").json()["fields"] for key in ("DEV-2", "DEV-3")]
        return [(len(f["issuelinks"]), f["updated"]) for f in found]

    first = client.post(f"{API}/issueLink", json=body)
    before = state()
    again = client.post(f"{API}/issueLink", json=body)
    assert [(r.status_code, r.content, r.headers["content-type"]) for r in (first, again)] == [(201, b"", "application/json")] * 2
    assert state() == before
