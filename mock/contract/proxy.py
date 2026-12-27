"""The proxy through which SQL tests run against a real site.

    cd mock && uv run python contract/proxy.py [--port N] [--streams N] [--max-issues N] [--no-seed] [-- command ...]

It listens on 127.0.0.1, sends to the site of .env, and lets `Guard` decide on every request. The client logs in with
the placeholder token `story-login`; the proxy puts the real login in its place, so the tests never see the token. Any
other login goes on unchanged. If .env names an OAuth app, a client can also sign in as a user: the proxy sends the browser
on to Atlassian, asks for the tokens itself and gives the client placeholders for them. The rules for a request are the same
with each login. When in doubt it refuses, without sending anything. It puts a few issues into the test
project for the reading stories and removes, at the end, what the run created. It logs methods and paths only.
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import re
import signal
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any, Callable
from urllib.parse import quote, unquote_to_bytes, urlencode, urlsplit

import httpx

sys.path[:0] = [p for p in (os.path.dirname(__file__), os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
                if p not in sys.path]

from guard import (AGILE, API, APP, APP_SECRET, AUTHORIZE, LABEL, LOOPBACK, MADE_UP, MAX_UPLOAD, RESOURCES,  # noqa: E402
                   TENANT, TOKEN, UUID, Forbidden, Guard, servers_of)
from jira_site import CannotCleanUp, credentials as site_credentials  # noqa: E402
from mock_jira.multipart import parts  # noqa: E402

PLACEHOLDER = "story-login"
STORY_EMAIL = "story@example.com"
MAX_BODY = 2 * 1024 * 1024
MAX_ANSWER = 64 * 1024 * 1024
BATCH = 1000  # ids in one bulkfetch
NOT_LOGGED_IN = b"Client must be authenticated to access this resource."  # to a wrong token: a sentence, not JSON
PROJECT_MEMBERS = ("self", "id", "key", "name", "projectTypeKey", "simplified", "style", "archived")
PASSED_ON = re.compile(r"retry-after|x-ratelimit-.*|ratelimit-.*|x-seraph-loginreason|x-aaccountid")
BULKFETCHES = (f"{API}/issue/bulkfetch", f"{API}/changelog/bulkfetch")
UPLOAD = re.compile(rf"{API}/issue/[^/]+/attachments")
DOWNLOAD = re.compile(rf"{API}/attachment/content/\d+")
UPLOAD_PATH = re.compile(rf"(/ex/jira/[^/]+)?{UPLOAD.pattern}")  # as it arrives, also through the gateway
FILE_HEADERS = ("content-type", "content-disposition", "accept-ranges")  # of a download
# the words of a path that may be written to the log; everything else in a path is replaced
WORDS = {"rest", "api", "agile", "latest", "1.0", "3", "issue", "search", "jql", "bulk", "bulkfetch", "changelog", "comment",
         "worklog", "transitions", "approximate-count", "parse", "project", "versions", "version", "components", "statuses",
         "board", "sprint", "myself", "serverInfo", "field", "status", "priority", "resolution", "issuetype", "users",
         "mypermissions", "watchers", "attachments", "attachment", "content", "meta", "ex", "jira", "oauth", "token", "accessible-resources", "authorize", "_edge", "tenant_info"}


@dataclass
class Answer:
    status: int
    content: bytes = b""
    headers: dict[str, str] = field(default_factory=dict)


@dataclass(frozen=True)
class Upload:
    """The body of an upload goes on as it came, so that the site reads the names and heads that the client wrote."""
    content_type: str
    raw: bytes
    check: str | None  # X-Atlassian-Token, only if the client sent it


@dataclass(frozen=True)
class Way:
    """How a request reaches the site: what stands before its path, and the login."""
    base: str
    authorization: str | None
    own: bool  # the account is the proxy's: what it cannot see is gone for the client too


@dataclass(frozen=True)
class Real:
    """What a placeholder stands for."""
    token: str
    own: bool


class Refused(Exception):
    def __init__(self, reason: str, status: int = 403) -> None:
        super().__init__(reason)
        self.reason, self.status = reason, status


def message(status: int, text: str, headers: dict[str, str] | None = None) -> Answer:
    return Answer(status, json.dumps({"errorMessages": [text], "errors": {}}).encode(), headers or {})


def shape(path: str) -> str:
    """The path without its values."""
    parts = path.split("?")[0].split("/")[:12]
    return "/".join(p if p in WORDS or not p else "N" if re.fullmatch(r"(\d+|[A-Z][A-Z0-9_]*-\d+)", p) else "_"
                    for p in parts)


def _unquote(text: str) -> str:
    if re.search(r"%(?![0-9A-Fa-f]{2})", text):
        raise Refused("a broken escape in the query string")
    try:
        return unquote_to_bytes(text.replace("+", " ")).decode()
    except UnicodeDecodeError:
        raise Refused("the query string is not UTF-8") from None


#: The one parameter that Jira takes twice; only the list of projects may have it, and the proxy answers that itself.
TWO_STATES = "status=live&status=archived"


def read_params(query: str) -> dict[str, str]:
    """Each parameter once, written plainly: the site must not be able to read them in another way."""
    params: dict[str, str] = {}
    query = query.replace(TWO_STATES, "status=live,archived")
    for piece in query.split("&") if query else []:
        name, eq, value = piece.partition("=")
        if not eq or not re.fullmatch(r"[A-Za-z_]+", name) or ";" in value:
            raise Refused("the query string is not a list of names and values")
        if name.lower() in (n.lower() for n in params):
            raise Refused("a query parameter is repeated")
        params[name] = _unquote(value)
    return params


def _once(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    if len({k for k, _ in pairs}) != len(pairs):
        raise ValueError("a key is repeated")
    return dict(pairs)


def _no_constant(_: str) -> None:
    raise ValueError("not a number of JSON")


def read_body(method: str, raw: bytes) -> dict[str, Any] | None:
    if method in ("GET", "DELETE"):
        if raw:
            raise Refused("a GET or DELETE has no body")
        return None
    try:
        body = json.loads(raw.decode("utf-8"), object_pairs_hook=_once, parse_constant=_no_constant)
        json.dumps(body, allow_nan=False)  # 1e999
    except (ValueError, RecursionError):
        raise Refused("the body is not one JSON object with each key once") from None
    if not isinstance(body, dict):
        raise Refused("the body is not a JSON object")
    return body


def read_upload(raw: bytes, sent: dict[str, list[str]]) -> tuple[Upload, list[tuple[str, bytes]]]:
    types, checks = sent.get("Content-Type") or [], sent.get("X-Atlassian-Token") or []
    if len(types) != 1 or len(checks) > 1:
        raise Refused("an upload has one type and at most one check")
    found = parts(types[0], raw)
    if not found or any(p.name != "file" or p.filename is None for p in found):
        raise Refused("this is not how files are uploaded")
    return Upload(types[0], raw, checks[0] if checks else None), [(p.filename, p.content) for p in found]


class Proxy:
    def __init__(self, url: str, user: str, token: str, project: str, *, streams: int = 2,
                 max_issues: int = 300, log: Callable[[str], None] | None = None, port: int = 0,
                 app: tuple[str, str] | None = None) -> None:
        parts = urlsplit(url)
        secure = parts.scheme == "https" or (parts.scheme == "http" and parts.hostname in LOOPBACK)
        if not secure or parts.path.strip("/") or parts.query or "@" in parts.netloc:
            raise ValueError("the site must be an https address without a path (http only on loopback)")
        self.site = f"{parts.scheme}://{parts.netloc}"
        self.host = parts.hostname or ""
        self.project, self.port, self.streams = project, port, streams
        self.run_label = "duckdb-jira-run-" + os.urandom(4).hex()
        self.max_issues, self._made = max_issues, 0  # creates sent, also failed or deleted ones: a loop must end
        self.complete = True  # False once the clean-up could not search for lost issues
        self.points_field: str | None = None
        self.sprint_field: str | None = None
        self.guard: Guard
        self._self = Way(self.site, "Basic " + base64.b64encode(f"{user}:{token}".encode()).decode(), True)
        self._app = app if app and all(app) else None
        self._auth_server, self._api_server = servers_of(self.site)
        self._tokens: dict[str, Real] = {}  # placeholder -> the token of a login
        self._account = ""
        self._log = log or (lambda line: print(line, file=sys.stderr, flush=True))
        self._http = httpx.Client(timeout=200.0, follow_redirects=False, trust_env=False)
        self._slots = threading.Semaphore(streams)
        self._rules = threading.Lock()  # the guard's sets
        self._gate = threading.Condition()
        self._running = 0
        self._closed = False
        self._lost = False  # a create without an answer: there may be issues that only a search finds
        self.server: ThreadingHTTPServer | None = None
        self.url = ""

    # ---------------------------------------------------------------- life
    def start(self, seed: bool = False) -> "Proxy":
        """Looks up the project, proves that issues can be deleted, and only then serves."""
        self.guard = Guard(self.project, self.run_label, strict=True, site=self.site)
        me = self._own("GET", f"{API}/myself")
        if me.status_code != 200:
            raise SystemExit(f"the login is refused (HTTP {me.status_code})")
        self._account = str(me.json().get("accountId"))
        found = self._own("GET", f"{API}/project/{self.project}")
        if found.status_code != 200 or found.json().get("key") != self.project:
            raise SystemExit(f"the test project cannot be read (HTTP {found.status_code})")
        fields = self._own("GET", f"{API}/field")
        known = fields.json() if fields.status_code == 200 else []
        self.points_field = next((f["id"] for name in ("Story point estimate", "Story Points")
                                  for f in known if f.get("name") == name and f.get("custom")), None)
        self.sprint_field = next((f["id"] for f in known if (f.get("schema") or {}).get("custom", "").endswith(":gh-sprint")), None)
        self.guard = Guard(self.project, self.run_label, strict=True, project_id=str(found.json()["id"]), site=self.site,
                           number_fields={self.points_field} if self.points_field else set())
        if self._app:
            tenant = self._send("GET", self.site + TENANT, None, None)
            cloud_id = tenant.json().get("cloudId") if tenant.status_code == 200 else None
            if not UUID.fullmatch(str(cloud_id)):
                raise SystemExit(f"the site does not say its cloud id (HTTP {tenant.status_code})")
            self.guard.cloud_id = cloud_id
        self.server = _Server(("127.0.0.1", self.port), _Handler)
        self.server.proxy = self
        self.url = f"http://127.0.0.1:{self.server.server_address[1]}"
        try:
            self._prove_delete()
            if seed:
                self._seed()
        except BaseException:
            if not self._nothing_to_remove():
                self.cleanup()
            self.server.server_close()
            self.server = None
            raise
        threading.Thread(target=self.server.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True).start()
        return self

    def _nothing_to_remove(self) -> bool:
        return not self.guard.issues and not self._lost

    def close(self) -> None:
        if self.server:
            self.server.shutdown()
            self.server.server_close()
            self.server = None
        self._http.close()

    def env(self) -> dict[str, str]:
        """What the SQL tests are given. No secret is in it."""
        env = {"JIRA_STORY_URL": self.url, "JIRA_STORY_HOST": urlsplit(self.url).netloc, "JIRA_STORY_EMAIL": STORY_EMAIL,
               "JIRA_STORY_API_TOKEN": PLACEHOLDER, "JIRA_STORY_PROJECT": self.project,
               "JIRA_STORY_SPRINT_PROJECT": self.project, "JIRA_STORY_LABEL": self.run_label}
        if self._app:
            env |= {"JIRA_STORY_CLIENT_ID": APP, "JIRA_STORY_CLIENT_SECRET": APP_SECRET}
        return env | ({"JIRA_STORY_POINTS_FIELD": self.points_field} if self.points_field else {})

    # ---------------------------------------------------------------- one request
    def handle(self, method: str, target: str, authorization: list[str], raw: bytes,
               sent: dict[str, list[str]] | None = None) -> Answer:
        """sent: the headers that matter to an upload."""
        with self._gate:
            if self._closed:
                self._log(f"refused after the clean-up: {shape(target)}")
                return message(503, "proxy: refused, not sent: the run is over and was cleaned up")
            self._running += 1
        try:
            return self._handle(method, target, authorization, raw, sent or {})
        finally:
            with self._gate:
                self._running -= 1
                self._gate.notify_all()

    def _handle(self, method: str, target: str, authorization: list[str], raw: bytes,
                sent: dict[str, list[str]]) -> Answer:
        name = method if method in ("GET", "POST", "PUT", "DELETE") else "OTHER"
        where = f"{name} {shape(target)}"
        try:
            answer = self._forward(method, target, authorization, raw, sent)
        except (Refused, Forbidden) as e:
            reason = str(e)
            self._log(f"refused {where}: {'not allowed' if '/' in reason else reason}")
            return message(getattr(e, "status", 403), f"proxy: refused, not sent: {reason}")
        except httpx.HTTPError:  # its text holds the address of the site
            self._log(f"{where} -> no answer from the site")
            return message(502, "proxy: the connection to the site failed")
        except Exception as e:  # never the text: it may hold content
            self._log(f"{where} -> proxy error {type(e).__name__}")
            return message(502, "proxy: internal error")
        self._log(f"{where} -> {answer.status}")
        return answer

    def _forward(self, method: str, target: str, authorization: list[str], raw: bytes,
                 sent: dict[str, list[str]]) -> Answer:
        path, _, query = target.partition("?")
        if "#" in target or not path.startswith("/"):
            raise Refused("the address is not a plain path")
        params = read_params(query)
        upload = method == "POST" and bool(UPLOAD_PATH.fullmatch(path))
        body, files = read_upload(raw, sent) if upload else (read_body(method, raw), [])
        if len(authorization) > 1:
            raise Refused("two logins")
        gateway = path.startswith("/ex/")
        if gateway or path in (AUTHORIZE, TOKEN, RESOURCES, TENANT):
            if not self._app:
                raise Refused("no OAuth app is set")
            if not gateway:
                return self._sign_in(method, path, params, body, authorization)
            if not path.startswith(self.guard.gateway + "/"):
                raise Refused("this is not the gateway of the test site")
            path = path[len(self.guard.gateway):]
        with self._rules:
            if not upload:
                params, body = self.guard.admit(method, path, params, body)
            elif params:
                raise Refused("an upload takes no parameters")
            else:
                self.guard.check_upload(path, files)
        login = self._bearer(authorization) if gateway else self._client_login(authorization)
        if (method, path) == ("GET", f"{API}/project/search"):
            return self._projects(params, login)
        self._check_targets(method, path, body, as_the_proxy=login.own)
        create = method == "POST" and path in (f"{API}/issue", f"{API}/issue/bulk")
        if create:
            count = len(body.get("issueUpdates", [body]))
            with self._rules:
                if self._made + count > self.max_issues:
                    raise Refused(f"a run may create at most {self.max_issues} issues")
                self._made += count
        try:
            upstream = self._upstream(method, path, params, body, login)
        except httpx.HTTPError:
            self._lost = self._lost or create
            raise
        self._lost = self._lost or (create and upstream.status_code >= 500)
        return self._answer(method, path, params, body, upstream)

    # ---------------------------------------------------------------- signing in
    def _sign_in(self, method: str, path: str, params: dict[str, str], body: Any, authorization: list[str]) -> Answer:
        assert self._app
        if (path == TOKEN) != (method == "POST") or method not in ("GET", "POST") or (path != AUTHORIZE and params):
            raise Refused("this is not how a sign-in goes")
        if path == TENANT:
            return Answer(200, json.dumps({"cloudId": self.guard.cloud_id}).encode())
        if path == RESOURCES:
            return self._sites(self._bearer(authorization))
        if path == AUTHORIZE:  # only the browser goes there
            self.guard.check_authorize(params)
            asked = urlencode(params | {"client_id": self._app[0]}, quote_via=quote)
            return Answer(302, headers={"Location": f"{self._auth_server}{AUTHORIZE}?{asked}"})
        self.guard.check_token_request(body)
        real = body | {"client_id": self._app[0]}
        if body["client_secret"] == APP_SECRET:
            real["client_secret"] = self._app[1]
        refreshed = self._real(body["refresh_token"]) if "refresh_token" in body else None
        if refreshed:
            real["refresh_token"] = refreshed.token
        r = self._send("POST", self._auth_server + TOKEN, None, real)
        try:
            tokens = r.json()
        except ValueError:
            tokens = None
        if not isinstance(tokens, dict):
            return message(r.status_code if r.status_code >= 400 else 502, "proxy: the answer was not JSON and is not passed on")
        if r.status_code != 200:
            return Answer(r.status_code, json.dumps({k: str(v) for k, v in tokens.items()
                                                     if k in ("error", "error_description")}).encode())
        with self._rules:
            self.guard.hidden |= {str(tokens[n]) for n in ("access_token", "refresh_token") if n in tokens}
        own = refreshed.own if refreshed else self._is_mine(str(tokens.get("access_token")))
        shown = {k: v if k in ("expires_in", "scope", "token_type") else "not shown" for k, v in tokens.items()}
        for name, kind in (("access_token", "access"), ("refresh_token", "refresh")):
            if name in tokens:
                with self._rules:
                    shown[name] = f"story-{kind}-{len(self._tokens) + 1}"
                    self._tokens[shown[name]] = Real(str(tokens[name]), own)
        return Answer(200, json.dumps(shown).encode())

    def _is_mine(self, token: str) -> bool:
        """Did the proxy's own user sign in? Without the scope for it nobody knows, so: no."""
        r = self._upstream("GET", f"{API}/myself", {}, None, self._through_the_gateway(Real(token, False)))
        return r.status_code == 200 and r.json().get("accountId") == self._account

    def _real(self, placeholder: str) -> Real:
        if placeholder == MADE_UP:
            return Real(MADE_UP, False)
        if placeholder not in self._tokens:
            raise Refused("this token was not given by the proxy")
        return self._tokens[placeholder]

    def _through_the_gateway(self, login: Real | None) -> Way:
        return Way(self._api_server + self.guard.gateway, f"Bearer {login.token}" if login else None, bool(login and login.own))

    def _bearer(self, authorization: list[str]) -> Way:
        if not authorization:
            return self._through_the_gateway(None)
        scheme, _, credential = authorization[0].partition(" ")
        if scheme.lower() != "bearer":
            raise Refused("only a login of a user goes to Atlassian's servers")
        return self._through_the_gateway(self._real(credential))

    def _sites(self, login: Way) -> Answer:
        """The sites of the login: of them the test site alone, without its name and address."""
        r = self._send("GET", self._api_server + RESOURCES, login.authorization, None)
        if r.status_code != 200:
            return self._answer("GET", RESOURCES, {}, None, r)
        listed = [{"id": s["id"], "url": self.url if s.get("url") == self.site else "https://another-address.invalid",
                   "name": "test site", "scopes": s.get("scopes", [])} for s in r.json() if s.get("id") == self.guard.cloud_id]
        return Answer(200, json.dumps(listed).encode())

    def _client_login(self, authorization: list[str]) -> Way:
        """The real login for the placeholder; anything else as it is."""
        if not authorization:
            return Way(self.site, None, False)
        scheme, _, credential = authorization[0].partition(" ")
        try:
            token = base64.b64decode(credential, validate=True).decode().partition(":")[2]
        except ValueError:
            token = ""
        mine = scheme.lower() == "basic" and token == PLACEHOLDER
        return self._self if mine else Way(self.site, authorization[0], False)

    def _upstream(self, method: str, path: str, params: dict[str, str], body: Any, login: Way) -> httpx.Response:
        url = login.base + path + ("?" + urlencode(params, quote_via=quote) if params else "")
        return self._send(method, url, login.authorization, body)

    def _send(self, method: str, url: str, authorization: str | None, body: Any) -> httpx.Response:
        """The only way out."""
        self.guard.check_exit(url, authorization)
        headers = {"Accept": "application/json", "Accept-Encoding": "gzip"}
        if authorization:
            headers["Authorization"] = authorization
        if self.host in LOOPBACK and url.endswith(TOKEN):
            headers["X-Mock-Strict"] = "false"  # the mock does not know the parameters that a probe tries out
        content = None
        if DOWNLOAD.search(url.partition("?")[0]):
            headers["Accept"] = "*/*"
        if isinstance(body, Upload):
            content, headers["Content-Type"] = body.raw, body.content_type
            if body.check is not None:  # never added by the proxy
                headers["X-Atlassian-Token"] = body.check
        elif body is not None:
            content, headers["Content-Type"] = json.dumps(body).encode(), "application/json"
        with self._slots, self._http.stream(method, url, content=content, headers=headers) as r:
            data = bytearray()
            for chunk in r.iter_bytes():
                data += chunk
                if len(data) > MAX_ANSWER:
                    raise Refused("the site's answer is too large", 502)
            kept = {k: v for k, v in r.headers.items() if k.lower() not in ("content-encoding", "content-length",
                                                                            "transfer-encoding")}
            return httpx.Response(r.status_code, headers=kept, content=bytes(data))

    def _own(self, method: str, path: str, params: dict[str, str] | None = None, body: Any = None) -> httpx.Response:
        """A read, a delete or a change of an issue of this run, by the proxy itself with its login."""
        return self._upstream(method, path, params or {}, body, self._self)

    # ---------------------------------------------------------------- where the issues are now
    def _foreign(self, project: Any) -> bool:
        if not isinstance(project, dict):
            return False
        return (("id" in project and str(project["id"]) != self.guard.project_id)
                or ("key" in project and project["key"] != self.project))

    def _verify(self, ids: list[str], must_be_there: bool) -> None:
        """An issue can have been moved since it was created or listed."""
        ids = list(dict.fromkeys(ids))
        for start in range(0, len(ids), BATCH):
            batch = ids[start:start + BATCH]
            r = self._own("POST", f"{API}/issue/bulkfetch", body={"issueIdsOrKeys": batch, "fields": ["project"]})
            if r.status_code != 200:
                raise Refused("it cannot be checked that the issues are still in the test project",
                              r.status_code if r.status_code == 429 else 502)
            found: set[str] = set()
            for issue in r.json()["issues"]:
                project = issue.get("fields", {}).get("project")
                if not project or self._foreign(project):
                    raise Refused("an issue is no longer in the test project")
                found |= {str(issue.get("id")), str(issue.get("key"))}
            if must_be_there and not set(batch) <= found:
                raise Refused("it cannot be checked that the issue is still in the test project")

    def _check_targets(self, method: str, path: str, body: Any, as_the_proxy: bool) -> None:
        """A read may go on for an issue that is gone, if the client logs in as the proxy does: then it is gone for
        the client too. Everything else needs to see the issue in the test project."""
        if path in BULKFETCHES:
            self._verify(body["issueIdsOrKeys"], must_be_there=not as_the_proxy)
            return
        named = [m.group(1)] if (m := re.fullmatch(rf"{API}/issue/(?!bulk$)([^/]+)(/\w+)?", path)) else []
        writes_fields = (method, path) in (("POST", f"{API}/issue"), ("POST", f"{API}/issue/bulk"))
        if writes_fields or (method == "PUT" and named):
            for update in body.get("issueUpdates", [body]):
                named += (update.get("fields", {}).get("parent") or {}).values()
        if named:
            self._verify(named, must_be_there=method != "GET" or not as_the_proxy)
        if method == "DELETE" and named:
            self._check_delete(named[0])

    def _check_delete(self, issue: str) -> None:
        """A delete takes the subtasks along and changes the children of an epic: all of them must be of this run."""
        r = self._own("GET", f"{API}/issue/{issue}", {"fields": "project,issuetype,subtasks"})
        if r.status_code != 200:
            raise Refused("it cannot be checked what a delete would change")
        fields = r.json().get("fields", {})
        if self._foreign(fields.get("project")):
            raise Refused("an issue is no longer in the test project")
        children = [str(s["id"]) for s in fields.get("subtasks") or []]  # does not lag behind
        try:
            children += self._search(f"parent = {int(r.json()['id'])}")  # also the children of an epic
        except (Refused, httpx.HTTPError):
            if (fields.get("issuetype") or {}).get("hierarchyLevel", 1) > 0:
                raise Refused("it cannot be checked what a delete would change") from None
        if not set(children) <= self.guard.issues:
            raise Refused("a delete would change an issue that this run did not create")

    def _search(self, jql: str) -> list[str]:
        """The ids of a search of the proxy itself; they are not passed on."""
        found, token = [], None
        while True:
            body = {"jql": jql, "maxResults": 1000, "fields": ["id"]} | ({"nextPageToken": token} if token else {})
            r = self._own("POST", f"{API}/search/jql", body=body)
            if r.status_code != 200:
                raise Refused("it cannot be searched")
            found += [str(i["id"]) for i in r.json()["issues"]]
            token = r.json().get("nextPageToken")
            if not token:
                return found

    # ---------------------------------------------------------------- answers
    def _answer(self, method: str, path: str, params: dict[str, str], body: Any, r: httpx.Response) -> Answer:
        headers = {k: v for k, v in r.headers.items() if PASSED_ON.fullmatch(k.lower())}
        if 300 <= r.status_code < 400:
            return message(502, "proxy: the site answered with a redirect, which is not followed")
        if method == "GET" and DOWNLOAD.fullmatch(path) and r.status_code in (200, 206):  # bytes of the run's own file
            return Answer(r.status_code, r.content,
                          headers | {k: v for k, v in r.headers.items() if k.lower() in FILE_HEADERS})
        if not r.content:
            return Answer(r.status_code, b"", headers)
        if r.status_code == 401 and r.content.strip() == NOT_LOGGED_IN:
            return Answer(401, NOT_LOGGED_IN, headers)
        try:
            data = r.json()
        except (ValueError, RecursionError):
            status = 502 if r.status_code < 400 else r.status_code
            return message(status, "proxy: the site's answer was not JSON and is not passed on", headers)
        self._check_answer(method, path, params, body, r.status_code, data)
        if r.status_code == 200:
            data = self._of_the_project(path, data)
        with self._rules:
            self.guard.learn(method, path, params, body, r.status_code, data)
        return Answer(r.status_code, json.dumps(self._clean(data)).encode(), headers)

    def _check_answer(self, method: str, path: str, params: dict[str, str], body: Any, status: int, data: Any) -> None:
        if status != 200 or not isinstance(data, dict):
            return
        for issue in data.get("issues", [data]):
            if isinstance(issue, dict) and self._foreign((issue.get("fields") or {}).get("project")):
                raise Refused("the answer held an issue of another project")
        if path == f"{API}/search/jql":
            # a search can lag behind a move: before anything of an issue is passed on, see where it is now
            sent = params if method == "GET" else body
            wanted = sent.get("fields") or []
            wanted = wanted.split(",") if isinstance(wanted, str) else wanted
            if set(wanted) - {"id", "key"} or sent.get("expand") or sent.get("properties"):
                self._verify([str(i["id"]) for i in data.get("issues", [])], must_be_there=False)

    def _of_the_project(self, path: str, data: Any) -> Any:
        """A board can show several projects, and a board shows sprints that started on others."""
        if not isinstance(data, dict) or not isinstance(data.get("values"), list):
            return data
        if path == f"{AGILE}/board":
            keep = [b for b in data["values"] if (b.get("location") or {}).get("projectKey") == self.project]
        elif m := re.fullmatch(rf"{AGILE}/board/(\d+)/sprint", path):
            with self._rules:
                boards = self.guard.boards | {m.group(1)}
            keep = [s for s in data["values"] if str(s.get("originBoardId")) in boards]
        else:
            return data
        return data | {"values": keep}

    def _projects(self, params: dict[str, str], login: Way) -> Answer:
        """The list of projects, with the test project alone: the others are content of the site."""
        r = self._upstream("GET", f"{API}/project/search", {"id": self.guard.project_id}, None, login)
        if r.status_code != 200:
            return self._answer("GET", "", {}, None, r)
        start, size = max(0, int(params.get("startAt", 0))), max(0, int(params.get("maxResults", 50)))
        asked = (params.get("keys", self.project).split(","), params.get("id", self.guard.project_id).split(","))
        found = [{k: v for k, v in p.items() if k in PROJECT_MEMBERS} for p in r.json()["values"]
                 if str(p.get("id")) == self.guard.project_id]
        values = found if self.project in asked[0] and self.guard.project_id in asked[1] else []
        page = {"startAt": start, "maxResults": size, "total": len(values), "isLast": True, "values": values[start:][:size]}
        headers = {k: v for k, v in r.headers.items() if PASSED_ON.fullmatch(k.lower())}
        return Answer(200, json.dumps(self._clean(page)).encode(), headers)

    def _clean(self, value: Any) -> Any:
        """Without addresses and pictures of people, what belongs to other projects, and the address of the site."""
        if isinstance(value, list):
            return [self._clean(v) for v in value if not self._scoped_elsewhere(v)]
        if isinstance(value, str):
            value = value.replace(self._api_server + "/ex/", self.url + "/ex/").replace(self.site, self.url)
            return value.replace(self.host, "site.invalid") if self.host not in LOOPBACK else value
        if not isinstance(value, dict):
            return value

        def foreign(stub: Any) -> bool:
            return isinstance(stub, dict) and "key" in stub and not str(stub["key"]).startswith(self.project + "-")

        out = {}
        for k, v in value.items():
            if k in ("emailAddress", "avatarUrls") or (k in ("parent", "inwardIssue", "outwardIssue") and foreign(v)):
                continue
            if k == "subtasks" and isinstance(v, list):
                v = [s for s in v if not foreign(s)]
            if k == "issuelinks" and isinstance(v, list):
                v = [s for s in v if not any(foreign(s.get(end)) for end in ("inwardIssue", "outwardIssue"))]
            out[k] = self._clean(v)
        return out

    def _scoped_elsewhere(self, entry: Any) -> bool:
        """A field, issue type or status that a team-managed project made for itself."""
        scope = entry.get("scope") if isinstance(entry, dict) else None
        project = scope.get("project") if isinstance(scope, dict) else None
        return bool(project) and self._foreign(project)

    # ---------------------------------------------------------------- the issues of the run
    def _call(self, method: str, path: str, params: dict[str, str] | None = None, body: Any = None) -> tuple[int, Any]:
        """A request of the proxy that changes something: through the same rules as a client's."""
        target = path + ("?" + urlencode(params) if params else "")
        login = "Basic " + base64.b64encode(f"{STORY_EMAIL}:{PLACEHOLDER}".encode()).decode()
        a = self._handle(method, target, [login], b"" if body is None else json.dumps(body).encode(), {})
        return a.status, json.loads(a.content) if a.content else None

    def _new(self, summary: str, issuetype: str, labels: tuple[str, ...] = (), **more: Any) -> str:
        fields = {"project": {"key": self.project}, "issuetype": {"name": issuetype}, "summary": summary,
                  "labels": [LABEL, self.run_label, *labels], **more}
        status, answer = self._call("POST", f"{API}/issue", body={"fields": fields})
        optional = {"priority", "duedate", "description", self.points_field} & set(more)
        if status == 400 and optional:  # a project without such a field
            for name in optional:
                del fields[name]
            status, answer = self._call("POST", f"{API}/issue", body={"fields": fields})
        if status != 201:
            raise RuntimeError(f"an issue for the stories could not be created (HTTP {status}, type {issuetype})")
        return answer["key"]

    def _prove_delete(self) -> None:
        """One issue, created and deleted, before any other: a user who may not delete would leave everything behind."""
        canary = self._new("duckdb-jira: can the run clean up?", "Task")
        status, _ = self._call("DELETE", f"{API}/issue/{canary}", {"deleteSubtasks": "true"})
        ids = set(self.guard.issues)
        if status != 204:
            self.guard.issues -= ids  # it cannot be deleted: nothing to try again
            raise CannotCleanUp(f"HTTP {status} on deleting a test issue: 1 issue is left in the project, "
                                "nothing else was created")
        self.guard.issues -= ids

    def _seed(self) -> None:
        """The issues that the reading stories need."""
        def text(words: str) -> dict[str, Any]:
            return {"type": "doc", "version": 1,
                    "content": [{"type": "paragraph", "content": [{"type": "text", "text": words}]}]}

        high = {"priority": {"name": "High"}}
        epic = self._new("Story data: remote maintenance", "Epic")
        parent = {"parent": {"key": epic}}
        points = {self.points_field: 3} if self.points_field else {}
        made = [self._new(f"Story data: {what}", kind, labels, **more) for what, kind, labels, more in (
            ("remote access", "Story", (), parent | points),
            ("seal life", "Story", ("leak",), parent | {"description": text("Show the remaining seal life.")}),
            ("alarm by text message", "Story", (), parent),
            ("seal leaks above 8 bar", "Bug", ("leak",), high),
            ("pump restarts after power loss", "Bug", (), high),
            ("display shows a wrong value", "Bug", (), {"duedate": "2026-12-31"}),
            ("vibration", "Bug", ("leak",), {}),
            ("order new seals", "Task", (), {}),
            ("calibrate the sensor", "Task", (), high),
            ("update the manual", "Task", (), {}),
            ("call the customer", "Task", (), {}))]
        for number, category in ((0, "done"), (3, "done"), (7, "done"), (1, "indeterminate"), (4, "indeterminate")):
            url = f"{API}/issue/{made[number]}/transitions"
            _, offered = self._call("GET", url)
            wanted = next((t["id"] for t in (offered or {}).get("transitions", [])
                           if t["to"].get("statusCategory", {}).get("key") == category), None)
            if wanted is None or self._call("POST", url, body={"transition": {"id": wanted}})[0] != 204:
                self._log("a story issue could not be moved to another status")
        for number in (0, 3, 4):
            url = f"{API}/issue/{made[number]}/comment"
            if self._call("POST", url, body={"body": text("Checked.")})[0] != 201:
                self._log("a comment for the stories could not be added")
        for number in (3, 7):
            url = f"{API}/issue/{made[number]}/worklog"
            if self._call("POST", url, {"notifyUsers": "false"}, {"timeSpentSeconds": 3600})[0] != 201:
                self._log("a worklog for the stories could not be added")
        # An open issue waits for an open one; Jira calls the source of a link inwardIssue (J-53). With the proxy's own
        # request, as a client may not link: both issues were made above.
        waits = {"type": {"name": "Blocks"}, "inwardIssue": {"key": made[8]}, "outwardIssue": {"key": made[9]}}
        if self._own("POST", f"{API}/issueLink", body=waits).status_code != 201:
            self._log("a link for the stories could not be made")

        self._into_a_sprint([made[number] for number in (0, 1, 3)])

    def _into_a_sprint(self, issues: list[str]) -> None:
        """With the proxy's own requests: a client may not, as the guard does not know whose sprint a number is."""
        boards = self._own("GET", f"{AGILE}/board", {"projectKeyOrId": self.project})
        for board in boards.json().get("values", []) if boards.status_code == 200 else []:
            if (board.get("location") or {}).get("projectKey") != self.project:
                continue
            sprints = self._own("GET", f"{AGILE}/board/{board['id']}/sprint")
            sprint = next((s["id"] for s in (sprints.json().get("values", []) if sprints.status_code == 200 else [])
                           if s.get("originBoardId") == board["id"] and s.get("state") != "closed"), None)
            if sprint is not None and self.sprint_field:
                for issue in issues:
                    r = self._own("PUT", f"{API}/issue/{issue}", {"notifyUsers": "false"}, {"fields": {self.sprint_field: sprint}})
                    if r.status_code != 204:
                        self._log(f"a story issue could not be put into a sprint (HTTP {r.status_code})")
                return
        self._log("no sprint for the story issues")

    def _delete(self, issue: str) -> bool:
        """True if the issue is gone. Never one that was moved, or that has others' issues below it."""
        try:
            r = self._own("GET", f"{API}/issue/{issue}", {"fields": "project"})
            if r.status_code == 404:
                return True
            if r.status_code != 200 or self._foreign(r.json().get("fields", {}).get("project")):
                return False
            self._check_delete(issue)
            return self._own("DELETE", f"{API}/issue/{issue}", {"deleteSubtasks": "true"}).status_code in (204, 404)
        except Exception as e:  # carry on with the others
            self._log(f"cleanup: one issue failed ({type(e).__name__})")
            return False

    def _delete_all(self, ids: list[str]) -> set[str]:
        """What is left. A second round for what failed: an epic may have had to wait for its children."""
        for _ in range(2):
            with ThreadPoolExecutor(self.streams) as pool:
                ids = [i for i, gone in zip(ids, pool.map(self._delete, ids)) if not gone]
        return set(ids)

    def cleanup(self) -> int:
        """Refuses all further requests, then removes what the run created; returns how many issues are left."""
        with self._gate:
            self._closed = True
            self._gate.wait_for(lambda: self._running == 0, timeout=210)
        ids = sorted((i for i in list(self.guard.issues) if i.isdigit()), key=int, reverse=True)
        left = self._delete_all(ids)
        self.complete = False
        for attempt in range(4 if self._lost else 1):  # a search shows a new issue only after a while
            if attempt:
                time.sleep(3)
            try:
                run = f'project = {self.guard.project_id} AND labels = "{self.run_label}"'
                found = [i for i in self._search(run) if i not in ids]
            except Exception:
                self._log("cleanup: could not search for issues whose answer was lost")
                break
            self.complete = True
            if found:
                self.guard.issues |= set(found)
                left |= self._delete_all(found)
                ids += found
        if left:
            self._log(f"cleanup: {len(left)} issue(s) left, they carry the label {self.run_label}")
        return len(left)


class _Server(ThreadingHTTPServer):
    daemon_threads = True
    proxy: Proxy

    def handle_error(self, request, client_address) -> None:
        self.proxy._log(f"proxy: a connection failed ({type(sys.exc_info()[1]).__name__})")


class _Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    timeout = 60
    server: _Server

    def __getattr__(self, name: str) -> Any:
        if name.startswith("do_"):  # every method, so that none is answered by the library with its own words
            return self._serve
        raise AttributeError(name)

    def log_message(self, *args: Any) -> None:
        pass  # it would log the request line, with its query

    def _serve(self) -> None:
        # not self.path: the library rewrites a leading "//"
        words = self.requestline.split()
        target = words[1] if len(words) > 1 else ""
        lengths = self.headers.get_all("Content-Length") or []
        if ("Transfer-Encoding" in self.headers or len(lengths) > 1
                or (lengths and not re.fullmatch(r"[0-9]{1,12}", lengths[0].strip()))):
            return self._reply(message(400, "proxy: refused, not sent: the length of the body is in doubt"), close=True)
        length = int(lengths[0]) if lengths else 0
        upload = self.command == "POST" and UPLOAD_PATH.fullmatch(target.partition("?")[0])
        if length > (MAX_UPLOAD + (64 << 10) if upload else MAX_BODY):
            return self._reply(message(413, "proxy: refused, not sent: the body is too large"), close=True)
        raw = self.rfile.read(length)
        if len(raw) != length:
            return self._reply(message(400, "proxy: refused, not sent: the body is incomplete"), close=True)
        own = f":{self.server.server_address[1]}"
        if self.headers.get_all("Host") not in (["127.0.0.1" + own], ["localhost" + own]):
            return self._reply(message(403, "proxy: refused, not sent: this is not the proxy's address"), close=True)
        sent = {name: self.headers.get_all(name) or [] for name in ("Content-Type", "X-Atlassian-Token")}
        self._reply(self.server.proxy.handle(self.command, target, self.headers.get_all("Authorization") or [], raw, sent))

    def _reply(self, a: Answer, close: bool = False) -> None:
        self.send_response(a.status)
        for name, value in a.headers.items():
            self.send_header(name, value)
        if a.content and not any(name.lower() == "content-type" for name in a.headers):
            self.send_header("Content-Type", "application/json;charset=UTF-8")
        if a.status != 204:
            self.send_header("Content-Length", str(len(a.content)))
        if close:
            self.send_header("Connection", "close")
            self.close_connection = True
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(a.content)


def main(argv: list[str] | None = None, credentials: dict[str, str] | None = None) -> int:
    argv = list(sys.argv[1:] if argv is None else argv)
    command = []
    if "--" in argv:
        argv, command = argv[:argv.index("--")], argv[argv.index("--") + 1:]
    p = argparse.ArgumentParser(description="a guarded proxy to the test project of a Jira site")
    p.add_argument("--port", type=int, default=0)
    p.add_argument("--streams", type=int, default=2, choices=range(1, 9), help="requests to the site at a time")
    p.add_argument("--no-seed", action="store_true", help="create no issues for the reading stories")
    p.add_argument("--max-issues", type=int, default=300, help="issues that the run may create in all")
    args = p.parse_args(argv)
    c = credentials or site_credentials()
    proxy = Proxy(c["URL"], c["EMAIL"], c["API_TOKEN"], c["PROJECT"], streams=args.streams, port=args.port,
                  max_issues=args.max_issues, app=(c.get("CLIENT_ID", ""), c.get("CLIENT_SECRET", "")))
    signals = (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)

    def interrupt(*_: Any) -> None:
        for s in signals:
            signal.signal(s, signal.SIG_IGN)  # a second one must not stop the clean-up
        raise KeyboardInterrupt

    previous = {}
    if threading.current_thread() is threading.main_thread():
        previous = {s: signal.signal(s, interrupt) for s in signals}
    status, started = 0, False
    try:
        proxy.start(seed=not args.no_seed)
        started = True
        if command:
            env = {k: v for k, v in os.environ.items() if not k.startswith("JIRA_")} | proxy.env()
            status = subprocess.run(command, env=env).returncode
        else:
            print("".join(f"export {k}='{v}'\n" for k, v in proxy.env().items()), end="", flush=True)
            threading.Event().wait()
    except KeyboardInterrupt:
        status = 0 if started and not command else 130
    except httpx.HTTPError as e:  # its text holds the address of the site
        print(f"proxy: the site cannot be reached ({type(e).__name__})", file=sys.stderr)
        status = 1
    except (CannotCleanUp, RuntimeError) as e:
        print(f"proxy: {e}", file=sys.stderr)
        status = 1
    finally:
        for s in previous:
            signal.signal(s, signal.SIG_IGN)  # a second Ctrl-C must not stop the clean-up
        if started:
            left = proxy.cleanup()
            if left or not proxy.complete:
                status = status or 1
        proxy.close()
        for s, handler in previous.items():
            signal.signal(s, handler)
    return status


if __name__ == "__main__":
    sys.exit(main())
