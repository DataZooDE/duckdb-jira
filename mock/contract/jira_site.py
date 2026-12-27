"""One Jira target, mock or real site, behind the guard; and the issues a run creates there."""

from __future__ import annotations

import logging
import os
import secrets
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import Any
from urllib.parse import urlsplit

import httpx

from guard import LABEL, Guard

API = "/rest/api/3"
MAX_REQUESTS = 2  # at a time, on a real site
ENV_FILE = Path(__file__).resolve().parents[2] / ".env"
NAMES = ("URL", "EMAIL", "API_TOKEN", "PROJECT")
APP_NAMES = ("CLIENT_ID", "CLIENT_SECRET")  # of an OAuth app, only for signing in as a user; may be missing

logging.getLogger("httpx").setLevel(logging.WARNING)  # it logs every URL, with the host


def credentials() -> dict[str, str]:
    """JIRA_TEST_* from the environment or .env. Never print the result."""
    found = {}
    if ENV_FILE.exists():
        for line in ENV_FILE.read_text().splitlines():
            name, eq, value = line.partition("=")
            if eq and not name.startswith("#"):
                found[name.strip()] = value.strip().strip("\"'")
    values = {n: os.environ.get(f"JIRA_TEST_{n}") or found.get(f"JIRA_TEST_{n}", "")
              for n in NAMES + APP_NAMES}
    missing = [f"JIRA_TEST_{n}" for n in NAMES if not values[n]]
    if missing:
        raise SystemExit("not set: " + ", ".join(missing))
    return values


class Redactor:
    """Replaces what must not reach a terminal or a file."""

    def __init__(self) -> None:
        self.secrets: dict[str, str] = {}

    def hide(self, value: str | None, shown: str) -> None:
        if value and len(value) >= 4:
            self.secrets[value] = shown

    def __call__(self, text: str) -> str:
        for value in sorted(self.secrets, key=len, reverse=True):
            text = text.replace(value, self.secrets[value])
        return text


REDACT = Redactor()


def refusal(r: httpx.Response) -> str:
    """The status and the fields that an answer refuses, without its texts: those can hold content of the site."""
    try:
        named = sorted(r.json()["errors"])
    except Exception:  # no JSON, or another shape
        named = []
    return f"HTTP {r.status_code}" + (f", refused: {', '.join(named)}" if named else "")


class Site:
    def __init__(self, url: str, user: str, token: str, project: str) -> None:
        self.project = project
        self.url = url.rstrip("/")
        self.user = user
        self.run_label = "duckdb-jira-run-" + secrets.token_hex(4)
        self.guard = Guard(project, self.run_label)
        REDACT.hide(token, "<token>")
        REDACT.hide(user, "<user>")
        REDACT.hide(urlsplit(self.url).hostname, "<host>")
        self.http = httpx.Client(base_url=self.url, auth=(user, token), timeout=120.0,
                                 headers={"Accept": "application/json", "X-Mock-Strict": "false"})

    def request(self, method: str, path: str, params: dict[str, Any] | None = None, body: Any = None) -> httpx.Response:
        self.guard.check(method, path, params or {}, body)
        return self.http.request(method, path, params=params, json=body)

    def get(self, path: str, **params: Any) -> httpx.Response:
        return self.request("GET", path, params)

    def post(self, path: str, body: Any, **params: Any) -> httpx.Response:
        return self.request("POST", path, params, body)

    def upload(self, issue: str, *files: tuple[str, bytes, str | None], checked: bool = True) -> httpx.Response:
        """Files as (name, content, type). `checked` False: without the header that Jira wants against forged requests."""
        path = f"{API}/issue/{issue}/attachments"
        self.guard.check_upload(path, [(name, content) for name, content, _ in files])
        parts = [("file", (name, content, kind) if kind else (name, content)) for name, content, kind in files]
        r = self.http.post(path, files=parts, headers={"X-Atlassian-Token": "no-check"} if checked else {})
        if r.status_code == 200:
            self.guard.attachments |= {str(a["id"]) for a in r.json()}
        return r

    def upload_as_written(self, issue: str, *files: tuple[str, bytes, str | None]) -> httpx.Response:
        """Like upload, but the name stands between the quotes as it is written here, and a part without a type has no
        Content-Type: httpx would escape the one and guess the other."""
        path = f"{API}/issue/{issue}/attachments"
        self.guard.check_upload(path, [(name, content) for name, content, _ in files])
        boundary = "contract-" + secrets.token_hex(8)
        body = b""
        for name, content, kind in files:
            head = f'--{boundary}\r\nContent-Disposition: form-data; name="file"; filename="{name}"\r\n'
            head += f"Content-Type: {kind}\r\n" if kind else ""
            body += head.encode() + b"\r\n" + content + b"\r\n"
        r = self.http.post(path, content=body + f"--{boundary}--\r\n".encode(), headers={
            "Content-Type": f"multipart/form-data; boundary={boundary}", "X-Atlassian-Token": "no-check"})
        if r.status_code == 200:
            self.guard.attachments |= {str(a["id"]) for a in r.json()}
        return r

    def download(self, file_id: str, headers: dict[str, str] | None = None, token: str | None = None,
                 **params: str) -> httpx.Response:
        """The content of a file of this run. token: a made-up one, to see what a wrong login gets."""
        path = f"{API}/attachment/content/{file_id}"
        self.guard.check("GET", path, params, None)
        more = {"auth": (self.user, token)} if token else {}
        return self.http.get(path, params=params, headers={"Accept": "*/*"} | (headers or {}), **more)

    # ---------------------------------------------------------------- search
    def page(self, jql: str, **more: Any) -> httpx.Response:
        """One page of a search, limited to the test project."""
        return self.post(f"{API}/search/jql", {"jql": self.guard.scope(jql), **more})

    def ids(self, jql: str, **more: Any) -> list[str]:
        """The ids of all pages, in the order they came."""
        found: list[str] = []
        token = None
        while True:
            r = self.page(jql, **{"maxResults": 1000, "fields": ["id"], **more},
                          **({"nextPageToken": token} if token else {}))
            assert r.status_code == 200, f"search: {refusal(r)}"
            found += [i["id"] for i in r.json()["issues"]]
            token = r.json().get("nextPageToken")
            if not token:
                return found

    # ---------------------------------------------------------------- issues of this run
    def fields(self, summary: str, issuetype: str = "Task", labels: tuple[str, ...] = (), **more: Any) -> dict[str, Any]:
        return {"fields": {"project": {"key": self.project}, "issuetype": {"name": issuetype}, "summary": summary,
                           "labels": [LABEL, self.run_label, *labels], **more}}

    def create(self, summary: str, **more: Any) -> dict[str, str]:
        r = self.post(f"{API}/issue", self.fields(summary, **more))
        assert r.status_code == 201, f"create: {refusal(r)}"
        return self.own(r.json())

    def create_many(self, updates: list[dict[str, Any]]) -> httpx.Response:
        r = self.post(f"{API}/issue/bulk", {"issueUpdates": updates})
        if r.status_code in (200, 201):
            for issue in r.json()["issues"]:
                self.own(issue)
        return r

    def own(self, issue: dict[str, Any]) -> dict[str, str]:
        self.guard.issues |= {issue["id"], issue["key"]}
        return {"id": issue["id"], "key": issue["key"]}

    def edit(self, issue: str, **fields: Any) -> None:
        r = self.request("PUT", f"{API}/issue/{issue}", {"notifyUsers": "false"}, {"fields": fields})
        assert r.status_code == 204, f"edit: {refusal(r)}"

    def delete(self, issue: str) -> int:
        status = self.request("DELETE", f"{API}/issue/{issue}").status_code
        if status != 400:
            return status
        # it has sub-tasks: they go along only if this run made all of them
        r = self.get(f"{API}/issue/{issue}", fields="subtasks")
        if r.status_code != 200 or not {s["id"] for s in r.json()["fields"]["subtasks"]} <= self.guard.issues:
            return status
        return self.request("DELETE", f"{API}/issue/{issue}", {"deleteSubtasks": "true"}).status_code

    def prove_delete(self) -> None:
        """One issue, created and deleted, before any other: a user who may not delete would leave everything behind."""
        canary = self.create("duckdb-jira contract test: can I clean up?")
        status = self.delete(canary["id"])
        if status != 204:
            raise CannotCleanUp(f"HTTP {status} on deleting a test issue: 1 issue is left in the project, nothing else was created")
        self.guard.issues -= set(canary.values())

    def cleanup(self) -> int:
        """Deletes the run's issues, two at a time; returns how many are left."""
        left = self._delete_all([i for i in self.guard.issues if i.isdigit()])
        lost = [i for i in self.ids(f'labels = "{self.run_label}"') if i not in self.guard.issues]
        self.guard.issues |= set(lost)  # a create whose answer was lost
        return left + self._delete_all(lost)

    def _delete_all(self, ids: list[str]) -> int:
        with ThreadPoolExecutor(MAX_REQUESTS) as pool:
            return sum(status not in (204, 404) for status in pool.map(self.delete, ids))


class CannotCleanUp(Exception):
    pass


STABLE = 5.0  # seconds


def settle(condition, stable: float = STABLE) -> tuple[float, int]:
    """Waits until the condition holds for a while: observed, a search can show an older state again after a newer one.

    Returns the seconds until it held for the first time, and how often it stopped to hold.
    """
    start = time.monotonic()
    first = since = None
    relapses = 0
    while True:
        holds, at = condition(), time.monotonic()
        if holds:
            since = since or at
            first = first or at
            if at - since >= stable:
                return round(first - start, 1), relapses
        elif since:
            relapses, since = relapses + 1, None
        if at - start > 90:
            raise AssertionError("not visible, or not stable, after 90 seconds")
        time.sleep(0.2)
