"""Writes to the issues, and what a test can have happen between two requests: POST /__mock/change, or the member "do" of
a fault. One change or a list of them, each a verb with its argument:

{"delete": "SUP-2"}                 {"edit": "SUP-2", "fields": {...}}        {"move": "SUP-2", "to": "DEV"}
{"rename_field": "customfield_10038", "name": "Coolant"}
{"add_status": "Fertig", "category": "indeterminate", "issues": ["SUP-2"]}      (the issues are moved into it)
    also "description": "...", and "project": "SUP" for a status of that team-managed project alone
{"add_board": "SUP", "type": "simple", "sprints": ["Sprint 1"], "shows": [1]}   (shows: sprints of other boards)
{"add_comment": "DEV-1", "count": 30}       {"add_worklog": "DEV-1"}       (count: 1 if not given)
{"add_issues": 120, "project": "DEV"}
{"add_link": "DEV-1", "to": "DEV-2", "type": "Blocks"}   (DEV-1 blocks; "to" can be a list, and name DEV-1 itself)
{"delete_link": "DEV-1", "to": "DEV-2"}
{"add_attachment": "SUP-2", "filename": "photo.jpg"}      (moves `updated`; no history, no mail)
    also "content": "text" or "content_base64": "AAE=", "mime_type": "image/jpeg" (without: none), "author": account id
{"delete_project": "OLD"}                                                (its issues stay)
{"rename_project": "SUP", "to": "KUN"}                                   (the keys of its issues stay)
{"project_type": "SUP", "type": "service_desk"}
{"edit_comment": "DEV-1", "id": "10001", "body": "text"}     {"delete_comment": "DEV-1", "id": "10001"}
{"edit_worklog": "DEV-1", "id": "10001", "seconds": 60, "comment": "text"}    {"delete_worklog": "DEV-1"}
    (without "id": the newest one of the issue)
{"edit_silently": "SUP-2", "fields": {...}}     (the value changes; `updated` and the history do not)
{"rename_status": "To Do", "to": "Open"}        {"rename_sprint": "DEV Sprint 1", "to": "Sprint A"}      (by name)
{"set_updated": {"SUP-1": "2031-05-06T07:08:00.000+0000"}}       (also the future)
{"freeze_index": true} ... {"thaw_index": true}     (no search filter takes in a write in between)
{"unlist": ["SUP-1"]}     (no search lists them unless it reconciles them; replaces the list, [] shows all again)
{"hide_projects": ["SUP"]}   {"hide_issues": ["SUP-2"]}      (the login of now sees them no more; [] shows all again)
{"administer_only": ["SUP"]}     (may be administered but not browsed: /project/search without action=browse lists it)
{"archive_issue": "SUP-2"}   {"archive_project": "SUP"}    (read by id, found by no search; /project/search lists an
    archived project only with status=archived)
{"hide_field": "customfield_10038"}   {"show_field": "customfield_10038"}   (out of /field, issues and JQL; values stay)
{"add_projects": 120} or {"add_projects": ["AAA", {"key": "BBB", "name": "DEV"}]}      {"add_users": 120} or {"add_users": ["Sam Doe"]}

The administrator makes them, and the search sees them after the index lag, like any write.
"""

from __future__ import annotations

import base64
import binascii
import datetime as dt
import json
from typing import Any

from flask import request

from .auth import ADMIN, User
from .errors import ApiError
from .fields import BY_ID
from .render import CATEGORIES, LINK_TYPES, Renderer, link_change
from .seed import adf
from .store import now
from .write_fields import FieldWriter, change_item

VERBS = ("delete", "edit", "move", "rename_field", "add_status", "add_board", "add_comment", "add_worklog", "add_projects",
         "add_users", "delete_project",
         "rename_project", "add_issues", "add_link", "delete_link", "add_attachment",
         "project_type", "edit_comment", "delete_comment", "edit_worklog", "delete_worklog", "edit_silently", "rename_status",
         "rename_sprint", "set_updated", "freeze_index", "thaw_index", "unlist",
         "hide_projects", "hide_issues", "administer_only",
         "archive_issue", "archive_project", "hide_field", "show_field")


def change(store, render: Renderer, user: User, row: dict[str, Any], values: dict[str, Any], more: list | None = None) -> bool:
    """Stores the values that differ, and one changelog entry for all of them. more: further entries of that changelog.
    Says whether there was anything to store."""
    values = {name: v for name, v in values.items() if v != row[name]}
    if not values and not more:
        return False  # observed: the same value again leaves `updated` as it is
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
    return True


def bump(store, issue_id: int) -> None:
    """A new comment or worklog moves `updated` of its issue."""
    with store.lock:
        store.con.execute("UPDATE issue SET updated = ? WHERE id = ?", [now(), issue_id])
        store.touched(issue_id)


def add_file(store, issue_id: int, filename: str, content: bytes, mime_type: str | None, author: str,
             history: bool = False) -> int:
    with store.lock:
        newest = store.con.execute("SELECT coalesce(max(id), 10000) FROM attachment").fetchone()[0]
        store.last_file = max(newest, store.last_file) + 1
        at = now()
        store.insert("attachment", id=store.last_file, issue_id=issue_id, filename=filename, content=content,
                     mime_type=mime_type, author=author, created=at)
        if history:  # J-197
            item = {"field": "Attachment", "fieldtype": "jira", "fieldId": "attachment", "from": None, "fromString": None,
                    "to": str(store.last_file), "toString": filename}
            store.insert("changelog", issue_id=issue_id, author=author, created=at,
                         items=json.dumps([item], ensure_ascii=False))
        store.con.execute("UPDATE issue SET updated = ? WHERE id = ?", [at, issue_id])
        store.filed(issue_id)
        return store.last_file


def file_of(store, file_id: int | str) -> dict[str, Any] | None:
    """A file without its bytes."""
    return store.one("SELECT * EXCLUDE (content), octet_length(content) AS size FROM attachment WHERE id::VARCHAR = ?",
                     [str(file_id)])


def bytes_of(store, file_id: int) -> bytes:
    return store.one("SELECT content FROM attachment WHERE id = ?", [file_id])["content"]


def delete(store, issue_id: int) -> None:
    with store.lock:
        for what in ("comment", "worklog"):
            store.con.execute(f"DELETE FROM property WHERE kind = ? AND owner IN (SELECT id FROM {what} WHERE issue_id = ?)",
                              [what, issue_id])
        store.con.execute("DELETE FROM property WHERE kind = 'issue' AND owner = ?", [issue_id])
        store.con.execute("DELETE FROM issuelink WHERE $1 IN (blocker, blocked)", [issue_id])
        store.con.execute("DELETE FROM issue WHERE id = ?", [issue_id])
        for child in store.rows("SELECT id FROM issue WHERE parent = ?", [issue_id]):  # they stay, without it (J-123)
            store.con.execute("UPDATE issue SET parent = NULL WHERE id = ?", [child["id"]])
            store.touched(child["id"])
        for table in ("comment", "worklog", "changelog", "moved", "attachment"):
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


def add_issues(store, count: int, key: str) -> None:
    project = store.one("SELECT id FROM project WHERE key = ?", [key])
    if project is None:
        raise ApiError(400, f"no project '{key}'")
    at = now()
    lists = {f.id: [] for f in BY_ID.values() if f.kind in ("labels", "names", "options", "sprints")}
    first = store.next_number(project["id"])
    for number in range(first, first + count):
        id_ = store.insert("issue", **lists, key=f"{key}-{number}", num=number, restricted=False, project=project["id"],
                           issuetype=10001, summary=f"Added {number}", status=10010, priority=3, creator=ADMIN.account_id,
                           reporter=ADMIN.account_id, created=at, updated=at, statuscategorychangedate=at)
        store.touched(id_)


def add_link(store, source: int, target: int, kind: str) -> None:
    """Without the history that POST /issueLink writes."""
    if kind not in LINK_TYPES:
        raise ApiError(400, f"no link type '{kind}'")
    store.insert("issuelink", blocker=source, blocked=target, kind=kind)
    bump(store, source)
    bump(store, target)


def link(store, user: User, source: dict[str, Any], target: dict[str, Any], kind: str) -> None:
    """A link as Jira makes it: in the history of both ends (J-63), and both move."""
    if source["id"] == target["id"]:  # J-69
        raise ApiError(400, "Mock: an issue cannot be linked to itself.")
    store.insert("issuelink", blocker=source["id"], blocked=target["id"], kind=kind)
    for row, other, phrase in ((source, target, "outward"), (target, source, "inward")):
        store.insert("changelog", issue_id=row["id"], author=user.account_id, created=now(),
                     items=json.dumps([link_change(kind, phrase, other["key"])], ensure_ascii=False))
        bump(store, row["id"])


def linked(store, source: dict[str, Any], target: dict[str, Any], kind: str) -> bool:
    return store.one("SELECT id FROM issuelink WHERE blocker = ? AND blocked = ? AND coalesce(kind, 'Blocks') = ?",
                     [source["id"], target["id"], kind]) is not None


def delete_link(store, source: int, target: int, id_: int | None = None) -> None:
    """All links from source to target, or the one with this id."""
    store.con.execute("DELETE FROM issuelink WHERE blocker = ? AND blocked = ? AND id = coalesce(?, id)", [source, target, id_])
    bump(store, source)  # measured: both ends move (M-27)
    bump(store, target)


def add_projects(store, wanted: int | list[str | dict[str, str]]) -> None:
    for project in [f"P{n:03}" for n in range(1, wanted + 1)] if isinstance(wanted, int) else wanted:
        named = project if isinstance(project, dict) else {"key": project, "name": f"Project {project}"}
        store.insert("project", key=named["key"], name=named["name"], lead=ADMIN.account_id, archived=False)


def add_users(store, wanted: int | list[str]) -> None:
    names = [f"User {n:03}" for n in range(1, wanted + 1)] if isinstance(wanted, int) else wanted
    for n, name in enumerate(names, 1):
        store.insert("person", account_id=f"712020:b{n:07}", display_name=name, email=None, active=True, time_zone="UTC",
                     account_type="atlassian")


def change_child(store, what: str, issue_id: int, wanted: dict[str, Any], remove: bool) -> None:
    """Edits or removes a comment or worklog; both move `updated` of the issue (J-72)."""
    found = store.one(f"SELECT id FROM {what} WHERE issue_id = ? AND id::VARCHAR = coalesce(?, id::VARCHAR) "
                      "ORDER BY id DESC LIMIT 1", [issue_id, str(wanted["id"]) if "id" in wanted else None])
    if found is None:
        raise ApiError(400, f"no {what} '{wanted.get('id', '')}' of this issue")
    if remove:
        store.con.execute("DELETE FROM property WHERE kind = ? AND owner = ?", [what, found["id"]])
        store.con.execute(f"DELETE FROM {what} WHERE id = ?", [found["id"]])
    else:
        values: dict[str, Any] = {"updated": now()}
        if what == "comment":
            values |= {"body": adf(wanted.get("body", "Edited")), "update_author": ADMIN.account_id}
        else:
            values |= {"seconds": wanted["seconds"]} if "seconds" in wanted else {}
            values |= {"comment": adf(wanted["comment"])} if "comment" in wanted else {}
        assignments = ", ".join(f'"{c}" = ?' for c in values)
        store.con.execute(f"UPDATE {what} SET {assignments} WHERE id = ?", [*values.values(), found["id"]])
    bump(store, issue_id)


def write(store, issue_id: int, values: dict[str, Any]) -> None:
    """Stores columns of an issue and nothing else: no `updated`, no history. Search sees them like any write."""
    if values:
        with store.lock:
            assignments = ", ".join(f'"{n}" = ?' for n in values)
            store.con.execute(f"UPDATE issue SET {assignments} WHERE id = ?", [*values.values(), issue_id])
            store.touched(issue_id)


def utc(written: str) -> dt.datetime:
    try:
        at = dt.datetime.fromisoformat(written)
    except (TypeError, ValueError):
        raise ApiError(400, f"no time '{written}'") from None
    return at.astimezone(dt.timezone.utc).replace(tzinfo=None) if at.tzinfo else at


def rename(store, table: str, name: str, to: str) -> None:
    """A name that other records show changes; their `updated` does not."""
    if not store.rows(f"UPDATE {table} SET name = ? WHERE name = ? RETURNING id", [to, name]):
        raise ApiError(400, f"no {table} '{name}'")


def known_projects(store, keys: list[str]) -> frozenset[str]:
    for key in keys:
        if store.one("SELECT id FROM project WHERE key = ?", [key]) is None:
            raise ApiError(400, f"no project '{key}'")
    return frozenset(keys)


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

    def values_of(row: dict[str, Any], sent: dict[str, Any]) -> dict[str, Any]:
        values, errors = FieldWriter(store, ADMIN, past_sprints=True).prepare(sent)
        if errors:
            raise ApiError(400, **errors)
        return values

    for wanted in check(changes):
        if "delete" in wanted:
            delete(store, issue(wanted["delete"])["id"])
        elif "edit" in wanted:
            row = issue(wanted["edit"])
            change(store, render, ADMIN, row, values_of(row, wanted.get("fields", {})))
        elif "edit_silently" in wanted:
            row = issue(wanted["edit_silently"])
            write(store, row["id"], values_of(row, wanted.get("fields", {})))
        elif verb := next((v for v in ("edit_comment", "delete_comment", "edit_worklog", "delete_worklog") if v in wanted), None):
            action, what = verb.split("_")
            change_child(store, what, issue(wanted[verb])["id"], wanted, action == "delete")
        elif "set_updated" in wanted:
            for key, at in wanted["set_updated"].items():
                write(store, issue(key)["id"], {"updated": utc(at)})
        elif "freeze_index" in wanted:
            store.freeze()
        elif "thaw_index" in wanted:
            store.thaw()
        elif "unlist" in wanted:
            store.unlisted = frozenset(issue(key)["id"] for key in wanted["unlist"])
        elif "hide_projects" in wanted:
            store.hidden_projects = known_projects(store, wanted["hide_projects"])
        elif "administer_only" in wanted:
            store.administer_only = known_projects(store, wanted["administer_only"])
        elif "hide_issues" in wanted:
            store.hidden_issues = frozenset(issue(key)["id"] for key in wanted["hide_issues"])
        elif "archive_issue" in wanted:
            store.archived_issues[issue(wanted["archive_issue"])["id"]] = now()
        elif "archive_project" in wanted:
            if not store.rows("UPDATE project SET archived = true WHERE key = ? RETURNING key", [wanted["archive_project"]]):
                raise ApiError(400, f"no project '{wanted['archive_project']}'")
        elif "hide_field" in wanted:
            store.hide_field(wanted["hide_field"], True)
        elif "show_field" in wanted:
            store.hide_field(wanted["show_field"], False)
        elif "rename_status" in wanted:
            rename(store, "status", wanted["rename_status"], wanted["to"])
        elif "rename_sprint" in wanted:
            rename(store, "sprint", wanted["rename_sprint"], wanted["to"])
        elif "move" in wanted:
            move(store, render, ADMIN, issue(wanted["move"]), wanted.get("to", ""))
        elif "add_status" in wanted:
            add_status(store, wanted, [issue(key) for key in wanted.get("issues", [])], render)
        elif "add_board" in wanted:
            add_board(store, wanted)
        elif "add_issues" in wanted:
            add_issues(store, wanted["add_issues"], wanted.get("project", ""))
        elif "add_link" in wanted:
            targets = wanted.get("to")
            for target in targets if isinstance(targets, list) else [targets]:
                add_link(store, issue(wanted["add_link"])["id"], issue(target)["id"], wanted.get("type", "Blocks"))
        elif "delete_link" in wanted:
            delete_link(store, issue(wanted["delete_link"])["id"], issue(wanted.get("to"))["id"])
        elif "add_comment" in wanted:
            add_child(store, "comment", issue(wanted["add_comment"])["id"], wanted.get("count", 1))
        elif "add_worklog" in wanted:
            add_child(store, "worklog", issue(wanted["add_worklog"])["id"], wanted.get("count", 1))
        elif "project_type" in wanted:
            if not store.rows("UPDATE project SET type = ? WHERE key = ? RETURNING key", [wanted.get("type"), wanted["project_type"]]):
                raise ApiError(400, f"no project '{wanted['project_type']}'")
        elif "add_attachment" in wanted:
            try:
                content = (base64.b64decode(wanted["content_base64"], validate=True) if "content_base64" in wanted
                           else wanted.get("content", "").encode())
            except (binascii.Error, ValueError):
                raise ApiError(400, "content_base64 is not base64") from None
            add_file(store, issue(wanted["add_attachment"])["id"], wanted.get("filename", "file"), content,
                     wanted.get("mime_type"), wanted.get("author", ADMIN.account_id))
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
