"""What the asker may do: GET /mypermissions."""

import httpx
import pytest

from conftest import API

ASKED = "ADMINISTER,ADMINISTER_PROJECTS,EDIT_ISSUES,DELETE_ISSUES"


def may(client, **params):
    r = client.get(f"{API}/mypermissions", params={"permissions": ASKED, **params})
    assert r.status_code == 200, r.text
    return {key: p["havePermission"] for key, p in r.json()["permissions"].items()}


@pytest.mark.assumption("J-143")
@pytest.mark.parametrize("params", [{}, {"projectKey": "SUP"}])
def test_the_administrator_administers_and_the_agent_does_not(client, agent, params):
    assert may(client, **params) == {"ADMINISTER": True, "ADMINISTER_PROJECTS": True, "EDIT_ISSUES": True, "DELETE_ISSUES": True}
    assert may(agent, **params) == {"ADMINISTER": False, "ADMINISTER_PROJECTS": False, "EDIT_ISSUES": True, "DELETE_ISSUES": False}


@pytest.mark.assumption("J-143")
def test_only_what_was_asked_comes_back(client):
    one = client.get(f"{API}/mypermissions", params={"projectKey": "DEV", "permissions": "ADMINISTER_PROJECTS"}).json()
    (key, permission), = one["permissions"].items()
    assert (key, permission["key"], permission["type"], permission["havePermission"]) == (
        "ADMINISTER_PROJECTS", "ADMINISTER_PROJECTS", "PROJECT", True)


@pytest.mark.assumption("J-143")
def test_nobody_may_do_anything(base_url):
    with httpx.Client(base_url=base_url, auth=("admin@example.com", "wrong")) as nobody:
        assert set(may(nobody).values()) == {False}


@pytest.mark.assumption("J-143")
@pytest.mark.parametrize("params,status,message", [
    ({}, 400, "Mock: the parameter 'permissions' is required."),
    ({"permissions": "ADMINISTER,FLY"}, 400, "Mock: unrecognized permission key 'FLY'."),
    ({"permissions": "ADMINISTER", "projectKey": "NOPE"}, 404, "No project could be found with key 'NOPE'.")])
def test_a_question_it_cannot_answer(client, params, status, message):
    r = client.get(f"{API}/mypermissions", params=params)
    assert (r.status_code, r.json()["errorMessages"]) == (status, [message])


@pytest.mark.assumption("J-143")
def test_a_hidden_project_is_not_found(agent):
    r = agent.get(f"{API}/mypermissions", params={"permissions": "EDIT_ISSUES", "projectKey": "HR"})
    assert r.status_code == 404
