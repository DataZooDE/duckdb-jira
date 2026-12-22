"""What the contract suite may send to a real site.

The test user has full rights there, so the limits are enforced here, before a request leaves: writes only in the test
project and only on records of this run, searches only inside the test project, and none of the endpoints that change
users, permissions, schemes, fields or settings.
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from typing import Any

LABEL = "duckdb-jira-test"

# GET endpoints that show configuration, not records
READABLE = [
    r"/rest/api/3/(myself|serverInfo|field|status|priority|resolution|issuetype)",
    r"/rest/agile/1\.0/board/\d+/sprint",
]


class Forbidden(Exception):
    """A test tried something that it must not do on a real site."""


@dataclass
class Guard:
    project: str
    run_label: str
    issues: set[str] = field(default_factory=set)  # ids and keys that this run created

    def scope(self, jql: str) -> str:
        """The JQL limited to the test project."""
        where, order, by = jql.partition("ORDER BY")
        return f"{self._prefix()}({where.strip()}){' ' + order + by if order else ''}"

    def check(self, method: str, path: str, params: dict[str, Any], body: Any) -> None:
        if not self._allowed(method, path, params, body or {}):
            raise Forbidden(f"{method} {re.sub(r'[0-9]+', 'N', path)}")

    def _prefix(self) -> str:
        return f'project = "{self.project}" AND '

    def _allowed(self, method: str, path: str, params: dict[str, Any], body: dict[str, Any]) -> bool:
        if method == "GET":
            if any(re.fullmatch(p, path) for p in READABLE):
                return True
            if path == "/rest/agile/1.0/board":
                return params.get("projectKeyOrId") == self.project
            if m := re.fullmatch(r"/rest/api/3/project/([^/]+)(/\w+)?", path):
                return m.group(1) == self.project
        if path in ("/rest/api/3/search/jql", "/rest/api/3/search", "/rest/api/3/search/approximate-count"):
            return self._scoped(str((params if method == "GET" else body).get("jql", "")))
        if (method, path) == ("POST", "/rest/api/3/jql/parse"):  # reads no issues
            return True
        if method == "POST" and path in ("/rest/api/3/issue/bulkfetch", "/rest/api/3/changelog/bulkfetch"):
            return set(body.get("issueIdsOrKeys", [])) <= self.issues
        if method == "POST" and path == "/rest/api/3/issue":
            return self._own_create(body)
        if method == "POST" and path == "/rest/api/3/issue/bulk":
            return all(self._own_create(u) for u in body["issueUpdates"])
        if m := re.fullmatch(r"/rest/api/3/issue/([^/]+)(?:/(transitions|changelog))?", path):
            own = m.group(1) in self.issues
            quiet = m.group(2) or method != "PUT" or params.get("notifyUsers") == "false"
            return own and quiet and method in ("GET", "PUT", "DELETE", "POST") and not self._names_a_user(body)
        return False

    def _scoped(self, jql: str) -> bool:
        """The parenthesis behind the project condition closes only at the end or before ORDER BY."""
        if not jql.startswith(self._prefix() + "("):
            return False
        rest = re.sub(r'"(?:[^"\\]|\\.)*"', '""', jql[len(self._prefix()):])
        depth = 0
        for i, c in enumerate(rest):
            depth += (c == "(") - (c == ")")
            if depth == 0:
                return rest[i + 1:].strip() == "" or rest[i + 1:].lstrip().startswith("ORDER BY")
        return False

    def _own_create(self, update: dict[str, Any]) -> bool:
        fields = update.get("fields", {})
        labels = fields.get("labels", [])
        return (fields.get("project") == {"key": self.project} and LABEL in labels and self.run_label in labels
                and not self._names_a_user(update))

    @staticmethod
    def _names_a_user(value: Any) -> bool:
        """Assignee, reporter, watcher or a mention."""
        if isinstance(value, dict):
            return (value.get("type") == "mention" or any(value.get(k) for k in ("accountId", "assignee", "reporter"))
                    or any(Guard._names_a_user(v) for v in value.values()))
        return isinstance(value, list) and any(Guard._names_a_user(v) for v in value)
