"""Entity properties of issues, comments and worklogs: stored under a key, and returned only when they are asked for."""

from __future__ import annotations

import json
from typing import Any


def add_properties(store, kind: str, owner: int, sent: list[dict[str, Any]] | None) -> None:
    with store.lock:
        for p in sent or []:
            store.con.execute("DELETE FROM property WHERE kind = ? AND owner = ? AND key = ?", [kind, owner, p["key"]])
            store.insert("property", kind=kind, owner=owner, key=p["key"], value=json.dumps(p["value"], ensure_ascii=False))


def properties_of(store, kind: str, owner: int) -> dict[str, Any]:
    rows = store.rows("SELECT key, value FROM property WHERE kind = ? AND owner = ? ORDER BY id", [kind, owner])
    return {r["key"]: json.loads(r["value"]) for r in rows}


def with_properties(store, issue: dict[str, Any], asked: list[str]) -> dict[str, Any]:
    """The issue with the asked properties that it has; without any, it has no such member."""
    if not asked:
        return issue
    found = {k: v for k, v in properties_of(store, "issue", int(issue["id"])).items() if k in asked}
    return issue | ({"properties": found} if found else {})
