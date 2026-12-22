"""Logins, rights, and everything that describes the site."""

import httpx
import pytest

from conftest import ADMIN, API


def test_basic_and_bearer(base_url):
    r = httpx.get(f"{base_url}{API}/myself", auth=ADMIN)
    assert r.status_code == 200
    assert (r.json()["displayName"], r.json()["timeZone"]) == ("Mara Lindqvist", "Europe/Berlin")
    r = httpx.get(f"{base_url}{API}/myself", headers={"Authorization": "Bearer mock-oauth-token"})
    assert r.status_code == 200


@pytest.mark.assumption("J-13")
def test_a_wrong_token_is_an_anonymous_user(base_url):
    """Observed: reads that anonymous users may do succeed and are empty; only a header tells."""
    bad = {"auth": (ADMIN[0], "wrong")}
    r = httpx.get(f"{base_url}{API}/myself", **bad)
    assert (r.status_code, r.text) == (401, "Client must be authenticated to access this resource.")
    assert r.headers["X-Seraph-LoginReason"] == "AUTHENTICATED_FAILED"


@pytest.mark.assumption("J-13")
def test_a_wrong_bearer_token_is_403(base_url):
    r = httpx.get(f"{base_url}{API}/myself", headers={"Authorization": "Bearer wrong"})
    assert (r.status_code, r.json()) == (403, {"error": "Failed to parse Connect Session Auth Token"})


def test_projects_with_paging(client):
    r = client.get(f"{API}/project/search", params={"maxResults": 2}).json()
    assert (r["total"], r["isLast"], [p["key"] for p in r["values"]]) == (3, False, ["DEV", "HR"])
    r = client.get(f"{API}/project/search", params={"maxResults": 2, "startAt": 2}).json()
    assert (r["isLast"], [p["key"] for p in r["values"]]) == (True, ["SUP"])
    p = client.get(f"{API}/project/SUP").json()
    assert p["name"] == "Kundendienst & Support"
    assert {"Task", "Bug", "Story", "Epic", "Sub-task"} == {t["name"] for t in p["issueTypes"]}


@pytest.mark.assumption("J-27")
def test_a_hidden_project_does_not_exist_for_the_user(agent):
    assert [p["key"] for p in agent.get(f"{API}/project/search").json()["values"]] == ["DEV", "SUP"]
    r = agent.get(f"{API}/project/HR/versions")
    assert r.status_code == 404
    assert r.json()["errorMessages"] == ["No project could be found with key 'HR'."]


def test_versions_and_components(client):
    versions = client.get(f"{API}/project/DEV/versions").json()
    assert [v["name"] for v in versions] == ["2.0", "2.1", "3.0 Größe"]
    assert versions[0]["released"] is True and versions[0]["releaseDate"] == "2026-02-27"
    assert "releaseDate" not in versions[2]  # an empty value is left out
    page = client.get(f"{API}/project/DEV/version", params={"maxResults": 2}).json()
    assert (page["total"], len(page["values"]), page["isLast"]) == (3, 2, False)
    components = client.get(f"{API}/project/DEV/components").json()
    assert [c["name"] for c in components] == ["API", "Firmware", "Web-Oberfläche"]


def test_users(client):
    users = client.get(f"{API}/users/search").json()
    assert {"Mara Lindqvist", "Jürgen Weiß", "Zoë 🚀 Ngata"} <= {u["displayName"] for u in users}
    assert any(not u["active"] for u in users)
    hidden = next(u for u in users if u["displayName"] == "Jürgen Weiß")
    assert "emailAddress" not in hidden  # the profile hides it


@pytest.mark.assumption("J-14")
def test_fields(client):
    fields = {f["id"]: f for f in client.get(f"{API}/field").json()}
    assert "schema" not in fields["parent"] and "schema" not in fields["issuekey"]
    assert fields["customfield_10016"]["schema"]["type"] == "number"
    assert fields["customfield_10020"]["schema"]["custom"] == "com.pyxis.greenhopper.jira:gh-sprint"
    severity = [f["id"] for f in fields.values() if f["name"] == "Severity"]
    assert severity == ["customfield_10035", "customfield_10036"]
    assert fields["customfield_10038"]["name"] == "Kühlmittel-Typ"


@pytest.mark.assumption("J-15")
def test_boards_and_sprints(client):
    boards = client.get("/rest/agile/1.0/board").json()
    assert (boards["total"], boards["isLast"]) == (2, True)
    scrum = next(b for b in boards["values"] if b["type"] == "scrum")
    assert scrum["location"]["projectKey"] == "DEV"
    sprints = client.get(f"/rest/agile/1.0/board/{scrum['id']}/sprint").json()["values"]
    assert [s["state"] for s in sprints] == ["closed", "active", "future"]
    assert "startDate" not in sprints[2]
    assert client.get("/rest/agile/1.0/board", params={"projectKeyOrId": "SUP"}).json()["total"] == 1
    kanban = next(b for b in boards["values"] if b["type"] == "kanban")
    r = client.get(f"/rest/agile/1.0/board/{kanban['id']}/sprint")
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["The board does not support sprints"])


def test_unknown_paths_and_parameters(client):
    r = client.get(f"{API}/nonsense")
    assert r.status_code == 404 and "errorMessages" in r.json()
    r = client.get(f"{API}/project/search", params={"pageSize": 5})
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["mock strict mode: unknown parameter 'pageSize'"])
    assert client.get(f"{API}/project/search", params={"pageSize": 5}, headers={"X-Mock-Strict": "false"}).status_code == 200


def test_request_log_and_reset(client, mock):
    client.get(f"{API}/serverInfo")
    log = mock.get("/requests").json()
    assert [(e["method"], e["path"], e["status"], e["user"]) for e in log] == [
        ("GET", f"{API}/serverInfo", 200, "admin@example.com")]
    assert "Authorization" not in str(log)
    mock.delete("/requests")
    assert mock.get("/requests").json() == []
