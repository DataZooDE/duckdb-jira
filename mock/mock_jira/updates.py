"""`update` of an edit or a transition: what it adds to an issue, changes there and removes (J-148).

Everything is checked first, so that a wrong entry leaves the issue as it was."""

from __future__ import annotations

from typing import Any, Callable

from flask import g

from . import changes
from .errors import ApiError
from .payload import issue_of
from .properties import add_properties
from .render import LINK_TYPES
from .store import now
from .write_fields import FieldError, check_document, parse_time

OPERATIONS = {"comment": ("add", "edit", "remove"), "worklog": ("add", "edit", "remove"), "issuelinks": ("add", "remove"),
              "attachment": ("remove",)}


def prepare(store, row: dict[str, Any], update: dict[str, Any] | None) -> list[Callable[[], None]]:
    """What is to be done, one call each."""
    actions: list[Callable[[], None]] = []
    for name, entries in (update or {}).items():
        if name not in OPERATIONS:
            if g.strict:
                raise ApiError(400, f"mock strict mode: unknown field '{name}' in update")
            continue
        for entry in entries:
            (operation, value), = entry.items()
            if operation not in OPERATIONS[name]:
                raise ApiError(400, f"mock strict mode: unknown operation '{operation}' of '{name}'")
            try:
                actions.append(_action(store, row, name, operation, value))
            except FieldError as e:
                raise ApiError(400, str(e)) from None
    return actions


def _action(store, row: dict[str, Any], name: str, operation: str, value: dict[str, Any]) -> Callable[[], None]:
    issue = row["id"]
    if name == "issuelinks" and operation == "add":
        return _link(store, row, value)
    table = {"issuelinks": "issuelink"}.get(name, name)
    if operation == "add":
        return _add(store, issue, table, value)
    owner = "$1 IN (blocker, blocked)" if table == "issuelink" else "issue_id = $1"
    found = store.one(f"SELECT * FROM {table} WHERE {owner} AND id::VARCHAR = $2", [issue, str(value.get("id"))])
    if found is None:
        raise ApiError(400, f"Mock: the issue has no {name.removesuffix('s')} '{value.get('id')}'.")
    if table == "issuelink":
        return lambda: changes.delete_link(store, found["blocker"], found["blocked"], found["id"])
    stored = _values(table, value) if operation == "edit" else None

    def run() -> None:
        if stored is None:
            store.con.execute(f"DELETE FROM {table} WHERE id = ?", [found["id"]])
        else:
            columns = stored | {"updated": now()} | ({"update_author": g.user.account_id} if table == "comment" else {})
            assignments = ", ".join(f'"{c}" = ?' for c in columns)
            store.con.execute(f"UPDATE {table} SET {assignments} WHERE id = ?", [*columns.values(), found["id"]])
        if table == "attachment":
            store.filed(issue)  # whether this moves `updated` is not measured: the mock leaves it
        else:
            changes.bump(store, issue)  # measured: editing and removing move `updated` (M-26)
    return run


def _values(table: str, value: dict[str, Any]) -> dict[str, Any]:
    """The columns that an entry of a comment or a worklog names."""
    if table == "comment":
        return {"body": check_document(value.get("body"))}
    out: dict[str, Any] = {}
    if "timeSpentSeconds" in value:
        out["seconds"] = value["timeSpentSeconds"]
    if "started" in value:
        out["started"] = parse_time(value["started"])
    if "comment" in value:
        out["comment"] = check_document(value["comment"])
    return out


def _add(store, issue: int, table: str, value: dict[str, Any]) -> Callable[[], None]:
    values = _values(table, value)
    if table == "worklog" and not (isinstance(values.get("seconds"), int) and values["seconds"] > 0):
        raise FieldError("You must indicate the time spent working.")

    def run() -> None:
        at = now()
        defaults = {"started": at, "comment": None} if table == "worklog" else {}
        id_ = store.insert(table, issue_id=issue, author=g.user.account_id, created=at, updated=at, **defaults | values)
        add_properties(store, table, id_, value.get("properties"))
        changes.bump(store, issue)
    return run


def _link(store, row: dict[str, Any], value: dict[str, Any]) -> Callable[[], None]:
    """With an outwardIssue this issue is the source, as if it were the inwardIssue of POST /issueLink (J-53)."""
    kind = value.get("type", {}).get("name")
    if kind not in LINK_TYPES:
        raise ApiError(404, f"Mock: no issue link type with name '{kind}' found.")
    end = next((e for e in ("outwardIssue", "inwardIssue") if e in value), None)
    if end is None:
        raise ApiError(400, "Mock: a link needs an outwardIssue or an inwardIssue.")
    other = issue_of(store, str(value[end].get("id") or value[end].get("key")))
    source, target = (row, other) if end == "outwardIssue" else (other, row)
    return lambda: changes.link(store, g.user, source, target, kind)
