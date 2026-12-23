"""Writes to the issues, and what a test can have happen between two requests: POST /__mock/change, or the member "do" of
a fault. One change or a list of them, each a verb with its argument:

{"delete": "SUP-2"}                 {"edit": "SUP-2", "fields": {...}}        {"move": "SUP-2", "to": "DEV"}
{"rename_field": "customfield_10038", "name": "Coolant"}

The administrator makes them, and the search sees them after the index lag, like any write.
"""

from __future__ import annotations

import json
from typing import Any

from flask import request

from .auth import ADMIN, User
from .errors import ApiError
from .fields import BY_ID
from .render import Renderer
from .store import now
from .write_fields import FieldWriter, change_item

VERBS = ("delete", "edit", "move", "rename_field")


def change(store, render: Renderer, user: User, row: dict[str, Any], values: dict[str, Any], more: list | None = None) -> None:
    """Stores the values that differ, and one changelog entry for all of them. more: further entries of that changelog."""
    values = {name: v for name, v in values.items() if v != row[name]}
    logged = [n for n in values if n in BY_ID and n not in ("resolutiondate", "statuscategorychangedate")]
    items = [change_item(render, store.field(n), row[n], values[n]) for n in logged if n != "project"] + (more or [])
    at = now()
    with store.lock:
        values["updated"] = at
        assignments = ", ".join(f'"{n}" = ?' for n in values)
        store.con.execute(f"UPDATE issue SET {assignments} WHERE id = ?", [*values.values(), row["id"]])
        if items:
            store.insert("changelog", issue_id=row["id"], author=user.account_id, created=at,
                         items=json.dumps(items, ensure_ascii=False))
        store.touched(row["id"])


def delete(store, issue_id: int) -> None:
    with store.lock:
        store.con.execute("DELETE FROM issue WHERE id = ?", [issue_id])
        for table in ("comment", "worklog", "changelog", "moved"):
            store.con.execute(f"DELETE FROM {table} WHERE issue_id = ?", [issue_id])
        store.touched(issue_id)


def move(store, render: Renderer, user: User, row: dict[str, Any], key: str) -> None:
    """A new key in another project; the old one still finds the issue. What a moved issue logs is not measured (M-18)."""
    project = store.one("SELECT * FROM project WHERE key = ?", [key])
    if project is None:
        raise ApiError(400, f"no project '{key}'")
    before = store.one("SELECT name FROM project WHERE id = ?", [row["project"]])
    number = store.next_number(project["id"])
    new_key = f"{key}-{number}"
    items = [{"field": "project", "fieldtype": "jira", "fieldId": "project", "from": str(row["project"]),
              "fromString": before["name"], "to": str(project["id"]), "toString": project["name"]},
             {"field": "Key", "fieldtype": "jira", "fieldId": "issuekey", "from": None, "fromString": row["key"], "to": None,
              "toString": new_key}]
    store.insert("moved", key=row["key"], issue_id=row["id"])
    # versions and components belong to a project
    change(store, render, user, row, {"project": project["id"], "key": new_key, "num": number, "fixVersions": [],
                                      "versions": [], "components": []}, items)


def check(changes: Any) -> list[dict[str, Any]]:
    changes = changes if isinstance(changes, list) else [changes]
    for wanted in changes:
        if not set(wanted) & set(VERBS):
            raise ApiError(400, f"unknown change: {', '.join(wanted)}")
    return changes


def apply(store, changes: Any) -> None:
    render = Renderer(store, "UTC", request.host_url)

    def issue(id_or_key: str) -> dict[str, Any]:
        row = store.issue(ADMIN, id_or_key)
        if row is None:
            raise ApiError(400, f"no issue '{id_or_key}'")
        return row

    for wanted in check(changes):
        if "delete" in wanted:
            delete(store, issue(wanted["delete"])["id"])
        elif "edit" in wanted:
            row = issue(wanted["edit"])
            values, errors = FieldWriter(store, ADMIN).prepare(wanted.get("fields", {}))
            if errors:
                raise ApiError(400, **errors)
            change(store, render, ADMIN, row, values)
        elif "move" in wanted:
            move(store, render, ADMIN, issue(wanted["move"]), wanted.get("to", ""))
        else:
            store.rename_field(wanted["rename_field"], wanted["name"])
