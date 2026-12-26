"""Signing in as a user: the mock's authorize and token addresses, the gateway and their controls (J-170 to J-186)."""

from __future__ import annotations

import hashlib
import json
from urllib.parse import parse_qs, urlsplit

import httpx
import pytest

from conftest import ADMIN, AGENT, API

REDIRECT = "http://localhost:65000/"
SCOPES = "read:jira-work read:jira-user write:jira-work"
ONE, TWO = "11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"
AGENT_NAME, ADMIN_NAME = AGENT[0], ADMIN[0]
ADMIN_ID, AGENT_ID = "712020:a0000001", "712020:a0000002"
SERVICE_ID = "712020:b0000001"
SEARCH = {"jql": "project = SUP ORDER BY key", "fields": ["summary"]}
SCOPE_TEXT = {"code": 401, "message": "Unauthorized; scope does not match"}


@pytest.fixture
def web(base_url):
    """A client without a login: the browser, the token endpoint and the gateway."""
    with httpx.Client(base_url=base_url, timeout=30.0) as c:
        yield c


def port_of(base_url: str) -> int:
    return urlsplit(base_url).port


def configure(mock, **settings):
    r = mock.post("/config", json={"oauth": settings})
    assert r.status_code == 200, r.text


def later(mock, seconds: float):
    """The mock's clock goes on."""
    assert mock.post("/config", json={"clock_offset": seconds}).status_code == 200


def asking(**changes) -> dict[str, str]:
    params = {"audience": "api.atlassian.com", "client_id": "mock-app", "scope": f"{SCOPES} offline_access",
              "redirect_uri": REDIRECT, "state": "st-1", "response_type": "code", "prompt": "consent"} | changes
    return {k: v for k, v in params.items() if v is not None}


def answered(r: httpx.Response) -> dict[str, str]:
    assert r.status_code == 302, f"{r.status_code} {r.text}"
    assert r.headers["location"].startswith(REDIRECT + "?")
    return {k: v[0] for k, v in parse_qs(urlsplit(r.headers["location"]).query).items()}


def code_of(web, **changes) -> str:
    return answered(web.get("/authorize", params=asking(**changes)))["code"]


def token(web, **members) -> httpx.Response:
    return web.post("/oauth/token", json={"client_id": "mock-app", "client_secret": "mock-app-secret"} | members)


def exchange(web, code: str, **more) -> httpx.Response:
    return token(web, **{"grant_type": "authorization_code", "code": code, "redirect_uri": REDIRECT} | more)


def refresh(web, refresh_token: str) -> httpx.Response:
    return token(web, grant_type="refresh_token", refresh_token=refresh_token)


def login(mock, who: str = ADMIN_NAME, sites=("one",), scope: str = SCOPES) -> dict:
    r = mock.post("/oauth/login", json={"as": who, "sites": list(sites), "scope": scope})
    assert r.status_code == 200, r.text
    return r.json()


def bearer(access_token: str) -> dict[str, str]:
    return {"Authorization": f"Bearer {access_token}"}


def through(web, access_token: str, method: str, path: str, cloud: str = ONE, **kw) -> httpx.Response:
    return web.request(method, f"/ex/jira/{cloud}{path}", headers=bearer(access_token), **kw)


def myself(web, access_token: str, cloud: str = ONE) -> httpx.Response:
    return through(web, access_token, "GET", f"{API}/myself", cloud)


def resources(web, access_token: str) -> httpx.Response:
    return web.get("/oauth/token/accessible-resources", headers=bearer(access_token))


# ------------------------------------------------------------------ J-170, J-171: authorize
@pytest.mark.assumption("J-170")
def test_authorize_redirects_with_code_and_state(web):
    back = answered(web.get("/authorize", params=asking()))
    assert back["state"] == "st-1" and back["code"]


@pytest.mark.assumption("J-170")
@pytest.mark.parametrize("name", ["audience", "client_id", "scope", "redirect_uri", "state", "response_type", "prompt"])
def test_authorize_requires_every_parameter(web, name):
    r = web.get("/authorize", params=asking(**{name: None}))
    assert r.status_code == 400 and name in r.text


@pytest.mark.assumption("J-170")
@pytest.mark.parametrize("changes", [{"audience": "x"}, {"client_id": "x"}, {"response_type": "token"}, {"prompt": "none"}])
def test_authorize_refuses_a_wrong_value(web, changes):
    assert web.get("/authorize", params=asking(**changes)).status_code == 400


@pytest.mark.assumption("J-170")
def test_authorize_is_strict_about_parameters(web):
    r = web.get("/authorize", params=asking(code_challenge="abc"))
    assert r.status_code == 400 and "code_challenge" in r.text
    assert web.get("/authorize", params=asking(code_challenge="abc"), headers={"X-Mock-Strict": "false"}).status_code == 302


@pytest.mark.assumption("J-170")
def test_a_scope_that_the_app_does_not_have_is_refused(web, mock):
    configure(mock, app_scopes=["read:jira-work", "read:jira-user"])
    back = answered(web.get("/authorize", params=asking()))
    assert back["error"] == "invalid_scope" and back["state"] == "st-1" and "code" not in back


@pytest.mark.assumption("J-170")
def test_the_user_can_say_no_once(web, mock):
    assert mock.post("/config", json={"consent": {"deny": True}}).status_code == 200
    back = answered(web.get("/authorize", params=asking()))
    assert back["error"] == "access_denied" and back["error_description"] and back["state"] == "st-1" and "code" not in back
    assert "code" in answered(web.get("/authorize", params=asking()))


@pytest.mark.assumption("J-170")
def test_the_consent_control_says_who_answers_the_next_authorize(web, mock):
    assert mock.post("/config", json={"consent": {"as": AGENT_NAME, "sites": ["two"]}}).status_code == 200
    tokens = exchange(web, code_of(web)).json()
    assert [r["id"] for r in resources(web, tokens["access_token"]).json()] == [TWO]
    assert myself(web, tokens["access_token"], TWO).json()["accountId"] == AGENT_ID
    again = exchange(web, code_of(web)).json()
    assert myself(web, again["access_token"]).json()["accountId"] == ADMIN_ID


@pytest.mark.parametrize("body", [{"consent": {"as": "nobody"}}, {"consent": {"sites": ["three"]}}, {"consent": {"who": 1}},
                                  {"oauth": {"ttl": 1}}, {"oauth": {"missing_token": "xml"}}])
def test_a_control_that_the_mock_does_not_know_is_refused(mock, body):
    assert mock.post("/config", json=body).status_code == 400


@pytest.mark.assumption("J-171")
@pytest.mark.parametrize("uri", ["https://evil.example.com/", "http://localhost/", "http://localhost:65000/other",
                                 "https://localhost:65000/", "http://localhost.evil.example.com:65000/"])
def test_redirect_uri_must_be_the_apps_callback(web, uri):
    r = web.get("/authorize", params=asking(redirect_uri=uri))
    assert r.status_code == 400 and "location" not in r.headers


@pytest.mark.assumption("J-171")
def test_the_code_is_exchanged_with_the_same_redirect_uri(web):
    r = exchange(web, code_of(web), redirect_uri="http://localhost:65001/")
    assert r.status_code == 403 and r.json()["error"] == "invalid_grant"
    assert exchange(web, code_of(web)).status_code == 200


# ------------------------------------------------------------------ J-172, J-173: the token address
@pytest.mark.assumption("J-172")
def test_the_token_answer(web):
    r = exchange(web, code_of(web))
    assert r.status_code == 200, r.text
    out = r.json()
    assert out["access_token"] and out["refresh_token"] and out["expires_in"] == 3600 and out["token_type"] == "Bearer"
    assert set(out["scope"].split()) == set(SCOPES.split()) | {"offline_access"}


@pytest.mark.assumption("J-172")
def test_without_offline_access_there_is_no_refresh_token(web):
    out = exchange(web, code_of(web, scope=SCOPES)).json()
    assert out["access_token"] and "refresh_token" not in out


@pytest.mark.assumption("J-172")
@pytest.mark.assumption("J-189")
def test_the_client_proves_itself(web):
    r = exchange(web, code_of(web), client_secret="wrong")
    assert r.status_code == 401 and r.json()["error"] == "access_denied"


@pytest.mark.assumption("J-189")
def test_a_good_refresh_token_with_a_wrong_client_secret(web, mock):
    first = login(mock)
    r = web.post("/oauth/token", json={"client_id": "mock-app", "client_secret": "wrong", "grant_type": "refresh_token",
                                       "refresh_token": first["refresh_token"]})
    assert r.status_code == 401 and r.json()["error"] == "access_denied"
    assert refresh(web, first["refresh_token"]).status_code == 200


@pytest.mark.assumption("J-172")
def test_the_code_grant_takes_json(web):
    r = web.post("/oauth/token", data={"client_id": "mock-app", "client_secret": "mock-app-secret",
                                       "grant_type": "authorization_code", "code": code_of(web), "redirect_uri": REDIRECT})
    assert r.status_code == 400 and r.json()["error"] == "invalid_request"


@pytest.mark.assumption("J-172")
def test_an_unknown_member_or_grant_is_refused(web):
    assert exchange(web, code_of(web), code_verifier="x").json()["error"] == "invalid_request"
    r = token(web, grant_type="password")
    assert r.status_code == 400 and r.json()["error"] == "unsupported_grant_type"


@pytest.mark.assumption("J-173")
def test_a_code_works_once(web):
    code = code_of(web)
    assert exchange(web, code).status_code == 200
    r = exchange(web, code)
    assert r.status_code == 403 and r.json()["error"] == "invalid_grant"


@pytest.mark.assumption("J-173")
def test_a_code_works_for_a_short_time(web, mock):
    code = code_of(web)
    later(mock, 61)
    assert exchange(web, code).json()["error"] == "invalid_grant"


# ------------------------------------------------------------------ J-174 to J-176: refresh
@pytest.mark.assumption("J-174")
def test_a_refresh_gives_a_new_refresh_token(web, mock):
    first = login(mock)
    r = refresh(web, first["refresh_token"])
    assert r.status_code == 200, r.text
    assert r.json()["refresh_token"] != first["refresh_token"] and r.json()["access_token"] != first["access_token"]
    assert myself(web, r.json()["access_token"]).status_code == 200


@pytest.mark.assumption("J-174")
def test_a_used_refresh_token_works_within_the_leeway(web, mock):
    first = login(mock)
    a = refresh(web, first["refresh_token"]).json()
    later(mock, 599)
    b = refresh(web, first["refresh_token"]).json()
    assert refresh(web, a["refresh_token"]).status_code == 200
    assert refresh(web, b["refresh_token"]).status_code == 200


@pytest.mark.assumption("J-174")
def test_a_used_refresh_token_is_refused_after_the_leeway_and_the_login_goes_on(web, mock):
    first = login(mock)
    newer = refresh(web, first["refresh_token"]).json()
    later(mock, 601)
    r = refresh(web, first["refresh_token"])
    assert r.status_code == 403 and r.json()["error"] == "unauthorized_client"
    assert myself(web, newer["access_token"]).status_code == 200
    assert refresh(web, newer["refresh_token"]).status_code == 200


@pytest.mark.assumption("J-175")
def test_a_bad_refresh_token(web):
    r = refresh(web, "nonsense")
    assert r.status_code == 403
    assert r.json() == {"error": "unauthorized_client", "error_description": "refresh_token is invalid"}


@pytest.mark.assumption("J-189")
def test_a_bad_refresh_token_with_a_wrong_client_secret(web):
    r = web.post("/oauth/token", json={"client_id": "mock-app", "client_secret": "wrong", "grant_type": "refresh_token",
                                       "refresh_token": "nonsense"})
    assert r.status_code == 403 and r.json()["error"] == "unauthorized_client"


@pytest.mark.assumption("J-175")
def test_a_fault_can_make_it_unauthorized_client(web, mock):
    words = {"error": "unauthorized_client", "error_description": "refresh_token is invalid"}
    mock.post("/faults", json=[{"path": "/oauth/token", "set": words}])
    r = refresh(web, "nonsense")
    assert r.status_code == 403 and r.json() == words


@pytest.mark.assumption("J-176")
@pytest.mark.parametrize("ends", [False, True])
def test_whether_a_refresh_ends_the_access_token_before_it(web, mock, ends):
    configure(mock, refresh_ends_access=ends)
    first = login(mock)
    newer = refresh(web, first["refresh_token"]).json()
    assert myself(web, first["access_token"]).status_code == (401 if ends else 200)
    assert myself(web, newer["access_token"]).status_code == 200


# ------------------------------------------------------------------ J-177: the sites of a grant
@pytest.mark.assumption("J-177")
def test_accessible_resources(web, mock, base_url):
    one = login(mock)
    r = resources(web, one["access_token"])
    assert r.status_code == 200, r.text
    assert r.json() == [{"id": ONE, "url": f"http://127.0.0.1:{port_of(base_url)}", "name": "one",
                         "scopes": sorted(SCOPES.split())}]
    two = login(mock, sites=["two"])  # a second consent adds its sites to the grant
    listed = resources(web, two["access_token"]).json()
    assert [(e["id"], e["url"]) for e in listed] == [(ONE, f"http://127.0.0.1:{port_of(base_url)}"),
                                                     (TWO, f"http://localhost:{port_of(base_url)}")]


@pytest.mark.assumption("J-177")
def test_accessible_resources_needs_a_token(web):
    assert resources(web, "nonsense").status_code == 401


# ------------------------------------------------------------------ J-178: the gateway
@pytest.mark.assumption("J-178")
def test_gateway_serves_the_site(web, client, mock, base_url):
    access = login(mock)["access_token"]
    prefix = f"/ex/jira/{ONE}"
    for method, path, body in (("GET", f"{API}/myself", None), ("GET", f"{API}/field", None), ("POST", f"{API}/search/jql", SEARCH)):
        there = through(web, access, method, path, json=body)
        here = client.request(method, path, json=body)
        assert there.status_code == 200, there.text
        assert json.loads(there.text.replace(prefix, "")) == here.json(), path
    assert myself(web, access).json()["self"].startswith(f"{base_url}{prefix}{API}/user")


@pytest.mark.assumption("J-178")
def test_the_gateway_takes_a_change(web, client, mock):
    access = login(mock)["access_token"]
    key = through(web, access, "POST", f"{API}/search/jql", json=SEARCH).json()["issues"][0]["id"]
    r = through(web, access, "PUT", f"{API}/issue/{key}", json={"fields": {"summary": "through the gateway"}})
    assert r.status_code == 204, r.text
    assert client.get(f"{API}/issue/{key}").json()["fields"]["summary"] == "through the gateway"


@pytest.mark.assumption("J-178")
def test_an_unknown_cloud_id_is_404(web, mock):
    access = login(mock)["access_token"]
    assert myself(web, access, "33333333-3333-4333-8333-333333333333").status_code == 404


@pytest.mark.assumption("J-178")
def test_the_token_is_for_the_sites_of_its_grant_only(web, mock):
    access = login(mock, sites=["one"])["access_token"]
    assert myself(web, access, TWO).status_code == 401


@pytest.mark.parametrize("path", ["/__mock/requests", "/oauth/token/accessible-resources", "/_edge/tenant_info", "/authorize"])
def test_the_gateway_serves_the_rest_api_only(web, mock, path):
    access = login(mock)["access_token"]
    assert through(web, access, "GET", path).status_code == 404


def test_the_gateway_has_no_anonymous_answers(web):
    assert web.get(f"/ex/jira/{ONE}{API}/field").status_code == 401
    assert web.get(f"/ex/jira/{ONE}{API}/field", auth=ADMIN).status_code == 401


def test_a_fault_on_a_path_of_the_api_counts_on_the_gateway_too(web, mock):
    access = login(mock)["access_token"]
    mock.post("/faults", json=[{"path": f"{API}/myself", "status": 503}])
    assert myself(web, access).status_code == 503


def test_a_fault_can_revoke_an_oauth_login(web, mock):
    first = login(mock)
    mock.post("/faults", json=[{"path": f"{API}/myself", "revoke": True}])
    assert myself(web, first["access_token"]).status_code == 401
    assert refresh(web, first["refresh_token"]).status_code == 403


# ------------------------------------------------------------------ J-179: a refused token
@pytest.mark.assumption("J-179")
def test_an_unknown_access_token_is_a_401_with_json(web):
    r = myself(web, "nonsense")
    assert r.status_code == 401 and r.json() == {"code": 401, "message": "Unauthorized"}


@pytest.mark.assumption("J-179")
def test_an_access_token_ends(web, mock):
    configure(mock, token_ttl=100)
    first = login(mock)
    later(mock, 99)
    assert myself(web, first["access_token"]).status_code == 200
    later(mock, 101)
    assert myself(web, first["access_token"]).status_code == 401
    assert refresh(web, first["refresh_token"]).json()["expires_in"] == 100


@pytest.mark.assumption("J-179")
@pytest.mark.parametrize("form, starts, kind", [("text", "Client must be authenticated", "text/plain"), ("html", "<html>", "text/html")])
def test_how_a_refused_token_is_answered_can_be_set(web, mock, form, starts, kind):
    configure(mock, missing_token=form)
    r = myself(web, "nonsense")
    assert r.status_code == 401 and r.text.startswith(starts) and r.headers["content-type"].startswith(kind)


# ------------------------------------------------------------------ J-180: scopes
@pytest.mark.assumption("J-180")
@pytest.mark.assumption("J-188")
def test_a_missing_scope(web, mock):
    access = login(mock, scope="read:jira-work read:jira-user")["access_token"]
    key = through(web, access, "POST", f"{API}/search/jql", json=SEARCH).json()["issues"][0]["id"]
    r = through(web, access, "PUT", f"{API}/issue/{key}", json={"fields": {"summary": "no"}})
    assert r.status_code == 401 and r.json() == SCOPE_TEXT
    r = through(web, access, "GET", "/rest/agile/1.0/board")
    assert r.status_code == 401 and r.json() == SCOPE_TEXT


@pytest.mark.assumption("J-180")
@pytest.mark.assumption("J-188")
def test_the_scopes_of_boards_and_sprints(web, mock):
    boards = f"{SCOPES} read:board-scope:jira-software read:project:jira"
    access = login(mock, scope=boards)["access_token"]
    found = through(web, access, "GET", "/rest/agile/1.0/board").json()["values"]
    assert found
    r = through(web, access, "GET", f"/rest/agile/1.0/board/{found[0]['id']}/sprint")
    assert r.status_code == 401
    access = login(mock, scope=f"{boards} read:sprint:jira-software")["access_token"]
    assert through(web, access, "GET", f"/rest/agile/1.0/board/{found[0]['id']}/sprint").status_code != 401


@pytest.mark.assumption("J-192")
def test_the_search_for_priorities_is_for_administrators(web, mock):
    access = login(mock)["access_token"]
    r = through(web, access, "GET", f"{API}/priority/search")
    assert r.status_code == 401 and r.json() == SCOPE_TEXT
    assert through(web, access, "GET", f"{API}/priority").status_code == 200
    assert through(web, access, "GET", f"{API}/resolution/search").status_code == 200


@pytest.mark.assumption("J-180")
def test_without_read_jira_user_there_is_no_myself(web, mock):
    access = login(mock, scope="read:jira-work")["access_token"]
    assert myself(web, access).json() == SCOPE_TEXT


def test_a_path_without_a_scope_in_the_table_is_an_error_in_strict_mode(web, mock):
    access = login(mock)["access_token"]
    r = through(web, access, "GET", f"{API}/webhook")
    assert r.status_code == 400 and "no scope" in r.text
    r = web.get(f"/ex/jira/{ONE}{API}/webhook", headers=bearer(access) | {"X-Mock-Strict": "false"})
    assert r.status_code == 404


@pytest.mark.assumption("J-188")
def test_every_endpoint_of_the_api_has_a_scope(base_url):
    from mock_jira.app import create_app
    from mock_jira.oauth import scopes_for

    for rule in create_app().url_map.iter_rules():
        if rule.rule.startswith("/rest/"):
            path = rule.rule.replace("<any(status, priority, resolution, issuetype):table>", "status")
            path = path.replace("<any(priority, resolution):table>", "priority").replace("<int:board_id>", "1")
            path = path.replace("<id_or_key>", "DEV-1").replace("<key>", "DEV")
            for method in rule.methods - {"HEAD", "OPTIONS"}:
                assert scopes_for(method, path), f"{method} {rule.rule}"


# ------------------------------------------------------------------ J-181: X-AACCOUNTID
@pytest.mark.assumption("J-181")
def test_the_gateway_passes_the_account_id_on_or_not(web, mock, client):
    access = login(mock)["access_token"]
    assert myself(web, access).headers["x-aaccountid"] == ADMIN_ID
    configure(mock, account_header=False)
    assert "x-aaccountid" not in myself(web, access).headers
    assert client.get(f"{API}/myself").headers["x-aaccountid"] == ADMIN_ID  # the site's own address as before


# ------------------------------------------------------------------ J-182: the cloud id
@pytest.mark.assumption("J-182")
def test_tenant_info(web, base_url):
    assert web.get("/_edge/tenant_info").json() == {"cloudId": ONE}
    assert httpx.get(f"http://localhost:{port_of(base_url)}/_edge/tenant_info", timeout=30).json() == {"cloudId": TWO}


# ------------------------------------------------------------------ J-183, J-184: service accounts
def credentials(**more) -> dict[str, str]:
    return {"grant_type": "client_credentials", "client_id": "mock-service-client",
            "client_secret": "mock-service-secret"} | more


@pytest.mark.assumption("J-183")
@pytest.mark.assumption("J-187")
@pytest.mark.parametrize("how", ["json", "data"])
def test_client_credentials(web, how):
    r = web.post("/oauth/token", **{how: credentials()})
    assert r.status_code == 200, r.text
    assert r.json()["expires_in"] == 3600 and "refresh_token" not in r.json()
    access = r.json()["access_token"]
    assert myself(web, access).json()["accountId"] == SERVICE_ID
    assert through(web, access, "GET", "/rest/agile/1.0/board").json() == SCOPE_TEXT


@pytest.mark.assumption("J-183")
def test_the_mock_can_insist_on_a_form(web, mock):
    configure(mock, form_only=True)
    assert web.post("/oauth/token", json=credentials()).status_code == 400
    assert web.post("/oauth/token", data=credentials()).status_code == 200


@pytest.mark.assumption("J-183")
def test_each_client_has_its_own_grants(web):
    r = web.post("/oauth/token", json=credentials(client_id="mock-app", client_secret="mock-app-secret"))
    assert r.status_code == 401 or r.status_code == 403
    assert token(web, grant_type="refresh_token", refresh_token="x", client_id="mock-service-client",
                 client_secret="mock-service-secret").status_code == 403


@pytest.mark.assumption("J-184")
def test_the_service_account_token_is_a_bearer_for_the_gateway_only(web, mock):
    assert myself(web, "mock-service-token").json()["accountId"] == SERVICE_ID
    assert through(web, "mock-service-token", "GET", "/rest/agile/1.0/board").json() == SCOPE_TEXT
    assert web.get(f"{API}/myself", headers=bearer("mock-service-token")).status_code == 403
    access = login(mock)["access_token"]
    assert web.get(f"{API}/myself", headers=bearer(access)).status_code == 403


# ------------------------------------------------------------------ J-185
@pytest.mark.assumption("J-185")
def test_a_page_token_goes_on_with_a_new_access_token(web, mock):
    first = login(mock)
    asked = SEARCH | {"maxResults": 1}
    page = through(web, first["access_token"], "POST", f"{API}/search/jql", json=asked).json()
    newer = refresh(web, first["refresh_token"]).json()
    r = through(web, newer["access_token"], "POST", f"{API}/search/jql", json=asked | {"nextPageToken": page["nextPageToken"]})
    assert r.status_code == 200 and r.json()["issues"][0]["id"] != page["issues"][0]["id"]


# ------------------------------------------------------------------ J-186: two consents
@pytest.mark.assumption("J-186")
@pytest.mark.parametrize("ends", [False, True])
def test_a_second_consent_and_the_first_login(web, mock, ends):
    configure(mock, second_consent_ends_first=ends)
    first = login(mock)
    second = login(mock)
    r = refresh(web, first["refresh_token"])
    assert r.status_code == (403 if ends else 200) and r.json().get("error") == ("invalid_grant" if ends else None)
    assert refresh(web, second["refresh_token"]).status_code == 200


@pytest.mark.assumption("J-186")
def test_another_persons_consent_ends_nothing(web, mock):
    configure(mock, second_consent_ends_first=True)
    first = login(mock)
    login(mock, AGENT_NAME)
    assert refresh(web, first["refresh_token"]).status_code == 200


@pytest.mark.assumption("J-186")
@pytest.mark.parametrize("keeps", [True, False])
def test_whether_the_grant_keeps_the_wider_scopes(web, mock, keeps):
    configure(mock, keeps_wider_scopes=keeps)
    login(mock)
    second = login(mock, scope="read:jira-work read:jira-user")
    scopes = resources(web, second["access_token"]).json()[0]["scopes"]
    assert ("write:jira-work" in scopes) is keeps
    key = through(web, second["access_token"], "POST", f"{API}/search/jql", json=SEARCH).json()["issues"][0]["id"]
    r = through(web, second["access_token"], "PUT", f"{API}/issue/{key}", json={"fields": {"summary": "x"}})
    assert r.status_code == (204 if keeps else 401)


# ------------------------------------------------------------------ controls and the log
def test_the_login_control(web, mock):
    out = login(mock, AGENT_NAME, ["two", "one"])
    assert out["cloud_id"] == TWO and out["account_id"] == AGENT_ID and out["refresh_token"] and out["expires_at"] > 0
    assert myself(web, out["access_token"], TWO).json()["accountId"] == AGENT_ID


@pytest.mark.assumption("J-187")
def test_the_service_account_is_an_account_of_its_own(web, mock):
    me = myself(web, "mock-service-token").json()
    assert (me["accountId"], me["accountType"], me["displayName"]) == (SERVICE_ID, "app", "Nightly Robot")
    assert mock.post("/oauth/revoke", json={"as": ADMIN_NAME}).status_code == 200
    assert myself(web, "mock-service-token").status_code == 200  # the person's consent is not its login
    assert mock.post("/oauth/revoke", json={"as": "robot@serviceaccount.example.com"}).status_code == 200
    assert myself(web, "mock-service-token").status_code == 401


@pytest.mark.assumption("J-171")
def test_only_a_registered_callback_url_is_taken(web, mock):
    other = "http://localhost:4321/"
    assert web.get("/authorize", params=asking(redirect_uri=other)).status_code == 400
    configure(mock, callback_urls=[other])
    assert web.get("/authorize", params=asking(redirect_uri=other)).status_code == 302
    assert web.get("/authorize", params=asking()).status_code == 400


def test_revoke_takes_the_consent_back(web, mock):
    first, other = login(mock), login(mock, AGENT_NAME)
    assert mock.post("/oauth/revoke", json={"as": ADMIN_NAME}).status_code == 200
    assert refresh(web, first["refresh_token"]).json()["error"] == "invalid_grant"
    assert myself(web, first["access_token"]).status_code == 401
    assert myself(web, other["access_token"]).status_code == 200


def test_a_reset_forgets_the_logins_and_the_settings(web, mock):
    configure(mock, token_ttl=5)
    first = login(mock)
    mock.post("/reset")
    assert myself(web, first["access_token"]).status_code == 401
    assert login(mock) and exchange(web, code_of(web)).json()["expires_in"] == 3600


def digest(value: str) -> str:
    return hashlib.sha256(value.encode()).hexdigest()[:8]


def test_tokens_are_not_in_the_request_log(web, mock):
    mock.delete("/requests")
    code = code_of(web)
    first = exchange(web, code).json()
    second = refresh(web, first["refresh_token"]).json()
    third = refresh(web, first["refresh_token"]).json()
    credential = web.post("/oauth/token", json=credentials()).json()
    resources(web, second["access_token"])
    myself(web, third["access_token"])
    myself(web, "mock-service-token")
    log = mock.get("/requests").json()
    text = json.dumps(log)
    secrets = [code, "mock-app-secret", "mock-service-secret", "mock-service-token", credential["access_token"],
               *(t[n] for t in (first, second, third) for n in ("access_token", "refresh_token"))]
    assert not [s for s in secrets if s in text]
    asked = [(e["grant"], e["token"], e["reused"]) for e in log if e["path"] == "/oauth/token"]
    assert asked == [("authorization_code", digest(code), False), ("refresh_token", digest(first["refresh_token"]), False),
                     ("refresh_token", digest(first["refresh_token"]), True), ("client_credentials", None, False)]
    assert [e["gateway"] for e in log if e["path"] == f"{API}/myself"] == [ONE, ONE]


def test_a_site_request_names_no_gateway(client, mock):
    client.get(f"{API}/myself")
    assert "gateway" not in mock.get("/requests").json()[-1]


# ------------------------------------------------------------------ faults at the token address
@pytest.mark.parametrize("fault", [{"status": 503}, {"html": "<html>down</html>", "status": 502}, {"delay_ms": 10}])
def test_faults_at_the_token_address(web, mock, fault):
    first = login(mock)
    mock.post("/faults", json=[{"path": "/oauth/token", **fault}])
    r = refresh(web, first["refresh_token"])
    assert r.status_code == fault.get("status", 200)
    assert mock.get("/requests").json()[-1]["grant"] == "refresh_token"


@pytest.mark.parametrize("when, reused", [("before", False), ("after", True)])
def test_a_dropped_token_answer(web, mock, when, reused):
    first = login(mock)
    mock.post("/faults", json=[{"path": "/oauth/token", "drop": when}])
    with pytest.raises(httpx.HTTPError):
        refresh(web, first["refresh_token"])
    assert refresh(web, first["refresh_token"]).status_code == 200
    assert mock.get("/requests").json()[-1]["reused"] is reused
