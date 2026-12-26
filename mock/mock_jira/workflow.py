"""What can be done with an issue's status: the workflow of its type, and the transitions endpoints."""

from __future__ import annotations

from typing import Any

from flask import Flask, Response, g, jsonify, request

from . import changes, notify, updates
from .errors import ApiError
from .fields import BY_ID
from .payload import body, issue_of, known_members
from .store import now
from .write_fields import FieldError, FieldWriter


def ways(store, row: dict[str, Any]) -> list[tuple[str, str, int, tuple[str, ...]]]:
    """(id, name, target status, fields of the screen) of each transition that is open now. Without rules for the type, or in a status that the
    rules do not name, every status can be reached, under its own name (J-140)."""
    rules = store.workflows.get((row["project"], row["issuetype"]), {})
    if row["status"] in rules:
        return [(str(number), name, target, screen) for number, name, target, screen in rules[row["status"]]]
    statuses = store.rows("SELECT id, name FROM status ORDER BY id")
    return [(str(10 * n + 1), s["name"], s["id"], ()) for n, s in enumerate(statuses, 1)]


def is_done(store, status: int) -> bool:
    return store.one("SELECT category FROM status WHERE id = ?", [status])["category"] == "done"


def screen(control, transition: str, fields: tuple[str, ...]) -> dict[str, bool]:
    """The fields that a transition takes, and whether it requires them: those of its screen, and what a test makes
    required (J-141, J-142)."""
    return dict.fromkeys(fields, False) | dict.fromkeys(control.required_in_transition.get(transition, []), True)


def describe(store, name: str, required: bool) -> dict[str, Any]:
    f = store.field(name)
    out = {"required": required, "name": f.name, "key": name, "operations": ["set"], "schema": f.schema}
    if name == "resolution":
        rows = store.rows("SELECT id FROM resolution ORDER BY id")
        out["allowedValues"] = [g.render.named("resolution", r["id"]) for r in rows]
    return out


def transitions_of(store, control, row: dict[str, Any], with_fields: bool) -> list[dict[str, Any]]:
    out = []
    for id_, name, target, fields in ways(store, row):
        takes = screen(control, id_, fields)
        one = {"id": id_, "name": name, "to": g.render.named("status", target), "hasScreen": bool(takes), "isGlobal": True,
               "isInitial": False, "isAvailable": True, "isConditional": False, "isLooped": False}
        if with_fields:
            one["fields"] = {n: describe(store, n, required) for n, required in takes.items()}
        out.append(one)
    return out


def sent_values(store, row: dict[str, Any], takes: dict[str, bool], sent: dict[str, Any]) -> dict[str, Any]:
    """The stored values of the fields that came with a transition."""
    writer, values, errors = FieldWriter(store, g.user), {}, {}
    for name, value in sent.items():
        if name not in takes:
            errors[name] = f"Field '{name}' cannot be set. It is not on the appropriate screen, or unknown."
            continue
        try:
            values[name] = writer.stored(BY_ID[name], value)
        except FieldError as e:
            errors[name] = str(e)
    for name, required in takes.items():
        if required and name not in errors and values.get(name, row[name]) in (None, []):  # a value of the issue will do
            errors[name] = f"{store.field(name).name} is required."
    if errors:
        raise ApiError(400, **errors)
    return values


def register(app: Flask, site) -> None:
    store = site.store

    @app.get("/rest/api/3/issue/<id_or_key>/transitions")
    def transitions(id_or_key: str) -> Response:
        asked = [e for e in request.args.get("expand", "").split(",") if e]
        if g.strict and set(asked) - {"transitions.fields"}:
            raise ApiError(400, f"mock strict mode: unknown expand '{sorted(set(asked) - {'transitions.fields'})[0]}'")
        found = transitions_of(store, site.control, issue_of(store, id_or_key), "transitions.fields" in asked)
        return jsonify({"expand": "transitions", "transitions": found})

    @app.post("/rest/api/3/issue/<id_or_key>/transitions")
    def transition(id_or_key: str) -> Response:
        row = issue_of(store, id_or_key)
        sent = body()
        known_members(sent, "transition", "fields", "update")
        wanted = str(sent.get("transition", {}).get("id"))
        way = next((w for w in ways(store, row) if w[0] == wanted), None)
        if way is None:
            raise ApiError(400, f"Transition id '{wanted}' is not valid for this issue.")
        target = way[2]
        values = sent_values(store, row, screen(site.control, wanted, way[3]), sent.get("fields") or {})
        actions = updates.prepare(store, row, sent.get("update"))
        if target == row["status"] and not values and not actions:
            changes.bump(store, row["id"])  # measured: the same transition again is accepted and moves `updated` (J-122)
            return Response(status=204)
        done, at = is_done(store, target), now()
        values = {"resolution": 10000 if done else None} | values
        changed = changes.change(store, g.render, g.user, row, values | {
            "status": target, "resolutiondate": at if done else None, "statuscategorychangedate": at})
        for act in actions:
            act()
        if changed or actions:
            notify.mail(site.control, "transition", row)  # Jira has no silent way
        return Response(status=204)
