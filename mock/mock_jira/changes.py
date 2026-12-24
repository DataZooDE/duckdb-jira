"""Writes to the issues, and what a test can have happen between two requests: POST /__mock/change, or the member "do" of
a fault. One change or a list of them, each a verb with its argument:

{"delete": "SUP-2"}                 {"edit": "SUP-2", "fields": {...}}        {"move": "SUP-2", "to": "DEV"}
{"rename_field": "customfield_10038", "name": "Coolant"}
{"add_status": "Fertig", "category": "indeterminate", "issues": ["SUP-2"]}      (the issues are moved into it)
    also "description": "...", and "project": "SUP" for a status of that team-managed project alone
{"add_board": "SUP", "type": "simple", "sprints": ["Sprint 1"], "shows": [1]}   (shows: sprints of other boards)
{"add_comment": "DEV-1", "count": 30}       {"add_worklog": "DEV-1"}       (count: 1 if not given)
{"delete_project": "OLD"}                                                (its issues stay)
{"rename_project": "SUP", "to": "KUN"}                                   (the keys of its issues stay)
{"add_projects": 120} or {"add_projects": ["AAA", {"key": "BBB", "name": "DEV"}]}      {"add_users": 120}

The administrator makes them, and the search sees them after the index lag, like any write.
"""

from __future__ import annotations

import json
from typing import Any

from flask import request

from .auth import ADMIN, User
from .errors import ApiError
from .fields import BY_ID
from .render import CATEGORIES, Renderer
from .seed import adf
from .store import now
from .write_fields import FieldWriter, change_item

VERBS = ("delete", "edit", "move", "rename_field", "add_status", "add_board", "add_comment", "add_worklog", "add_projects",
         "add_users", "delete_project",
         "rename_project")


def change(store, render: Renderer, user: User, row: dict[str, Any], values: dict[str, Any], more: list | None = None) -> None:
    """Stores the values that differ, and one changelog entry for all of them. more: further entries of that changelog."""
    values = {name: v for name, v in values.items() if v != row[name]}
    if not values and not more:
        return  # observed: the same value again leaves `updated` as it is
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


def bump(store, issue_id: int) -> None:
    """A new comment or worklog moves `updated` of its issue."""
    with store.lock:
        store.con.execute("UPDATE issue SET updated = ? WHERE id = ?", [now(), issue_id])
        store.touched(issue_id)


def delete(store, issue_id: int) -> None:
    with store.lock:
        for what in ("comment", "worklog"):
            store.con.execute(f"DELETE FROM property WHERE kind = ? AND owner IN (SELECT id FROM {what} WHERE issue_id = ?)",
                              [what, issue_id])
        store.con.execute("DELETE FROM property WHERE kind = 'issue' AND owner = ?", [issue_id])
        store.con.execute("DELETE FROM issuelink WHERE $1 IN (blocker, blocked)", [issue_id])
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


def add_status(store, wanted: dict[str, Any], issues: list[dict[str, Any]], render: Renderer) -> None:
    category = wanted.get("category", "new")
    if category not in CATEGORIES:
        raise ApiError(400, f"no status category '{category}'")
    project = None
    if "project" in wanted:
        project = store.one("SELECT id FROM project WHERE key = ?", [wanted["project"]])
        if project is None:
            raise ApiError(400, f"no project '{wanted['project']}'")
    status = store.insert("status", name=wanted["add_status"], category=category, description=wanted.get("description"),
                          project_id=project and project["id"])
    for row in issues:
        change(store, render, ADMIN, row, {"status": status})


def add_board(store, wanted: dict[str, Any]) -> None:
    project = store.one("SELECT id FROM project WHERE key = ?", [wanted["add_board"]])
    if project is None:
        raise ApiError(400, f"no project '{wanted['add_board']}'")
    with store.lock:
        board = store.insert("board", project_id=project["id"], name=f"{wanted['add_board']} board",
                             type=wanted.get("type", "scrum"))
        for name in wanted.get("sprints", []):
            store.insert("sprint", board_id=board, name=name, state="future")
        for sprint in wanted.get("shows", []):
            store.insert("board_sprint", board_id=board, sprint_id=sprint)


def add_child(store, what: str, issue_id: int, count: int) -> None:
    """Comments, or worklogs of a quarter of an hour each."""
    at = now()
    for n in range(count):
        values = {"body": adf(f"Added {n + 1}")} if what == "comment" else {"comment": None, "started": at, "seconds": 900}
        store.insert(what, issue_id=issue_id, author=ADMIN.account_id, created=at, updated=at, **values)
    bump(store, issue_id)


def add_projects(store, wanted: int | list[str | dict[str, str]]) -> None:
    for project in [f"P{n:03}" for n in range(1, wanted + 1)] if isinstance(wanted, int) else wanted:
        named = project if isinstance(project, dict) else {"key": project, "name": f"Project {project}"}
        store.insert("project", key=named["key"], name=named["name"], lead=ADMIN.account_id, archived=False)


def add_users(store, count: int) -> None:
    for n in range(1, count + 1):
        store.insert("person", account_id=f"712020:b{n:07}", display_name=f"User {n:03}", email=None, active=True,
                     time_zone="UTC", account_type="atlassian")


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
            values, errors = FieldWriter(store, ADMIN, past_sprints=True).prepare(wanted.get("fields", {}))
            if errors:
                raise ApiError(400, **errors)
            change(store, render, ADMIN, row, values)
        elif "move" in wanted:
            move(store, render, ADMIN, issue(wanted["move"]), wanted.get("to", ""))
        elif "add_status" in wanted:
            add_status(store, wanted, [issue(key) for key in wanted.get("issues", [])], render)
        elif "add_board" in wanted:
            add_board(store, wanted)
        elif "add_comment" in wanted:
            add_child(store, "comment", issue(wanted["add_comment"])["id"], wanted.get("count", 1))
        elif "add_worklog" in wanted:
            add_child(store, "worklog", issue(wanted["add_worklog"])["id"], wanted.get("count", 1))
        elif "add_projects" in wanted:
            add_projects(store, wanted["add_projects"])
        elif "delete_project" in wanted:
            store.con.execute("DELETE FROM project WHERE key = ?", [wanted["delete_project"]])
        elif "rename_project" in wanted:
            store.con.execute("UPDATE project SET key = ? WHERE key = ?", [wanted["to"], wanted["rename_project"]])
        elif "add_users" in wanted:
            add_users(store, wanted["add_users"])
        else:
            store.rename_field(wanted["rename_field"], wanted["name"])
