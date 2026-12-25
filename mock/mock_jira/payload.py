"""What the endpoints of the issues share: the request's body, what strict mode refuses, and the issue of a path."""

from __future__ import annotations

from typing import Any

from flask import g, request

from .errors import ApiError
from .render import unknown_fields

NOT_FOUND = "Issue does not exist or you do not have permission to see it."


def body() -> dict[str, Any]:
    sent = request.get_json(silent=True)
    if not isinstance(sent, dict):
        raise ApiError(400, "Invalid request payload. Refer to the REST API documentation and try again.")
    return sent


def known_members(sent: dict[str, Any], *members: str) -> None:
    unknown = sorted(set(sent) - set(members))
    if g.strict and unknown:
        raise ApiError(400, f"mock strict mode: unknown member '{unknown[0]}'")


def known_fields(names: list[str]) -> None:
    if g.strict and unknown_fields(names):
        raise ApiError(400, f"mock strict mode: unknown field '{unknown_fields(names)[0]}'")


def issue_of(store, id_or_key: str) -> dict[str, Any]:
    row = store.issue(g.user, id_or_key)
    if row is None:
        raise ApiError(404, NOT_FOUND)
    return row
