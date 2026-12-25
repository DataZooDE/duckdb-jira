"""What can be done with an issue's status: the workflow of its type, and the transitions endpoints."""

from __future__ import annotations

from typing import Any

from flask import Flask, Response, g, jsonify

from . import changes
from .errors import ApiError
from .payload import body, issue_of
from .store import now


def ways(store, row: dict[str, Any]) -> list[tuple[str, str, int]]:
    """(id, name, target status) of each transition that is open now. Without rules for the type, or in a status that the
    rules do not name, every status can be reached, under its own name (J-72)."""
    rules = store.workflows.get((row["project"], row["issuetype"]), {})
    if row["status"] in rules:
        return [(str(number), name, target) for number, name, target in rules[row["status"]]]
    statuses = store.rows("SELECT id, name FROM status ORDER BY id")
    return [(str(10 * n + 1), s["name"], s["id"]) for n, s in enumerate(statuses, 1)]


def transitions_of(store, row: dict[str, Any]) -> list[dict[str, Any]]:
    return [{"id": id_, "name": name, "to": g.render.named("status", target), "hasScreen": False, "isGlobal": True,
             "isInitial": False, "isAvailable": True, "isConditional": False, "isLooped": False}
            for id_, name, target in ways(store, row)]


def register(app: Flask, site) -> None:
    store = site.store

    @app.get("/rest/api/3/issue/<id_or_key>/transitions")
    def transitions(id_or_key: str) -> Response:
        return jsonify({"expand": "transitions", "transitions": transitions_of(store, issue_of(store, id_or_key))})

    @app.post("/rest/api/3/issue/<id_or_key>/transitions")
    def transition(id_or_key: str) -> Response:
        row = issue_of(store, id_or_key)
        wanted = str(body().get("transition", {}).get("id"))
        target = next((to for id_, _, to in ways(store, row) if id_ == wanted), None)
        if target is None:
            raise ApiError(400, f"Transition id '{wanted}' is not valid for this issue.")
        done, at = store.one("SELECT category FROM status WHERE id = ?", [target])["category"] == "done", now()
        changes.change(store, g.render, g.user, row, {"resolution": 10000 if done else None, "status": target,
                                                      "resolutiondate": at if done else None, "statuscategorychangedate": at})
        return Response(status=204)
