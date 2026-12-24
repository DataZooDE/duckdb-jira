"""The data set of examples/support-to-development: `python -m mock_jira --data support`."""

import datetime as dt
import threading

import httpx
import pytest

from conftest import ADMIN, API

from mock_jira import support
from mock_jira.app import create_app
from mock_jira.server import serve

LINK_TYPES = {"Blocks": ("is blocked by", "blocks"), "Relates": ("relates to", "relates to"),
              "Duplicate": ("is duplicated by", "duplicates"), "Problem/Incident": ("is caused by", "causes")}


@pytest.fixture(scope="module")
def site():
    server = serve(create_app("support"), "127.0.0.1", 0)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    with httpx.Client(base_url=f"http://127.0.0.1:{server.server_port}", auth=ADMIN, timeout=30.0) as c:
        yield c
    server.shutdown()


def issues(site, jql, *fields):
    found, token = [], None
    while True:
        r = site.post(f"{API}/search/jql", json={"jql": jql, "fields": list(fields), "maxResults": 100,
                                                  **({"nextPageToken": token} if token else {})})
        assert r.status_code == 200, r.text
        found += r.json()["issues"]
        token = r.json().get("nextPageToken")
        if not token:
            return found


def at(text):
    return dt.datetime.fromisoformat(text).astimezone(dt.timezone.utc).replace(tzinfo=None)


def test_complaints_of_twenty_customers_and_the_bugs(site):
    complaints = issues(site, "project = SUP", "customfield_10038", "created")
    assert len(complaints) == 60
    assert len({c["fields"]["customfield_10038"] for c in complaints}) == 20
    assert all(at(c["fields"]["created"]) < support.AS_OF for c in complaints)
    bugs = [i for i in issues(site, "project = DEV", "issuetype") if i["fields"]["issuetype"]["name"] == "Bug"]
    assert len(bugs) == 25


def test_the_customer_field_has_its_label(site):
    named = {f["id"]: f["name"] for f in site.get(f"{API}/field").json()}
    assert named["customfield_10038"] == "Customer"
    site.post("/__mock/reset").raise_for_status()
    named = {f["id"]: f["name"] for f in site.get(f"{API}/field").json()}
    assert named["customfield_10038"] == "Customer" and len(issues(site, "project = SUP", "summary")) == 60


def test_three_releases_and_one_is_late(site):
    versions = site.get(f"{API}/project/DEV/versions").json()
    assert [v["released"] for v in versions] == [True, False, False]
    late = [v["name"] for v in versions if not v["released"] and v["releaseDate"] < support.AS_OF.date().isoformat()]
    assert late == ["4.2"]


@pytest.mark.assumption("J-53")
def test_a_link_names_the_other_end_alone_from_both_ends(site):
    ends = {}  # link id -> {issue key: (member, other key, type)}
    for issue in issues(site, "project IN (SUP, DEV)", "issuelinks"):
        for link in issue["fields"]["issuelinks"]:
            members = [m for m in ("inwardIssue", "outwardIssue") if m in link]
            assert len(members) == 1
            other = link[members[0]]
            assert set(other["fields"]) == {"summary", "status", "priority", "issuetype"}
            kind = link["type"]
            assert (kind["inward"], kind["outward"]) == LINK_TYPES[kind["name"]]
            ends.setdefault(link["id"], {})[issue["key"]] = (members[0], other["key"], kind["name"])
    assert {kind for both in ends.values() for _, _, kind in both.values()} == set(LINK_TYPES)
    for both in ends.values():
        (a, (member_a, other_a, _)), (b, (member_b, other_b, _)) = both.items()
        assert (other_a, other_b) == (b, a) and {member_a, member_b} == {"inwardIssue", "outwardIssue"}


def test_every_link_is_in_the_history_of_both_ends(site):
    linked = issues(site, "project = SUP", "issuelinks", "created")
    for issue in [i for i in linked if i["fields"]["issuelinks"]]:
        history = site.get(f"{API}/issue/{issue['key']}/changelog").json()["values"]
        added = {item["to"]: at(h["created"]) for h in history for item in h["items"] if item["field"] == "Link"}
        for link in issue["fields"]["issuelinks"]:
            other = link.get("inwardIssue") or link.get("outwardIssue")
            assert at(issue["fields"]["created"]) <= added[other["key"]] < support.AS_OF


def test_the_bulk_changelog_takes_a_history_with_links(site):
    keys = [i["key"] for i in issues(site, "project = SUP", "summary")]
    r = site.post(f"{API}/changelog/bulkfetch", json={"issueIdsOrKeys": keys, "fieldIds": ["status"]})
    assert r.status_code == 200 and r.json()["issueChangeLogs"]


def test_statuses_move_and_comments_tell(site):
    categories = {s["name"]: s["statusCategory"]["key"] for s in site.get(f"{API}/status").json()}
    assert categories["Waiting for development"] == "indeterminate" and categories["Closed"] == "done"
    comments = [c for i in issues(site, "project = SUP", "comment") for c in i["fields"]["comment"]["comments"]]
    assert len(comments) > 100 and all(at(c["created"]) < support.AS_OF for c in comments)


def test_the_same_site_every_time():
    first, second = support.build(), support.build()
    assert first == second


def test_the_default_site_is_as_before(client):
    assert client.get(f"{API}/issue/DEV-4").json()["fields"]["issuelinks"][0]["type"]["name"] == "Blocks"
    assert len(client.get(f"{API}/status").json()) == 3
