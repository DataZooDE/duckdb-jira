"""One Jira target, mock or real site, behind the guard; and the issues a run creates there."""

from __future__ import annotations

import logging
import os
import secrets
from pathlib import Path
from typing import Any
from urllib.parse import urlsplit

import httpx

from guard import LABEL, Guard

API = "/rest/api/3"
ENV_FILE = Path(__file__).resolve().parents[2] / ".env"
NAMES = ("URL", "EMAIL", "API_TOKEN", "PROJECT")

logging.getLogger("httpx").setLevel(logging.WARNING)  # it logs every URL, with the host


def credentials() -> dict[str, str]:
    """JIRA_TEST_* from the environment or .env. Never print the result."""
    found = {}
    if ENV_FILE.exists():
        for line in ENV_FILE.read_text().splitlines():
            name, eq, value = line.partition("=")
            if eq and not name.startswith("#"):
                found[name.strip()] = value.strip().strip("\"'")
    values = {n: os.environ.get(f"JIRA_TEST_{n}") or found.get(f"JIRA_TEST_{n}", "") for n in NAMES}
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


class Site:
    def __init__(self, url: str, user: str, token: str, project: str) -> None:
        self.project = project
        self.url = url.rstrip("/")
        self.run_label = "duckdb-jira-run-" + secrets.token_hex(4)
        self.guard = Guard(project, self.run_label)
        REDACT.hide(token, "<token>")
        REDACT.hide(user, "<user>")
        REDACT.hide(urlsplit(self.url).hostname, "<host>")
        self.http = httpx.Client(base_url=self.url, auth=(user, token), timeout=60.0,
                                 headers={"Accept": "application/json"})

    def request(self, method: str, path: str, params: dict[str, Any] | None = None, body: Any = None) -> httpx.Response:
        self.guard.check(method, path, params or {}, body)
        return self.http.request(method, path, params=params, json=body)

    def get(self, path: str, **params: Any) -> httpx.Response:
        return self.request("GET", path, params)

    def post(self, path: str, body: Any, **params: Any) -> httpx.Response:
        return self.request("POST", path, params, body)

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
            assert r.status_code == 200, REDACT(f"{jql}: HTTP {r.status_code} {r.text[:300]}")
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
        assert r.status_code == 201, REDACT(f"create: HTTP {r.status_code} {r.text[:300]}")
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
        assert r.status_code == 204, REDACT(f"edit: HTTP {r.status_code} {r.text[:300]}")

    def delete(self, issue: str) -> int:
        return self.request("DELETE", f"{API}/issue/{issue}", {"deleteSubtasks": "true"}).status_code

    def cleanup(self) -> list[str]:
        """Deletes the run's issues; returns the ids that are left."""
        ids = [i for i in self.guard.issues if i.isdigit()]
        return [i for i in ids if self.delete(i) not in (204, 404)]
