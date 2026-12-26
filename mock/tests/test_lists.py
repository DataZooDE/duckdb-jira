"""More boards, projects and people than the seed has: what the list tables page through."""

import pytest

from conftest import API

AGILE = "/rest/agile/1.0"


def change(mock, *changes):
    mock.post("/change", json=list(changes)).raise_for_status()


def sprints_of(client, board):
    r = client.get(f"{AGILE}/board/{board}/sprint")
    return r.status_code, r.json().get("values", r.json().get("errorMessages"))


@pytest.mark.assumption("J-41")  # a team-managed board with and without sprints: not measured (M-20)
def test_a_team_managed_board_with_and_without_sprints(client, mock):
    change(mock, {"add_board": "DEV", "type": "simple", "sprints": ["Cycle 1"], "shows": [1]}, {"add_board": "SUP", "type": "simple"})
    boards = client.get(f"{AGILE}/board").json()["values"]
    assert [b["type"] for b in boards] == ["scrum", "kanban", "simple", "simple"]
    with_sprints, without = [b["id"] for b in boards][2:]
    status, values = sprints_of(client, with_sprints)
    # the sprint of the other board is shown too, and says where it comes from
    assert status == 200 and [(s["id"], s["originBoardId"]) for s in values] == [(1, 1), (4, with_sprints)]
    assert sprints_of(client, without) == (400, ["The board does not support sprints"])
    assert [s["id"] for s in sprints_of(client, 1)[1]] == [1, 2, 3]


def pages(client, path, **params):
    start = 0
    while True:
        r = client.get(path, params={**params, "startAt": start})
        assert r.status_code == 200, r.text
        values = r.json() if isinstance(r.json(), list) else r.json()["values"]
        if not values:
            return
        yield values
        start += len(values)


def test_more_projects_and_users_than_one_page(client, mock):
    change(mock, {"add_projects": 120}, {"add_users": 120})
    found = list(pages(client, f"{API}/project/search"))
    keys = [p["key"] for page in found for p in page]
    assert (len(found), len(keys), len(set(keys))) == (3, 123, 123)
    found = list(pages(client, f"{API}/users/search"))
    ids = [u["accountId"] for page in found for u in page]
    assert (len(found), len(ids), len(set(ids))) == (3, 127, 127)
    r = client.post(f"{API}/jql/parse", json={"queries": ["project = P120"]}).json()
    assert "errors" not in r["queries"][0]


def test_two_users_can_show_the_same_name(client, mock):
    change(mock, {"add_users": ["Sam Doe", "Sam Doe"]})
    ids = [u["accountId"] for page in pages(client, f"{API}/users/search") for u in page if u["displayName"] == "Sam Doe"]
    assert len(set(ids)) == 2


def test_a_project_that_appears_between_two_pages_shifts_the_rest(client, mock):
    """A row can then be on two pages."""
    mock.post("/faults", json=[{"path": f"{API}/project/search", "skip": 1, "do": {"add_projects": ["AAA"]}}])
    first, second = list(pages(client, f"{API}/project/search", maxResults=2))[:2]
    assert [p["key"] for p in first + second] == ["DEV", "HR", "HR", "SUP"]


@pytest.mark.assumption("J-42")  # 403 by the OpenAPI document, its text invented; not measured (M-17)
def test_users_without_the_right_to_browse_them(client, mock):
    mock.post("/config", json={"browse_users": False}).raise_for_status()
    r = client.get(f"{API}/users/search")
    assert (r.status_code, r.json()["errorMessages"]) == (403, ["Mock: you may not browse users and groups."])
    assert client.get(f"{API}/myself").status_code == 200


@pytest.mark.assumption("J-42")  # measured: 0 is the default size, a start before 0 is refused
def test_odd_pages_of_users(client):
    every = client.get(f"{API}/users/search").json()
    assert client.get(f"{API}/users/search", params={"maxResults": 0}).json() == every
    assert client.get(f"{API}/users/search", params={"startAt": -1}).status_code == 400


def test_a_short_page_is_not_the_last(client, mock):
    mock.post("/config", json={"max_list_page": 2}).raise_for_status()
    found = list(pages(client, f"{API}/users/search", maxResults=100))
    assert [len(page) for page in found] == [2, 2, 2, 1]
    r = client.get(f"{API}/project/search", params={"maxResults": 100}).json()
    assert (r["maxResults"], len(r["values"]), r["isLast"]) == (2, 2, False)


@pytest.mark.assumption("J-51")  # the OpenAPI document; not checked on a site
def test_the_lead_of_a_project_comes_only_if_asked(client):
    plain = client.get(f"{API}/project/search").json()["values"]
    assert not any("lead" in p for p in plain)
    asked = client.get(f"{API}/project/search", params={"expand": "lead"}).json()["values"]
    assert [p["lead"]["displayName"] for p in asked] == ["Mara Lindqvist"] * 3
    r = client.get(f"{API}/project/search", params={"expand": "leed"})
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["mock strict mode: unknown expand 'leed'"])


@pytest.mark.assumption("J-59")  # assumed, not checked on a site: without status only live projects are listed
def test_projects_by_id(client):
    r = client.get(f"{API}/project/search", params={"id": "10001"})
    assert [p["key"] for p in r.json()["values"]] == ["SUP"]


def test_archived_projects_come_only_if_asked(client, mock):
    plain = client.get(f"{API}/project/search").json()["values"]
    assert [p["key"] for p in plain] == ["DEV", "HR", "SUP"] and not any("archived" in p for p in plain)
    both = client.get(f"{API}/project/search", params={"status": ["live", "archived"]}).json()["values"]
    assert [(p["key"], p.get("archived", False)) for p in both] == [("DEV", False), ("HR", False), ("OLD", True), ("SUP", False)]
    r = client.get(f"{API}/project/search", params={"status": "gone"})
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["mock strict mode: unknown status 'gone'"])


def test_an_app_is_a_user_too(client):
    users = client.get(f"{API}/users/search").json()
    assert [u["accountType"] for u in users] == ["atlassian"] * 6 + ["app"]


def test_a_project_can_be_removed(client, mock):
    change(mock, {"delete_project": "OLD"})
    r = client.get(f"{API}/project/search", params={"status": ["live", "archived"]}).json()
    assert [p["key"] for p in r["values"]] == ["DEV", "HR", "SUP"]


@pytest.mark.assumption("J-64")  # the OpenAPI document; not checked on a site
def test_the_statuses_of_a_team_managed_project_name_their_project(client, mock):
    change(mock, {"add_status": "In Progress", "category": "indeterminate", "project": "SUP", "description": "Being worked on"},
           {"add_status": "In Progress", "category": "indeterminate", "project": "DEV"})
    found = client.get(f"{API}/status").json()
    # the shared ones of the seed have neither member
    assert [s["name"] for s in found if "scope" not in s and "description" not in s] == ["To Do", "In Progress", "Done"]
    sup, dev = found[3:]
    assert sup["scope"] == {"type": "PROJECT", "project": {"id": "10001"}} and dev["scope"]["project"]["id"] == "10000"
    assert sup["name"] == dev["name"] == "In Progress" and sup["id"] != dev["id"]
    assert sup["description"] == "Being worked on" and "description" not in dev


@pytest.mark.assumption("J-64")  # that hidden ones are left out is not checked
def test_statuses_of_projects_that_the_login_cannot_see_are_left_out(client, agent, mock):
    change(mock, {"add_status": "Waiting", "project": "HR"}, {"add_status": "Triage", "project": "SUP"})
    assert [s["name"] for s in client.get(f"{API}/status").json()][3:] == ["Waiting", "Triage"]
    assert [s["name"] for s in agent.get(f"{API}/status").json()][3:] == ["Triage"]


@pytest.mark.assumption("J-64")
def test_the_statuses_of_one_project_by_issue_type(client, agent, mock):
    change(mock, {"add_status": "Triage", "project": "SUP"})
    # measured: a team-managed project uses statuses without a scope besides its own
    shared = ["To Do", "In Progress", "Done"]
    assert [client.get(f"{API}/project/{k}").json()["style"] for k in ("DEV", "SUP")] == ["classic", "next-gen"]
    for key, names in (("DEV", shared), ("SUP", shared + ["Triage"])):
        types = client.get(f"{API}/project/{key}/statuses").json()
        assert [t["name"] for t in types] == ["Task", "Bug", "Story", "Epic", "Sub-task"]
        assert all([s["name"] for s in t["statuses"]] == names for t in types)
    assert agent.get(f"{API}/project/HR/statuses").status_code == 404


def test_a_status_cannot_be_added_to_a_project_that_is_not_there(mock):
    r = mock.post("/change", json={"add_status": "Triage", "project": "NONE"})
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["no project 'NONE'"])


def test_a_project_can_be_renamed(client, mock):
    change(mock, {"rename_project": "SUP", "to": "KUN"})
    r = client.get(f"{API}/project/search").json()
    assert [(p["id"], p["key"]) for p in r["values"]] == [("10000", "DEV"), ("10002", "HR"), ("10001", "KUN")]
