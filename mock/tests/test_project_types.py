"""A project of a service desk, where a comment can reach a customer (J-129), and links that cannot be made."""

import pytest

from conftest import API

DOC = {"type": "doc", "version": 1, "content": []}


@pytest.mark.assumption("J-129")
def test_a_project_can_become_a_service_desk(client, mock):
    def kind(key):
        return client.get(f"{API}/project/{key}").json()["projectTypeKey"]
    mock.post("/change", json={"project_type": "SUP", "type": "service_desk"}).raise_for_status()
    assert (kind("SUP"), kind("DEV")) == ("service_desk", "software")
    listed = client.get(f"{API}/project/search").json()["values"]
    assert {p["key"]: p["projectTypeKey"] for p in listed}["SUP"] == "service_desk"
    assert client.get(f"{API}/issue/SUP-2").json()["fields"]["project"]["projectTypeKey"] == "service_desk"
    internal = [{"key": "sd.public.comment", "value": {"internal": True}}]
    client.post(f"{API}/issue/SUP-2/comment", json={"body": DOC, "properties": internal}).raise_for_status()
    comments = client.get(f"{API}/issue/SUP-2/comment", params={"expand": "properties"}).json()["comments"]
    assert comments[-1]["properties"] == internal
    r = mock.post("/change", json={"project_type": "NOPE", "type": "service_desk"})
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["no project 'NOPE'"])
    mock.post("/reset")
    assert kind("SUP") == "software"


@pytest.mark.parametrize("ends,status,message", [
    ({"inwardIssue": {"key": "DEV-1"}}, 400, "Mock: a link needs an inwardIssue and an outwardIssue."),
    ({"inwardIssue": {"key": "DEV-1"}, "outwardIssue": {}}, 400, "Mock: a link needs an inwardIssue and an outwardIssue."),
    ({"inwardIssue": {"key": "DEV-1"}, "outwardIssue": {"key": "SUP-99999"}}, 404,
     "Issue does not exist or you do not have permission to see it.")])
def test_a_link_with_a_wrong_end(client, ends, status, message):
    before = client.get(f"{API}/issue/DEV-1").json()["fields"]
    r = client.post(f"{API}/issueLink", json={"type": {"name": "Blocks"}, **ends})
    assert (r.status_code, r.json()["errorMessages"]) == (status, [message])
    assert client.get(f"{API}/issue/DEV-1").json()["fields"] == before
