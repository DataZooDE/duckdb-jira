"""A project open to everybody: a write with a wrong token, or none, is made all the same (J-149)."""

import httpx
import pytest

from conftest import ADMIN, API


@pytest.fixture
def open_sup(mock):
    mock.post("/config", json={"open_projects": ["SUP"]}).raise_for_status()


@pytest.mark.assumption("J-149")
@pytest.mark.parametrize("auth,failed", [(None, False), ((ADMIN[0], "wrong"), True)])
def test_a_write_from_nobody_is_made(base_url, client, mock, open_sup, auth, failed):
    one = {"fields": {"project": {"key": "SUP"}, "issuetype": {"name": "Task"}, "summary": "from nobody"}}
    with httpx.Client(base_url=base_url, auth=auth) as nobody:
        made = nobody.post(f"{API}/issue", json=one)
        assert made.status_code == 201, made.text
        url = f"{API}/issue/{made.json()['key']}"
        answers = [made, nobody.put(url, json={"fields": {"summary": "changed"}}),
                   nobody.post(f"{url}/transitions", json={"transition": {"id": "31"}}),
                   nobody.post(f"{url}/comment", json={"body": {"type": "doc", "version": 1, "content": []}})]
        assert [r.status_code for r in answers] == [201, 204, 204, 201]
        for r in answers:
            assert "X-AACCOUNTID" not in r.headers
            assert (r.headers.get("X-Seraph-LoginReason") == "AUTHENTICATED_FAILED") == failed
        assert nobody.delete(url).status_code == 403
        assert nobody.put(f"{API}/issue/DEV-1", json={"fields": {"summary": "no"}}).status_code == 404
        assert nobody.get(f"{API}/myself").status_code == 401
    f = client.get(url).json()["fields"]
    assert (f["summary"], f["status"]["name"], f["creator"], f["reporter"]) == ("changed", "Done", None, None)
    assert f["comment"]["comments"][0]["author"] is None


@pytest.mark.assumption("J-149")
def test_only_the_named_projects_are_open(base_url, mock):
    r = httpx.put(f"{base_url}{API}/issue/SUP-2", json={"fields": {"summary": "no"}})
    assert r.status_code == 404
