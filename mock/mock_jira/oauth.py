"""Atlassian's OAuth on the mock's own origin, and the gateway /ex/jira/<cloud id> (J-170 to J-186, design/login.md 9).

The mock's address is site `one`, its other name (localhost for 127.0.0.1) is site `two`; both show the same records.
A grant belongs to an account and the app: every consent adds its sites to it, and its tokens act with its scopes.
"""

from __future__ import annotations

import datetime as dt
import hashlib
import json
import os
import re
import secrets
import threading
import time
from dataclasses import dataclass, field
from typing import Any
from urllib.parse import urlencode, urlsplit

from flask import Flask, Response, jsonify, redirect, request

from .errors import error

APP, APP_SECRET = "mock-app", "mock-app-secret"
SERVICE_TOKEN = "mock-service-token"
SERVICE_CLIENT, SERVICE_SECRET = "mock-service-client", "mock-service-secret"
CLOUD_IDS = {"one": "11111111-1111-4111-8111-111111111111", "two": "22222222-2222-4222-8222-222222222222"}
CODE_LIFETIME = 60  # seconds


def registered_callbacks() -> frozenset[str]:
    """The callback URLs of the app (J-171): the extension's default, and the one that scripts/with_mock.sh made."""
    return frozenset({"http://localhost:65000/", os.environ.get("MOCK_CALLBACK_URL") or "http://localhost:65000/"})
GATEWAY = re.compile(r"/ex/jira/([^/]+)(/.*)?$")
CLOUD_ID = "mock.cloud_id"  # in the WSGI environment of a request that came through the gateway

AGILE_BOARDS = frozenset({"read:board-scope:jira-software", "read:project:jira"})
CLASSIC = frozenset({"read:jira-work", "read:jira-user", "write:jira-work"})  # what a service account's credential has
ALL_SCOPES = CLASSIC | AGILE_BOARDS | {"read:sprint:jira-software"}
OFFLINE = "offline_access"

READ, USER, WRITE = frozenset({"read:jira-work"}), frozenset({"read:jira-user"}), frozenset({"write:jira-work"})
API = "/rest/api/3"
ISSUE = rf"{API}/issue/[^/]+"
# the first row that fits: methods, path, the scopes that are needed
SCOPES = (
    ("GET", rf"{API}/(myself|users/search)", USER),
    ("GET", rf"{API}/(serverInfo|field|mypermissions|status|priority|resolution|issuetype|issueLinkType)", READ),
    ("GET", rf"{API}/priority/search", frozenset({"manage:jira-configuration"})),  # J-192
    ("GET", rf"{API}/resolution/search", READ),
    ("GET", rf"{API}/project/(search|[^/]+(/(versions|version|components|statuses))?)", READ),
    ("GET POST", rf"{API}/search(/jql)?", READ),
    ("POST", rf"{API}/(search/approximate-count|jql/parse|issue/bulkfetch|changelog/bulkfetch)", READ),
    ("GET", rf"{ISSUE}(/(comment|worklog|changelog|transitions))?", READ),
    ("GET", rf"{API}/attachment/(content/)?[^/]+", READ),
    ("POST", rf"{ISSUE}/attachments", WRITE),
    ("POST", rf"{API}/(issue|issue/bulk|issueLink)", WRITE),
    ("PUT DELETE", ISSUE, WRITE),
    ("POST", rf"{ISSUE}/(comment|worklog|transitions)", WRITE),
    ("GET", r"/rest/agile/1\.0/board", AGILE_BOARDS),
    ("GET", r"/rest/agile/1\.0/board/[^/]+/sprint", AGILE_BOARDS | {"read:sprint:jira-software"}),
)


def now() -> dt.datetime:
    """The mock's clock, which a test can move."""
    from . import store  # it needs auth.py, which needs this module

    return store.now()


def scopes_for(method: str, path: str) -> frozenset[str] | None:
    """What a token needs for this request of the REST API; None: the table does not know it."""
    return next((needed for methods, pattern, needed in SCOPES
                 if method in methods.split() and re.fullmatch(pattern, path)), None)


@dataclass
class Settings:
    token_ttl: int = 3600
    leeway: int = 600  # how long a used refresh token still works (J-174)
    refresh_ends_access: bool = False  # J-176
    second_consent_ends_first: bool = False  # J-186
    keeps_wider_scopes: bool = True  # J-186
    account_header: bool = True  # X-AACCOUNTID behind the gateway (J-181)
    app_scopes: frozenset[str] = ALL_SCOPES
    form_only: bool = False  # client credentials as a form only (J-183)
    missing_token: str = "json"  # how a refused Bearer is answered: json, text or html (J-179)
    callback_urls: frozenset[str] = field(default_factory=registered_callbacks)


@dataclass
class Grant:
    """One per account and app."""
    sites: set[str] = field(default_factory=set)
    scopes: frozenset[str] = frozenset()


@dataclass
class Login:
    """One consent and the tokens that came of it."""
    user: str
    scope: frozenset[str]  # as asked, with offline_access
    refresh: dict[str, dt.datetime | None] = field(default_factory=dict)  # token: when it was first used
    access: dict[str, dt.datetime] = field(default_factory=dict)  # token: when it ends
    ended: bool = False


@dataclass
class Code:
    user: str
    scope: frozenset[str]
    sites: list[str]
    redirect_uri: str
    ends: dt.datetime
    used: bool = False


@dataclass(frozen=True)
class Access:
    """What an access token may do."""
    user: str
    sites: frozenset[str]
    scopes: frozenset[str]


@dataclass
class OAuth:
    settings: Settings = field(default_factory=Settings)
    consent: dict[str, Any] = field(default_factory=dict)  # who answers the next /authorize, and how
    grants: dict[str, Grant] = field(default_factory=dict)  # by user
    logins: list[Login] = field(default_factory=list)
    codes: dict[str, Code] = field(default_factory=dict)
    service: dict[str, dt.datetime] = field(default_factory=dict)  # access tokens of client credentials
    service_revoked: bool = False
    refresh_tokens: set[str] = field(default_factory=set)  # all that ever were
    lock: threading.RLock = field(default_factory=threading.RLock)

    # ---------------------------------------------------------------- grants and tokens
    def consented(self, user: str, scope: frozenset[str], sites: list[str]) -> Login:
        with self.lock:
            if self.settings.second_consent_ends_first:
                for earlier in (l for l in self.logins if l.user == user):
                    earlier.refresh.clear()
            grant = self.grants.setdefault(user, Grant())
            grant.sites |= set(sites)
            grant.scopes = (grant.scopes if self.settings.keeps_wider_scopes else frozenset()) | (scope - {OFFLINE})
            login = Login(user, scope)
            self.logins.append(login)
            return login

    def tokens(self, login: Login, with_refresh: bool) -> dict[str, Any]:
        with self.lock:
            access = "mock-access-" + secrets.token_urlsafe(32)
            login.access[access] = now() + dt.timedelta(seconds=self.settings.token_ttl)
            scopes = self.grants[login.user].scopes | (login.scope & {OFFLINE})
            out = {"access_token": access, "expires_in": self.settings.token_ttl, "token_type": "Bearer",
                   "scope": " ".join(sorted(scopes))}
            if with_refresh:
                refresh = "mock-refresh-" + secrets.token_urlsafe(32)
                login.refresh[refresh] = None
                self.refresh_tokens.add(refresh)
                out["refresh_token"] = refresh
            return out

    def knows(self, refresh_token: str) -> bool:
        """False: it never was one, or it was used longer ago than the leeway. Atlassian says the same of both."""
        with self.lock:
            used = next((l.refresh[refresh_token] for l in self.logins if refresh_token in l.refresh and not l.ended), None)
            late = used is not None and now() - used > dt.timedelta(seconds=self.settings.leeway)
            return refresh_token in self.refresh_tokens and not late

    def refreshed(self, token: str) -> dict[str, Any] | None:
        """The new tokens, or None: the login has ended."""
        with self.lock:
            login = next((l for l in self.logins if token in l.refresh and not l.ended), None)
            if login is None:
                return None
            login.refresh[token] = login.refresh[token] or now()
            if self.settings.refresh_ends_access:
                login.access.clear()
            return self.tokens(login, True)

    def service_token(self) -> dict[str, Any]:
        with self.lock:
            access = "mock-access-" + secrets.token_urlsafe(32)
            self.service[access] = now() + dt.timedelta(seconds=self.settings.token_ttl)
            return {"access_token": access, "expires_in": self.settings.token_ttl, "token_type": "Bearer",
                    "scope": " ".join(sorted(CLASSIC))}

    def access(self, token: str) -> Access | None:
        from .auth import SERVICE

        with self.lock:
            every = frozenset(CLOUD_IDS)
            if not self.service_revoked and (token == SERVICE_TOKEN or now() < self.service.get(token, dt.datetime.min)):
                return Access(SERVICE.name, every, CLASSIC)
            for login in self.logins:
                if not login.ended and now() < login.access.get(token, dt.datetime.min):
                    grant = self.grants[login.user]
                    return Access(login.user, frozenset(grant.sites), grant.scopes)
            return None

    def revoke(self, user: str) -> None:
        """The user takes the consent back."""
        from .auth import SERVICE

        with self.lock:
            self.grants.pop(user, None)
            for login in (l for l in self.logins if l.user == user):
                login.ended = True
            if user == SERVICE.name:
                self.service.clear()
                self.service_revoked = True

    def used(self, grant: str, token: str | None) -> bool:
        with self.lock:
            if grant == "authorization_code":
                return token in self.codes and self.codes[token].used
            return any(l.refresh.get(token) is not None for l in self.logins)

    # ---------------------------------------------------------------- controls
    def configure(self, settings: dict[str, Any]) -> str | None:
        """Changes settings; returns what is wrong with them."""
        for name, value in settings.items():
            if name not in vars(Settings()):
                return f"unknown oauth setting '{name}'"
            if name == "missing_token" and value not in ("json", "text", "html"):
                return f"missing_token is json, text or html, not '{value}'"
            kind = type(getattr(Settings(), name))
            setattr(self.settings, name, kind(value))
        return None

    def answer_next(self, consent: dict[str, Any]) -> str | None:
        unknown = sorted(set(consent) - {"as", "deny", "sites"})
        if unknown:
            return f"unknown member of a consent: '{unknown[0]}'"
        wrong = unknown_user(consent.get("as")) if "as" in consent else None
        wrong = wrong or unknown_sites(consent.get("sites", []))
        if not wrong:
            self.consent = dict(consent)
        return wrong


def unknown_user(name: Any) -> str | None:
    from .auth import ADMIN, AGENT

    return None if name in (ADMIN.name, AGENT.name) else f"the mock has no user '{name}'"


def unknown_sites(sites: list[str]) -> str | None:
    return next((f"the mock has the sites one and two, not '{s}'" for s in sites if s not in CLOUD_IDS), None)


def site_of(cloud_id: str) -> str | None:
    return next((name for name, id_ in CLOUD_IDS.items() if id_ == cloud_id), None)


def refused(settings: Settings) -> Response:
    """A Bearer that is not good (J-179)."""
    if settings.missing_token == "text":
        return Response("Client must be authenticated to access this resource.", 401, mimetype="text/plain")
    if settings.missing_token == "html":
        return Response("<html><body><h1>401 Authorization Required</h1></body></html>", 401, mimetype="text/html")
    return Response(json.dumps({"code": 401, "message": "Unauthorized"}), 401, mimetype="application/json")


def unknown_refresh() -> Response:
    """A refresh token that OAuth.knows() does not know (J-174, J-175); one of a login that has ended is an invalid_grant."""
    return refusal(403, "unauthorized_client", "refresh_token is invalid")


def scope_missing() -> Response:
    return Response(json.dumps({"code": 401, "message": "Unauthorized; scope does not match"}), 401,
                    mimetype="application/json")


def bearer(header: str | None) -> str:
    scheme, _, credential = (header or "").partition(" ")
    return credential if scheme.lower() == "bearer" else ""


def token_request() -> dict[str, str | None]:
    """What the request log shows of a token request: never a token."""
    sent = request.get_json(silent=True) if request.is_json else request.form
    sent = sent if hasattr(sent, "get") else {}
    grant = sent.get("grant_type")
    token = sent.get({"authorization_code": "code", "refresh_token": "refresh_token"}.get(grant, ""))
    return {"grant": grant, "secret": token if isinstance(token, str) else None}


def digest(token: str | None) -> str | None:
    return None if token is None else hashlib.sha256(token.encode()).hexdigest()[:8]


class Gateway:
    """Takes /ex/jira/<cloud id> off the path, so that the same routes serve it and `self` names the gateway."""

    def __init__(self, app) -> None:
        self.app = app

    def __call__(self, environ, start_response):
        found = GATEWAY.match(environ.get("PATH_INFO", ""))
        if found:
            rest = found[2] or "/"
            environ = environ | {CLOUD_ID: found[1], "SCRIPT_NAME": environ.get("SCRIPT_NAME", "") + f"/ex/jira/{found[1]}",
                                 "PATH_INFO": rest}
        return self.app(environ, start_response)


# ------------------------------------------------------------------ the endpoints at the site's own address
AUTHORIZE = ("audience", "client_id", "scope", "redirect_uri", "state", "response_type", "prompt")
FIXED = {"audience": "api.atlassian.com", "client_id": APP, "response_type": "code", "prompt": "consent"}
TOKEN_MEMBERS = {"grant_type", "client_id", "client_secret", "code", "redirect_uri", "refresh_token", "scope"}
OWN_PATHS = ("/authorize", "/oauth/", "/_edge/")


def refusal(status: int, code: str, words: str) -> Response:
    response = jsonify({"error": code, "error_description": words})
    response.status_code = status
    return response


def strict() -> bool:
    return request.headers.get("X-Mock-Strict", "true").lower() != "false"


def register(app: Flask, site) -> None:
    app.wsgi_app = Gateway(app.wsgi_app)

    def oauth() -> OAuth:
        return site.logins.oauth

    @app.get("/authorize")
    def authorize() -> Response:
        missing = [n for n in AUTHORIZE if not request.args.get(n)]
        if missing:
            return error(400, f"missing parameter '{missing[0]}'")
        unknown = sorted(set(request.args) - set(AUTHORIZE))
        if strict() and unknown:
            return error(400, f"mock strict mode: unknown parameter '{unknown[0]}'")
        for name, value in FIXED.items():
            if request.args[name] != value:
                return error(400, f"{name} must be '{value}'")
        uri, state = request.args["redirect_uri"], request.args["state"]
        if uri not in oauth().settings.callback_urls:
            return error(400, "redirect_uri is not the callback URL of the app")
        asked = frozenset(request.args["scope"].split())
        with oauth().lock:
            consent, oauth().consent = oauth().consent, {}
        if asked - oauth().settings.app_scopes - {OFFLINE}:
            answer = {"error": "invalid_scope", "error_description": "The app does not have this scope."}
        elif consent.get("deny"):
            answer = {"error": "access_denied", "error_description": "User did not authorize the request"}
        else:
            code = "mock-code-" + secrets.token_urlsafe(24)
            oauth().codes[code] = Code(consent.get("as", "admin@example.com"), asked, consent.get("sites", ["one"]), uri,
                                       now() + dt.timedelta(seconds=CODE_LIFETIME))
            answer = {"code": code}
        return redirect(f"{uri}?{urlencode(answer | {'state': state})}", 302)

    @app.post("/oauth/token")
    def token() -> Response:
        is_json = request.is_json
        sent = request.get_json(silent=True) if is_json else request.form.to_dict()
        if not isinstance(sent, dict) or not all(isinstance(v, str) for v in sent.values()):
            return refusal(400, "invalid_request", "The request is no object of texts.")
        unknown = sorted(set(sent) - TOKEN_MEMBERS)
        if strict() and unknown:
            return refusal(400, "invalid_request", f"Mock strict mode: unknown member '{unknown[0]}'")
        grant = sent.get("grant_type")
        if grant not in ("authorization_code", "refresh_token", "client_credentials"):
            return refusal(400, "unsupported_grant_type", "Unsupported grant type.")
        if grant == "client_credentials":
            if is_json and oauth().settings.form_only:
                return refusal(400, "invalid_request", "Mock: client credentials are taken as a form only.")
            expected = (SERVICE_CLIENT, SERVICE_SECRET)
        elif not is_json:
            return refusal(400, "invalid_request", "The request must be JSON.")
        else:
            expected = (APP, APP_SECRET)
        if (sent.get("client_id"), sent.get("client_secret")) != expected:
            # a refresh token of another app is as bad as any unknown one
            if grant == "refresh_token" and (sent.get("client_id"), sent.get("client_secret")) == (SERVICE_CLIENT, SERVICE_SECRET):
                return refusal(403, "invalid_grant", "Unknown or invalid refresh token.")
            if grant == "refresh_token" and not oauth().knows(sent.get("refresh_token", "")):
                return unknown_refresh()
            if grant != "client_credentials":
                return refusal(401, "access_denied", "Unauthorized")  # J-189
            return refusal(401, "invalid_client", "Client authentication failed.")
        if grant == "client_credentials":
            return jsonify(oauth().service_token())
        if grant == "refresh_token":
            if not oauth().knows(sent.get("refresh_token", "")):
                return unknown_refresh()
            out = oauth().refreshed(sent.get("refresh_token", ""))
            return jsonify(out) if out else refusal(403, "invalid_grant", "Unknown or invalid refresh token.")
        with oauth().lock:
            code = oauth().codes.get(sent.get("code", ""))
            if code is None or code.used or now() >= code.ends or code.redirect_uri != sent.get("redirect_uri"):
                return refusal(403, "invalid_grant", "Invalid authorization code.")
            code.used = True
            login = oauth().consented(code.user, code.scope, code.sites)
            return jsonify(oauth().tokens(login, OFFLINE in code.scope))

    def url_of(name: str) -> str:
        """The plain address of a site, whatever name the asker used."""
        port = urlsplit(request.host_url).port
        return f"http://{'127.0.0.1' if name == 'one' else 'localhost'}:{port}"

    @app.get("/oauth/token/accessible-resources")
    def accessible_resources() -> Response:
        access = oauth().access(bearer(request.headers.get("Authorization")))
        if access is None:
            return refused(oauth().settings)
        return jsonify([{"id": CLOUD_IDS[n], "url": url_of(n), "name": n, "scopes": sorted(access.scopes)}
                        for n in CLOUD_IDS if n in access.sites])

    @app.get("/_edge/tenant_info")
    def tenant_info() -> Response:
        name = "two" if urlsplit(request.host_url).hostname == "localhost" else "one"
        return jsonify({"cloudId": CLOUD_IDS[name]})

    @app.post("/__mock/oauth/login")
    def mock_login() -> Response:
        body = request.get_json()
        who, sites = body.get("as", "admin@example.com"), body.get("sites", ["one"])
        if wrong := unknown_user(who) or unknown_sites(sites):
            return error(400, wrong)
        scope = frozenset(body.get("scope", " ".join(sorted(CLASSIC))).split()) | {OFFLINE}
        login = oauth().consented(who, scope, sites)
        out = oauth().tokens(login, True)
        from .auth import ADMIN, AGENT

        return jsonify({"refresh_token": out["refresh_token"], "access_token": out["access_token"],
                        "expires_at": int(time.time()) + out["expires_in"], "cloud_id": CLOUD_IDS[sites[0]],
                        "account_id": next(u.account_id for u in (ADMIN, AGENT) if u.name == who)})

    @app.post("/__mock/oauth/revoke")
    def mock_revoke() -> Response:
        from .auth import SERVICE

        who = request.get_json().get("as")
        if who != SERVICE.name and (wrong := unknown_user(who)):
            return error(400, wrong)
        oauth().revoke(who)
        return jsonify({"ok": True})
