"""Signing in through the proxy: requests leave only for Atlassian's two servers and the test site, the client sees
placeholders instead of tokens, and the limits of the test project hold for the new login too. Against the mock only."""

from __future__ import annotations

import json
import re
import subprocess
import sys
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

import httpx
import pytest

import oauth_probe
from conftest import ADMIN, AGENT, API
from guard import API_SERVER, APP, APP_SECRET, AUTH_SERVER, LABEL, MADE_UP, Forbidden, Guard, servers_of
from proxy import Proxy, main

ROOT = Path(__file__).resolve().parents[1]
REAL_APP = ("mock-app", "mock-app-secret")
CALLBACK = "http://localhost:65000/"
SCOPES = "read:jira-work read:jira-user write:jira-work offline_access"
CLOUD, OTHER_CLOUD = "11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"
GATEWAY = f"/ex/jira/{CLOUD}"
SITE = "https://site.example.com"


@pytest.fixture
def lines():
    return []


@pytest.fixture
def proxy(base_url, lines):
    p = Proxy(base_url, *ADMIN, "SUP", log=lines.append, app=REAL_APP)
    p.start()
    yield p
    p.close()


@pytest.fixture
def web(proxy):
    with httpx.Client(base_url=proxy.url, timeout=30.0) as c:
        yield c


def asking(**changes):
    params = {"audience": "api.atlassian.com", "client_id": APP, "scope": SCOPES, "redirect_uri": CALLBACK, "state": "st-1",
              "response_type": "code", "prompt": "consent"} | changes
    return {k: v for k, v in params.items() if v is not None}


def token(web, **members):
    return web.post("/oauth/token", json={"client_id": APP, "client_secret": APP_SECRET} | members)


def code_of(web, **changes):
    to_atlassian = web.get("/authorize", params=asking(**changes))
    assert to_atlassian.status_code == 302, to_atlassian.text
    back = httpx.get(to_atlassian.headers["location"])
    return parse_qs(urlsplit(back.headers["location"]).query)["code"][0]


def login(web, **changes):
    r = token(web, grant_type="authorization_code", code=code_of(web, **changes), redirect_uri=CALLBACK)
    assert r.status_code == 200, r.text
    return r.json()


def bearer(tokens):
    return {"Authorization": f"Bearer {tokens['access_token']}"}


def issue(proxy, **more):
    return {"fields": {"project": {"key": "SUP"}, "issuetype": {"name": "Task"}, "summary": "made by the run",
                       "labels": [LABEL, proxy.run_label]} | more}


# ------------------------------------------------------------------ where a request may go
def exits():
    return Guard("DUCK", "run-1", site=SITE, cloud_id=CLOUD, hidden={"real-token"})


@pytest.mark.parametrize("url, authorization", [
    (f"{SITE}{API}/myself", "Basic x"),
    (f"{SITE}/_edge/tenant_info", None),
    (f"{AUTH_SERVER}/oauth/token", None),
    (f"{API_SERVER}/oauth/token/accessible-resources", "Bearer real-token"),
    (f"{API_SERVER}{GATEWAY}{API}/myself", "Bearer real-token"),
])
def test_what_may_leave(url, authorization):
    exits().check_exit(url, authorization)


@pytest.mark.parametrize("url, authorization", [
    ("https://auth.atlassian.com.example.com/oauth/token", None),
    ("http://auth.atlassian.com/oauth/token", None),
    ("https://auth.atlassian.com/oauth/revoke", None),
    ("https://auth.atlassian.com@example.com/oauth/token", None),
    (f"{AUTH_SERVER}/oauth/token", "Basic x"),
    (f"{API_SERVER}{GATEWAY}{API}/myself", "Basic x"),  # the API token of the test user goes to the site alone
    (f"{API_SERVER}/oauth/token/accessible-resources", "Basic x"),
    (f"{API_SERVER}/ex/jira/{OTHER_CLOUD}{API}/myself", "Bearer real-token"),
    (f"{API_SERVER}{GATEWAY}0{API}/myself", "Bearer real-token"),
    (f"{API_SERVER}{GATEWAY}/wiki/rest", "Bearer real-token"),
    (f"{API_SERVER}/me", "Bearer real-token"),
    (f"{SITE}{API}/myself", "Bearer real-token"),
    (f"{SITE}/admin", "Basic x"),
    (f"https://example.com{API}/myself", "Basic x"),
])
def test_what_may_not_leave(url, authorization):
    with pytest.raises(Forbidden):
        exits().check_exit(url, authorization)


def test_only_a_site_on_this_computer_is_its_own_login_server():
    assert servers_of(SITE) == (AUTH_SERVER, API_SERVER)
    assert servers_of("http://127.0.0.1:8080") == ("http://127.0.0.1:8080",) * 2
    assert servers_of("https://localhost.example.com") == (AUTH_SERVER, API_SERVER)


# ------------------------------------------------------------------ the sign-in
def test_the_client_never_sees_a_token_or_the_app(proxy, web, mock, lines):
    first = web.get("/authorize", params=asking())
    assert parse_qs(urlsplit(first.headers["location"]).query)["client_id"] == [REAL_APP[0]]  # the browser needs it
    tokens = login(web)
    assert re.fullmatch(r"story-access-\d+", tokens["access_token"]) and re.fullmatch(r"story-refresh-\d+", tokens["refresh_token"])
    again = token(web, grant_type="refresh_token", refresh_token=tokens["refresh_token"]).json()
    assert again["refresh_token"] != tokens["refresh_token"] and again["expires_in"] == 3600
    r = web.get(f"{GATEWAY}{API}/myself", headers=bearer(again))
    assert r.status_code == 200
    seen = json.dumps([tokens, again, r.json(), lines])
    assert not re.search(r"mock-(access|refresh|code|app)", seen) and CLOUD not in json.dumps(lines)


@pytest.mark.parametrize("change", [
    {"client_id": REAL_APP[0]}, {"scope": "manage:jira-configuration"}, {"scope": f"{SCOPES} delete:issue:jira"},
    {"redirect_uri": "https://example.com/"}, {"redirect_uri": "http://localhost.example.com:65000/"},
    {"redirect_uri": "http://localhost:65000@example.com/"}, {"audience": "example.com"}, {"prompt": None}, {"extra": "1"},
])
def test_an_authorize_request_that_is_refused(web, change):
    r = web.get("/authorize", params=asking(**change))
    assert r.status_code == 403 and "location" not in r.headers


@pytest.mark.parametrize("change", [
    {"client_secret": REAL_APP[1]}, {"client_id": REAL_APP[0]}, {"grant_type": "client_credentials"},
    {"grant_type": "password"}, {"refresh_token": "a real one"}, {"audience": "x"},
])
def test_a_token_request_that_is_refused(web, mock, change):
    mock.delete("/requests")
    sent = {"grant_type": "refresh_token", "refresh_token": MADE_UP} | change
    assert token(web, **sent).status_code == 403 and mock.get("/requests").json() == []


def test_the_answer_to_a_made_up_token_is_atlassians(web):
    r = token(web, grant_type="refresh_token", refresh_token=MADE_UP)
    assert (r.status_code, r.json()["error"]) == (403, "unauthorized_client")
    assert web.get(f"{GATEWAY}{API}/myself", headers={"Authorization": f"Bearer {MADE_UP}"}).status_code == 401


def test_only_the_test_site_is_listed(proxy, web, mock):
    mock.post("/config", json={"consent": {"sites": ["one", "two"]}})
    r = web.get("/oauth/token/accessible-resources", headers=bearer(login(web)))
    assert [(s["id"], s["url"]) for s in r.json()] == [(CLOUD, proxy.url)] and set(r.json()[0]) == {"id", "url", "name", "scopes"}
    assert r.json()[0]["name"] == "test site"


def test_without_an_app_nobody_signs_in(base_url, mock):
    p = Proxy(base_url, *ADMIN, "SUP", log=lambda _: None)
    p.start()
    mock.delete("/requests")
    try:
        assert "JIRA_STORY_CLIENT_ID" not in p.env()
        for method, path in (("GET", "/authorize"), ("POST", "/oauth/token"), ("GET", "/oauth/token/accessible-resources"),
                             ("GET", "/_edge/tenant_info"), ("GET", f"{GATEWAY}{API}/myself")):
            r = httpx.request(method, p.url + path, content=b"{}" if method == "POST" else None)
            assert r.status_code == 403, path
        assert mock.get("/requests").json() == []
    finally:
        p.close()


# ------------------------------------------------------------------ the limits hold for this login
def test_the_rules_of_the_project_hold_behind_the_gateway(proxy, web, mock):
    me = bearer(login(web))
    made = web.post(f"{GATEWAY}{API}/issue", json=issue(proxy), headers=me)
    assert made.status_code == 201
    shown = web.get(f"{GATEWAY}{API}/issue/{made.json()['id']}", headers=me)
    assert shown.status_code == 200 and urlsplit(proxy.url).netloc in shown.text and str(urlsplit(proxy.site).port) not in shown.text
    mock.delete("/requests")
    for method, path, body in (
            ("POST", f"{API}/issue", issue(proxy, project={"key": "HR"})),
            ("POST", f"{API}/issue", issue(proxy, labels=[])),
            ("PUT", f"{API}/issue/SUP-1?notifyUsers=false", {"fields": {"summary": "x"}}),
            ("DELETE", f"{API}/issue/SUP-1", None),
            ("POST", f"{API}/search/jql", {"jql": "project = HR"}),
            ("GET", f"{API}/issue/HR-1", None)):
        r = web.request(method, GATEWAY + path, json=body, headers=me) if body else web.request(method, GATEWAY + path, headers=me)
        assert r.status_code == 403, f"{method} {path}"
    assert web.get(f"/ex/jira/{OTHER_CLOUD}{API}/myself", headers=me).status_code == 403
    assert web.get(f"{GATEWAY}/%2e%2e/{OTHER_CLOUD}{API}/myself", headers=me).status_code == 403
    assert mock.get("/requests").json() == []
    assert web.delete(f"{GATEWAY}{API}/issue/{made.json()['id']}", headers=me).status_code == 204


def test_no_other_login_goes_through_the_gateway(web, mock):
    mock.delete("/requests")
    for auth in ({"Authorization": "Bearer mock-service-token"}, {"Authorization": "Basic YTpi"}):
        assert web.get(f"{GATEWAY}{API}/myself", headers=auth).status_code == 403
    assert mock.get("/requests").json() == []


def test_a_login_of_another_person_vouches_for_nothing(proxy, web, mock):
    """As for any login that is not the proxy's own: what the proxy cannot see, it does not pass on."""
    mine = login(web)
    mock.post("/config", json={"consent": {"as": AGENT[0]}})
    other = login(web)
    web.post(f"{GATEWAY}{API}/search/jql", json={"jql": "project = SUP AND key = SUP-2", "fields": ["summary"]}, headers=bearer(mine))
    for tokens, status in ((mine, 200), (other, 403)):
        mock.post("/faults", json=[{"path": f"{API}/issue/bulkfetch", "set": {"issues": []}}])
        assert web.get(f"{GATEWAY}{API}/issue/SUP-2/comment", headers=bearer(tokens)).status_code == status


# ------------------------------------------------------------------ the probe
def browser(mock_url, says):
    """Follows the addresses as a browser of a user who agrees."""
    def go(address):
        with httpx.Client(follow_redirects=False, timeout=30.0, headers={"X-Mock-Strict": "false"}) as c:
            to_atlassian = c.get(address)
            back = c.get(to_atlassian.headers["location"])
            says.append(back.headers["location"])
            c.get(back.headers["location"])
    return go


def test_the_probe_answers_its_questions_and_shows_no_secret(proxy, base_url, mock):
    said, callbacks = [], []
    probe = oauth_probe.Probe(proxy, said.append, browser(base_url, callbacks), port=65000)
    probe.run()
    text = "\n".join(said)
    for question in ("a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "m"):
        assert f"M-14{question}" in text, text
    assert "not answered" not in text, text
    assert "M-14d both refreshes with one token: 200, 200; both new refresh tokens work: yes, yes" in text
    assert "M-14e the older access token after a refresh: 200" in text
    assert "GET /rest/agile/1.0/board: 401 with the classic scopes, 200 with the granular ones" in text
    secret = [*REAL_APP, ADMIN[0], ADMIN[1], CLOUD, base_url, proxy.url, proxy.run_label, "Mara", "712020",
              *(parse_qs(urlsplit(c).query)["code"][0] for c in callbacks)]
    assert [s for s in secret if s in text] == [] and not re.search(r"story-(access|refresh)|mock-", text)


def test_the_probe_goes_on_after_a_question_without_an_answer(proxy, base_url, mock):
    said = []
    mock.post("/config", json={"oauth": {"refresh_ends_access": True, "second_consent_ends_first": True}})
    oauth_probe.Probe(proxy, said.append, browser(base_url, []), port=65000).run()
    text = "\n".join(said)
    assert "M-14e the older access token after a refresh: 401" in text and "M-14m" in text


def test_the_probe_needs_an_app(capsys, base_url, monkeypatch):
    monkeypatch.setattr(oauth_probe, "site_credentials", lambda: {"URL": base_url, "EMAIL": ADMIN[0], "API_TOKEN": ADMIN[1],
                                                                  "PROJECT": "SUP", "CLIENT_ID": "", "CLIENT_SECRET": ""})
    with pytest.raises(SystemExit) as e:
        oauth_probe.main([])
    assert str(e.value) == "not set: JIRA_TEST_CLIENT_ID, JIRA_TEST_CLIENT_SECRET"


def test_the_probe_runs_as_a_program():
    r = subprocess.run([sys.executable, "contract/oauth_probe.py", "--help"], cwd=ROOT, capture_output=True, text=True, timeout=30)
    assert (r.returncode, r.stderr) == (0, "") and "--long" in r.stdout


def test_a_command_gets_the_placeholders_of_the_app(base_url, capfd):
    code = "import os; print(os.environ['JIRA_STORY_CLIENT_ID'], os.environ['JIRA_STORY_CLIENT_SECRET'], 'JIRA_TEST_CLIENT_ID' in os.environ)"
    assert main(["--no-seed", "--", sys.executable, "-c", code],
                credentials={"URL": base_url, "EMAIL": ADMIN[0], "API_TOKEN": ADMIN[1], "PROJECT": "SUP",
                             "CLIENT_ID": REAL_APP[0], "CLIENT_SECRET": REAL_APP[1]}) == 0
    assert capfd.readouterr().out.split() == [APP, APP_SECRET, "False"]
