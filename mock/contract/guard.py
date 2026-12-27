"""What may be sent to a real site.

The test user has full rights there, so the limits are enforced here, before a request leaves: writes only in the test
project and only on records of this run, searches only inside the test project, and none of the endpoints that change
users, permissions, schemes, fields or settings.

Two modes. The contract suite writes its requests itself and also sends wrong ones on purpose, to see what Jira says.
`strict` is for the proxy, whose client is the code under test: exact paths, parameters and members, only issues and
boards that an earlier answer has shown, and a JQL that the guard has read and written anew.
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from typing import Any, Iterator
from urllib.parse import urlsplit

from mock_jira.jql_parse import RESERVED, Clause, Group, Query, Value, parse

LABEL = "duckdb-jira-test"
API = "/rest/api/3"
AGILE = "/rest/agile/1.0"

# GET endpoints that show configuration, not records
CONFIGURATION = rf"{API}/(myself|serverInfo|field|status|priority|resolution|issuetype)"
SEARCHES = (f"{API}/search/jql", f"{API}/search/approximate-count")
PLAIN_PATH = re.compile(r"(/[A-Za-z0-9_][A-Za-z0-9._-]*)+")  # no escapes, no empty, "." or ".." parts

# strict: parameters and members of each kind of request; anything else is refused
PAGED = ("startAt", "maxResults")
SEARCH_MEMBERS = {"jql", "nextPageToken", "maxResults", "fields", "expand", "properties", "fieldsByKeys", "failFast",
                  "reconcileIssues"}
FETCH_MEMBERS = ("issueIdsOrKeys", "fields", "expand", "properties", "fieldsByKeys")
CHANGELOG_MEMBERS = ("issueIdsOrKeys", "fieldIds", "maxResults", "nextPageToken")
# strict: the fields that may be written. The others can point at other people, projects, boards or issues.
TEXTS = {"summary", "duedate"}
DOCUMENTS = {"description", "environment"}
NAMED = {"issuetype", "priority", "resolution"}
NAMED_LISTS = {"components", "fixVersions", "versions"}
# Signing in as a user. Besides the site, a request may go to these two servers of Atlassian and to no other.
AUTH_SERVER, API_SERVER = "https://auth.atlassian.com", "https://api.atlassian.com"
AUTHORIZE, TOKEN, RESOURCES, TENANT = "/authorize", "/oauth/token", "/oauth/token/accessible-resources", "/_edge/tenant_info"
APP, APP_SECRET = "story-app", "story-app-secret"  # what a client knows of the app
MADE_UP = "made-up"  # the one wrong token or secret that a client may send, to see the answer
LOGIN_SCOPES = {"read:jira-work", "read:jira-user", "write:jira-work", "read:board-scope:jira-software",
                "read:sprint:jira-software", "read:project:jira", "offline_access"}
LOOPBACK = ("127.0.0.1", "localhost", "::1")
UUID = re.compile(r"[0-9a-fA-F]{8}(-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}")
MAX_JQL = 20000
MAX_BULK = 50
MAX_IDS = 1000
MAX_UPLOAD = 8 << 20  # bytes of the files of one request


class Forbidden(Exception):
    """Something that must not be done on a real site."""


def servers_of(site: str) -> tuple[str, str]:
    """Where one signs in, and where the requests of that login go. A mock on this computer is both, as for the extension."""
    parts = urlsplit(site)
    return (site, site) if parts.scheme == "http" and parts.hostname in LOOPBACK else (AUTH_SERVER, API_SERVER)


@dataclass
class Guard:
    project: str
    run_label: str
    issues: set[str] = field(default_factory=set)  # ids and keys that this run created
    attachments: set[str] = field(default_factory=set)  # ids of files that this run uploaded
    strict: bool = False
    project_id: str | None = None
    listed: set[str] = field(default_factory=set)  # ids and keys that a search has shown
    boards: set[str] = field(default_factory=set)
    number_fields: set[str] = field(default_factory=set)  # custom fields that take a plain number, such as story points
    search_tokens: dict[str, str] = field(default_factory=dict)  # page token of a search -> its JQL
    changelog_tokens: set[str] = field(default_factory=set)
    site: str = ""
    cloud_id: str | None = None  # None: nobody signs in
    hidden: set[str] = field(default_factory=set)  # the real tokens of logins; they go to Atlassian's servers alone

    def scope(self, jql: str) -> str:
        """The JQL limited to the test project."""
        where, order, by = jql.partition("ORDER BY")
        return f"{self._prefix()}({where.strip()}){' ' + order + by if order else ''}"

    # ---------------------------------------------------------------- decide
    def check(self, method: str, path: str, params: dict[str, Any], body: Any) -> None:
        self.admit(method, path, params, body)

    def check_upload(self, path: str, files: list[tuple[str, bytes]]) -> None:
        """Files go to an issue of this run and nowhere else."""
        m = re.fullmatch(rf"{API}/issue/([^/]+)/attachments", path)
        if not m or m.group(1) not in self.issues:
            self._refuse("files go to issues of this run only")
        if not files or sum(len(content) for _, content in files) > MAX_UPLOAD:
            self._refuse("no file, or too many bytes for a test")

    def admit(self, method: str, path: str, params: dict[str, Any], body: Any) -> tuple[dict[str, Any], Any]:
        """The parameters and body to send, or Forbidden. In strict mode the JQL is the one that the guard wrote."""
        try:
            if (method not in ("GET", "POST", "PUT", "DELETE") or not PLAIN_PATH.fullmatch(path)
                    or not (body is None or isinstance(body, dict))):
                self._refuse("this method, path or body is not allowed")
            if path in SEARCHES or (path == f"{API}/search" and not self.strict):
                return self._search(method, path, params, body)
            if self.strict:
                if method in ("GET", "DELETE") and body is not None:
                    self._refuse("a GET or DELETE has no body")
                allowed = self._strict(method, path, params, body or {})
            else:
                allowed = self._contract(method, path, params, body or {})
        except Forbidden:
            raise
        except Exception:  # a shape that the rules did not foresee
            raise Forbidden("the request could not be understood") from None
        if not allowed:
            raise Forbidden(f"{method} {re.sub(r'[0-9]+', 'N', path)}: not allowed")
        return params, body

    def _refuse(self, reason: str) -> None:
        """Reasons are fixed texts: they reach logs, so they repeat nothing of the request."""
        raise Forbidden(reason)

    # ---------------------------------------------------------------- signing in
    @property
    def gateway(self) -> str:
        return f"/ex/jira/{self.cloud_id}"

    def check_exit(self, url: str, authorization: str | None) -> None:
        """The last look before a request leaves: is this address one of the three, and does it get this login?"""
        auth, api = servers_of(self.site)
        scheme, _, credential = (authorization or "").partition(" ")
        bearer = scheme.lower() == "bearer"
        path = url.partition("?")[0]
        if self.cloud_id and path == auth + TOKEN:
            allowed = authorization is None
        elif self.cloud_id and (path == api + RESOURCES
                                or path.startswith((f"{api}{self.gateway}{API}/", f"{api}{self.gateway}{AGILE}/"))):
            allowed = authorization is None or bearer
        elif path == self.site + TENANT:
            allowed = authorization is None
        else:
            allowed = path.startswith((f"{self.site}{API}/", f"{self.site}{AGILE}/")) and credential not in self.hidden
        if not allowed:
            self._refuse("this address may not be asked with this login")

    def check_authorize(self, params: dict[str, str]) -> None:
        fixed = {"audience": "api.atlassian.com", "client_id": APP, "response_type": "code", "prompt": "consent"}
        if (set(params) - {"code_challenge", "code_challenge_method"} != {*fixed, "scope", "redirect_uri", "state"}
                or any(params[k] != v for k, v in fixed.items())):
            self._refuse("this is not how a sign-in begins")
        if not re.fullmatch(r"http://(localhost|127\.0\.0\.1):[0-9]{1,5}/", params["redirect_uri"]):
            self._refuse("a sign-in ends on this computer")
        if not params["scope"].split() or not set(params["scope"].split()) <= LOGIN_SCOPES:
            self._refuse("a scope that the tests do not need")

    def check_token_request(self, body: Any) -> None:
        """An exchange of a code, or a refresh with a token that the proxy knows (it looks that up)."""
        members = {"authorization_code": {"code", "redirect_uri"}, "refresh_token": {"refresh_token"}}
        if not isinstance(body, dict) or not all(isinstance(v, str) for v in body.values()):
            self._refuse("the token request is no object of texts")
        wanted = members.get(body.get("grant_type", ""))
        if wanted is None or set(body) - {"code_verifier"} != {"grant_type", "client_id", "client_secret"} | wanted:
            self._refuse("this is no token request of the extension")
        if body["client_id"] != APP or body["client_secret"] not in (APP_SECRET, MADE_UP):
            self._refuse("this is not the placeholder of the app")

    # ---------------------------------------------------------------- searches
    def _search(self, method: str, path: str, params: dict[str, Any], body: Any) -> tuple[dict[str, Any], Any]:
        if method not in ("GET", "POST") or (method == "POST" and "jql" in params):
            self._refuse("a search takes its JQL in one place")
        count = path == f"{API}/search/approximate-count"
        if self.strict and ((count and method != "POST") or (method == "GET" and body is not None)
                            or (method == "POST" and params)):
            self._refuse("this is not how a search is asked")
        sent = params if method == "GET" else (body or {})
        jql = sent.get("jql", "")
        if not isinstance(jql, str):
            self._refuse("the JQL is no text")
        if not self.strict:
            self._contract_jql(jql)
            return params, body
        if set(sent) - ({"jql"} if count else SEARCH_MEMBERS):
            self._refuse("unknown member of a search")
        written = self.rewrite(jql)
        token = sent.get("nextPageToken")
        if token is not None and self.search_tokens.get(str(token)) != written:
            self._refuse("this page token was not given for this query")
        reconcile = sent.get("reconcileIssues") or []
        if isinstance(reconcile, str):
            reconcile = reconcile.split(",")
        if any(str(i) not in self.issues | self.listed for i in reconcile):
            self._refuse("only issues that were seen before can be reconciled")
        sent = sent | {"jql": written}
        return (sent, body) if method == "GET" else (params, sent)

    def rewrite(self, jql: str) -> str:
        """`project = <test project> AND (...)`, written from the parsed query.

        The parser is the mock's, not Jira's. So nothing of the client's text reaches the site: only names, operators
        and values, each written so that it can be read in one way only.
        """
        query = self._read(jql)
        if not self._has_project_term(query):
            self._refuse("the JQL needs 'project = <test project>' as a term of its outermost AND")
        order = ", ".join(_name(f) + (f" {d.upper()}" if d else "") for f, d in query.order)
        written = f"project = {self.project_id or _quote(self.project)} AND ({_write(query.where)})"
        return written + (f" ORDER BY {order}" if order else "")

    def _read(self, jql: str) -> Query:
        if len(jql) > MAX_JQL:
            self._refuse("the JQL is too long")
        try:
            query = parse(jql)
            if query.where is not None:
                _write(query.where)  # also refuses what is nested too deeply
        except Forbidden:
            raise
        except Exception:  # also of depth, or a broken \u escape
            raise Forbidden("the JQL cannot be read") from None
        if query.where is None:
            self._refuse("the JQL has no condition")
        return query

    def _has_project_term(self, query: Query) -> bool:
        if query.where is None:
            return False
        mine = {self.project.upper()} | ({self.project_id} if self.project_id else set())
        return any(isinstance(t, Clause) and t.field.lower() == "project" and t.operator in ("=", "in")
                   and all(not v.function and v.text.upper() in mine for v in t.values) for t in _conjuncts(query.where))

    def _contract_jql(self, jql: str) -> None:
        """A query that can be read has the project condition in it. One that cannot is one of the wrong ones that the
        contract suite sends: it must be what scope() makes."""
        try:
            limited = self._has_project_term(parse(jql))
        except Exception:
            limited = self._scoped(jql)
        if not limited:
            self._refuse("the JQL is not limited to the test project")

    def _scoped(self, jql: str) -> bool:
        """The parenthesis behind the project condition closes only at the end or before ORDER BY."""
        if not jql.startswith(self._prefix() + "("):
            return False
        rest = re.sub(r"\"(?:[^\"\\]|\\.)*\"|'(?:[^'\\]|\\.)*'", '""', jql[len(self._prefix()):])
        if set(rest.replace('""', "")) & {'"', "'"}:  # a quote that is not closed
            return False
        depth = 0
        for i, c in enumerate(rest):
            depth += (c == "(") - (c == ")")
            if depth == 0:
                return rest[i + 1:].strip() == "" or rest[i + 1:].lstrip().startswith("ORDER BY")
        return False

    def _prefix(self) -> str:
        return f'project = "{self.project}" AND '

    # ---------------------------------------------------------------- the contract suite
    def _contract(self, method: str, path: str, params: dict[str, Any], body: dict[str, Any]) -> bool:
        if method == "GET":
            if path == f"{API}/attachment/meta":
                return True
            if m := re.fullmatch(rf"{API}/attachment/(?:content/)?(\d+)", path):
                return m.group(1) in self.attachments
            if re.fullmatch(CONFIGURATION, path) or re.fullmatch(rf"{AGILE}/board/\d+/sprint", path):
                return True
            if path == f"{AGILE}/board":
                return params.get("projectKeyOrId") == self.project
            if m := re.fullmatch(rf"{API}/project/([^/]+)(/\w+)?", path):
                return m.group(1) == self.project
        if (method, path) == ("POST", f"{API}/jql/parse"):  # reads no issues
            return True
        if method == "POST" and path in (f"{API}/issue/bulkfetch", f"{API}/changelog/bulkfetch"):
            return set(body.get("issueIdsOrKeys", [])) <= self.issues
        if method == "POST" and path == f"{API}/issue":
            return self._own_create(body)
        if method == "POST" and path == f"{API}/issue/bulk":
            return all(self._own_create(u) for u in body["issueUpdates"])
        if (method, path) == ("POST", f"{API}/issueLink"):  # it shows up in both issues, so both are this run's
            return (set(body) == {"type", "inwardIssue", "outwardIssue"} and set(body["type"]) == {"name"}
                    and all(self._is_own(body[end]) for end in ("inwardIssue", "outwardIssue")))
        if m := re.fullmatch(rf"{API}/issue/([^/]+)(?:/(transitions|changelog|comment|worklog))?", path):
            sub = m.group(2)
            methods = {None: ("GET", "PUT", "DELETE"), "changelog": ("GET",)}.get(sub, ("GET", "POST"))
            if (method, sub) == ("POST", "worklog") and params.get("notifyUsers") != "false":
                return False
            if method == "PUT" and (params.get("notifyUsers") != "false" or set(body) - {"fields"}
                                    or not self._refers_to_own(body.get("fields", {}))):
                return False
            if (method, sub) == ("POST", "transitions") and (set(body) - {"transition", "fields"}
                                                             or not self._refers_to_own(body.get("fields", {}))):
                return False
            return m.group(1) in self.issues and method in methods and not self._names_a_user(body)
        return False

    def _refers_to_own(self, fields: dict[str, Any]) -> bool:
        """No move to a project, no link, and a parent only among the issues of this run."""
        if "project" in fields or "issuelinks" in fields:
            return False
        parent = fields.get("parent")
        return parent is None or self._is_own(parent)

    def _is_own(self, issue: dict[str, Any]) -> bool:
        return bool(issue) and set(issue) <= {"id", "key"} and set(issue.values()) <= self.issues

    def _own_create(self, update: dict[str, Any]) -> bool:
        fields = update.get("fields", {})
        labels = fields.get("labels", [])
        projects = [{"key": self.project}] + ([{"id": self.project_id}] if self.strict and self.project_id else [])
        others = {k: v for k, v in fields.items() if k != "project"}
        return (set(update) <= {"fields", "properties"} and fields.get("project") in projects and LABEL in labels
                and self.run_label in labels and self._refers_to_own(others) and not self._names_a_user(update))

    @staticmethod
    def _names_a_user(value: Any) -> bool:
        """Assignee, reporter, watcher or a mention."""
        if isinstance(value, dict):
            return (value.get("type") == "mention" or any(value.get(k) for k in ("accountId", "assignee", "reporter"))
                    or any(Guard._names_a_user(v) for v in value.values()))
        return isinstance(value, list) and any(Guard._names_a_user(v) for v in value)

    # ---------------------------------------------------------------- strict
    def _strict(self, method: str, path: str, params: dict[str, Any], body: dict[str, Any]) -> bool:
        def takes(*names: str) -> None:
            if set(params) - set(names):
                self._refuse("unknown query parameter")

        def members(*names: str) -> None:
            if set(body) - set(names):
                self._refuse("unknown member of the body")

        mine = (self.project, self.project_id)
        if method == "GET":
            if m := re.fullmatch(rf"{API}/attachment/content/(\d+)", path):
                takes("redirect")  # the other way is a redirect to another host
                return params.get("redirect") == "false" and m.group(1) in self.attachments
            if m := re.fullmatch(rf"{API}/attachment/(meta|\d+)", path):
                takes()
                return m.group(1) == "meta" or m.group(1) in self.attachments
            if re.fullmatch(CONFIGURATION, path):
                takes()
                return True
            if path in (f"{API}/priority/search", f"{API}/resolution/search"):
                takes(*PAGED, "id", "onlyDefault")
                return True
            if path == f"{API}/users/search":
                takes(*PAGED)
                return True
            if path == f"{API}/mypermissions":
                takes("permissions", "projectKey", "projectId")
                named = [(params[n], want) for n, want in zip(("projectKey", "projectId"), mine) if n in params]
                return bool(named) and all(got == want for got, want in named)
            if path == f"{API}/project/search":  # the proxy answers with the test project alone
                takes(*PAGED, "keys", "id", "orderBy", "expand", "query", "action", "status")
                return params.get("status", "live") in ("live", "live,archived")
            if m := re.fullmatch(rf"{API}/project/([^/]+)(?:/(versions|version|components|component|statuses))?", path):
                takes(*PAGED, "orderBy", "expand")
                return m.group(1) in mine
            if path == f"{AGILE}/board":
                takes(*PAGED, "projectKeyOrId", "type")
                return params.get("projectKeyOrId") in mine
            if m := re.fullmatch(rf"{AGILE}/board/(\d+)/sprint", path):
                takes(*PAGED, "state")
                return m.group(1) in self.boards
        if method == "POST":
            if path == f"{API}/jql/parse":  # reads no issues
                takes("validation")
                members("queries")
                queries = body.get("queries")
                return isinstance(queries, list) and all(isinstance(q, str) and len(q) <= MAX_JQL for q in queries)
            if path in (f"{API}/issue/bulkfetch", f"{API}/changelog/bulkfetch"):
                takes()
                members(*(CHANGELOG_MEMBERS if path == f"{API}/changelog/bulkfetch" else FETCH_MEMBERS))
                token = body.get("nextPageToken")
                if token is not None and token not in self.changelog_tokens:
                    self._refuse("this page token was not given by the site")
                return self._known(body.get("issueIdsOrKeys"))
            if path == f"{API}/issue":
                takes()
                return self._strict_create(body)
            if path == f"{API}/issue/bulk":
                takes()
                members("issueUpdates")
                updates = body.get("issueUpdates")
                return (isinstance(updates, list) and 0 < len(updates) <= MAX_BULK
                        and all(isinstance(u, dict) and self._strict_create(u) for u in updates))
        m = re.fullmatch(rf"{API}/issue/([^/]+)(?:/(transitions|changelog|comment|worklog))?", path)
        if not m:
            return False
        issue, sub = m.groups()
        if method == "GET":
            takes(*{None: ("fields", "expand", "properties"), "transitions": ("expand", "transitionId")}.get(
                sub, (*PAGED, "orderBy", "expand")))
            return issue in self.issues or issue in self.listed
        if issue not in self.issues or self._names_a_user(body):
            return False
        if (method, sub) == ("PUT", None):
            takes("notifyUsers", "returnIssue")
            members("fields", "properties")
            return params.get("notifyUsers") == "false" and self._writable(body.get("fields", {}), create=False)
        if (method, sub) == ("DELETE", None):
            takes("deleteSubtasks")
            return True
        if (method, sub) == ("POST", "transitions"):
            takes()
            members("transition", "fields")
            return (set(body.get("transition", {})) == {"id"} and set(body.get("fields", {})) <= {"resolution"}
                    and self._writable(body.get("fields", {}), create=False))
        if (method, sub) == ("POST", "comment"):
            takes()
            members("body", "properties")
            return "body" in body
        if (method, sub) == ("POST", "worklog"):
            takes("notifyUsers")
            members("comment", "started", "timeSpentSeconds", "properties")
            return params.get("notifyUsers") == "false"
        return False

    def _strict_create(self, update: dict[str, Any]) -> bool:
        return self._own_create(update) and self._writable(update["fields"], create=True)

    def _writable(self, fields: dict[str, Any], create: bool) -> bool:
        def named(value: Any) -> bool:
            return value is None or (isinstance(value, dict) and set(value) <= {"id", "name"}
                                     and all(isinstance(v, str) for v in value.values()))

        for name, value in fields.items():
            if name in TEXTS:
                ok = value is None or isinstance(value, str)
            elif name in DOCUMENTS:
                ok = value is None or isinstance(value, dict)
            elif name in NAMED:
                ok = named(value)
            elif name in NAMED_LISTS:
                ok = isinstance(value, list) and all(named(v) for v in value)
            elif name == "labels":  # an issue of this run keeps the marks by which the clean-up knows it
                ok = (isinstance(value, list) and all(isinstance(v, str) for v in value)
                      and {LABEL, self.run_label} <= set(value))
            elif name in self.number_fields:
                ok = value is None or (isinstance(value, (int, float)) and not isinstance(value, bool))
            elif name == "parent":
                ok = self._refers_to_own({"parent": value})
            else:
                ok = name == "project" and create  # its value is checked by _own_create
            if not ok:
                return False
        return True

    def _known(self, ids: Any) -> bool:
        return (isinstance(ids, list) and 0 < len(ids) <= MAX_IDS
                and all(isinstance(i, str) and (i in self.issues or i in self.listed) for i in ids))

    # ---------------------------------------------------------------- learn
    def learn(self, method: str, path: str, params: dict[str, Any], body: Any, status: int, answer: Any) -> None:
        """What the answer to an admitted request shows. Only a create makes issues this run's own, and only an upload or
        an issue of this run shows files that are."""
        if method == "POST" and re.fullmatch(rf"{API}/issue/[^/]+/attachments", path):
            if status == 200 and isinstance(answer, list):
                self.attachments |= {str(a["id"]) for a in answer}
            return
        if not isinstance(answer, dict):
            return
        if method == "POST" and path == f"{API}/issue/bulk" and status in (200, 201, 400):
            for issue in answer.get("issues") or []:
                self.issues |= _names(issue)
            return
        if not 200 <= status < 300:
            return
        if path == f"{API}/search/jql":
            for issue in answer.get("issues") or []:
                self.listed |= _names(issue)
            if token := answer.get("nextPageToken"):
                self.search_tokens[str(token)] = str((params if method == "GET" else body or {}).get("jql", ""))
        elif method == "POST" and path == f"{API}/issue":
            self.issues |= _names(answer)
        elif path == f"{API}/issue/bulkfetch" or (method == "GET" and re.fullmatch(rf"{API}/issue/[^/]+", path)):
            for issue in answer.get("issues", [answer]):
                seen = str(issue.get("id"))  # the key of an issue that was asked for by id
                if seen in self.issues:
                    self.issues |= _names(issue)
                    self.attachments |= {str(a["id"]) for a in (issue.get("fields") or {}).get("attachment") or []}
                elif seen in self.listed:
                    self.listed |= _names(issue)
        elif path == f"{API}/changelog/bulkfetch":
            if token := answer.get("nextPageToken"):
                self.changelog_tokens.add(token)
        elif path == f"{AGILE}/board":
            self.boards |= {str(b["id"]) for b in answer.get("values") or []}


def _names(issue: dict[str, Any]) -> set[str]:
    return {str(issue[n]) for n in ("id", "key") if issue.get(n)}


def _conjuncts(node: Clause | Group) -> Iterator[Clause | Group]:
    """The terms of the outermost AND, also of the ANDs in parentheses inside it."""
    if isinstance(node, Group) and node.operator == "and":
        for child in node.children:
            yield from _conjuncts(child)
    else:
        yield node


def _quote(text: str) -> str:
    escapes = {"\\": "\\\\", '"': '\\"', "\n": "\\n", "\r": "\\r", "\t": "\\t"}
    return '"' + "".join(escapes.get(c, c if c.isprintable() or ord(c) > 0xFFFF else f"\\u{ord(c):04x}") for c in text) + '"'


def _name(name: str) -> str:
    plain = re.fullmatch(r"[A-Za-z][A-Za-z0-9_]*|cf\[[0-9]+\]", name) and name.lower() not in RESERVED
    return name if plain else _quote(name)


def _value(value: Value) -> str:
    if value.function:
        if not re.fullmatch(r"[A-Za-z]+", value.text):
            raise Forbidden("the JQL cannot be written anew")
        return value.text + "()"
    if value.quoted:
        return _quote(value.text)
    # a word that is written bare can mean something else than the same text in quotes, so it stays bare
    if not re.fullmatch(r"-?[A-Za-z0-9_][A-Za-z0-9_.-]*", value.text) or (value.text.lower() in RESERVED and not value.empty):
        raise Forbidden("the JQL has a value that needs quotes")
    return value.text


def _write(node: Clause | Group) -> str:
    if isinstance(node, Group):
        return f" {node.operator.upper()} ".join(
            f"({_write(c)})" if isinstance(c, Group) else _write(c) for c in node.children)
    values = ", ".join(_value(v) for v in node.values)
    if node.operator in ("in", "not in"):
        values = f"({values})"
    return f"{_name(node.field)} {node.operator.upper()} {values}"
