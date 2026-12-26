"""The fields of a create or an edit: checked, and turned into what the store keeps."""

from __future__ import annotations

import datetime as dt
import json
from typing import Any

from .auth import User
from .fields import BY_ID, Field
from .textsearch import plain

LIST_KINDS = ("labels", "names", "options")


class FieldError(Exception):
    pass


def check_document(value: Any) -> str:
    if not isinstance(value, dict) or value.get("type") != "doc" or not isinstance(value.get("content"), list):
        raise FieldError("The field value is not valid Atlassian Document Format (ADF) content.")
    return json.dumps(value, ensure_ascii=False)


class FieldWriter:
    def __init__(self, store, user: User, past_sprints: bool = False) -> None:
        self.store, self.user = store, user
        self.past_sprints = past_sprints  # a control call may set a list: an issue keeps the sprints it was in

    def prepare(self, fields: dict[str, Any], also: tuple[str, ...] = ()) -> tuple[dict[str, Any], dict[str, str]]:
        """Stored values and errors by field id. Observed: a field that cannot be set hides all other errors."""
        unknown = [name for name in fields if name not in BY_ID or not (BY_ID[name].screen or name in also)]
        if unknown:
            return {}, {n: f"Field '{n}' cannot be set. It is not on the appropriate screen, or unknown." for n in unknown}
        values, errors = {}, {}
        for name, value in fields.items():
            try:
                values[name] = self.stored(BY_ID[name], value)
            except FieldError as e:
                errors[name] = str(e)
        return values, errors

    def stored(self, f: Field, value: Any) -> Any:
        if value is None:
            return [] if f.kind in LIST_KINDS or f.kind == "sprints" else None
        if f.kind in LIST_KINDS and not isinstance(value, list):
            raise FieldError("Operation value must be an array")
        match f.kind:
            case "text":
                if not isinstance(value, str) or len(value) > 255:
                    raise FieldError("Operation value must be a string of at most 255 characters")
                return value
            case "adf":
                return check_document(value)
            case "number":
                if isinstance(value, bool) or not isinstance(value, (int, float)):
                    raise FieldError("Operation value must be a number")
                return float(value)
            case "date":
                return self._date(value)
            case "datetime":
                return parse_time(value)
            case "labels":
                for label in value:
                    if " " in label:
                        raise FieldError(f"The label '{label}' contains spaces which is invalid.")
                return value
            case "option":
                return self._option(f, value)
            case "options":
                return [self._option(f, v) for v in value]
            case "sprints":
                if self.past_sprints and isinstance(value, list):
                    return [int(v) for v in value]
                if isinstance(value, bool) or not isinstance(value, (int, float)):  # one number, though it reads as a list
                    self._fail("The Sprint (id) must be a number")
                return [int(value)]
            case "user":
                return self._user(value)
            case "issue":
                row = self.store.issue(self.user, str(value.get("id") or value.get("key")))
                return row["id"] if row else self._fail("Could not find issue by id or key.")
            case "project":
                return self._project(value)
            case "names":
                table = "component" if f.id == "components" else "version"
                return [self._named(table, v, f"{f.name} name '{v.get('name', v.get('id'))}' is not valid") for v in value]
            case _:
                message = "Specify a valid issue type" if f.id == "issuetype" else f"The {f.id} selected is invalid."
                return self._named(f.id, value, message)

    @staticmethod
    def _fail(message: str) -> Any:
        raise FieldError(message)

    def _date(self, value: Any) -> dt.date:
        try:
            return dt.date.fromisoformat(value)
        except (TypeError, ValueError):
            raise FieldError('Operation value must be a string in the format "yyyy-MM-dd"') from None

    def _option(self, f: Field, value: dict[str, str]) -> str:
        known = {o: f.option_id(o) for o in f.options}
        if value.get("id") in known.values():
            return value["id"]
        return known.get(value.get("value")) or self._fail(f"Option value '{value.get('value')}' is not valid")

    def _user(self, value: dict[str, str]) -> str:
        row = self.store.one("SELECT account_id FROM person WHERE account_id = ? AND active", [value.get("accountId")])
        return row["account_id"] if row else self._fail("Specify a valid value for user")

    def _project(self, value: dict[str, str]) -> int:
        row = self.store.one("SELECT id, key FROM project WHERE key = ? OR id::VARCHAR = ?", [value.get("key"), value.get("id")])
        if row is None or row["key"] in self.user.hidden_projects:
            raise FieldError("valid project is required")
        return row["id"]

    def _named(self, table: str, value: dict[str, str], message: str) -> int:
        row = self.store.one(f"SELECT id FROM {table} WHERE name = ? OR id::VARCHAR = ?", [value.get("name"), value.get("id")])
        return row["id"] if row else self._fail(message)


def parse_time(value: Any) -> dt.datetime:
    try:
        return dt.datetime.strptime(value, "%Y-%m-%dT%H:%M:%S.%f%z").astimezone(dt.timezone.utc).replace(tzinfo=None)
    except (TypeError, ValueError):
        raise FieldError('Operation value must be a string in the format "yyyy-MM-dd\'T\'HH:mm:ss.SSSZ"') from None


def change_item(render, f: Field, before: Any, after: Any) -> dict[str, Any]:
    """One entry of a changelog: ids in from and to, texts in fromString and toString."""
    def side(raw: Any) -> tuple[str | None, str | None]:
        shown = render.value(f, {f.id: raw, "id": 0}) if raw not in (None, []) else None
        if shown is None:
            return None, None
        if f.kind in ("text", "adf"):
            return None, plain(raw)
        if isinstance(shown, dict):
            return str(raw), shown.get("displayName") or shown.get("name") or shown.get("value") or shown.get("key")
        if isinstance(shown, list):
            return None, " ".join(v if isinstance(v, str) else v.get("name") or v.get("value") for v in shown)
        return str(shown), str(shown)
    (from_, from_text), (to, to_text) = side(before), side(after)
    return {"field": f.name if f.custom else f.id, "fieldtype": "custom" if f.custom else "jira", "fieldId": f.id,
            "from": from_, "fromString": from_text, "to": to, "toString": to_text}
