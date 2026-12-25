"""The mails that Jira would send about a change, and notifyUsers=false, which not everybody may ask for (J-128)."""

from __future__ import annotations

from typing import Any

from flask import g, request

from .errors import ApiError

# what a user without the right to it gets for notifyUsers=false
ANSWERS = ("refused", "parameter_ignored", "edit_ignored")
REFUSED = "To discard the user notification either admin or project admin permissions are required."


def mail(control, what: str, row: dict[str, Any]) -> None:
    control.mails.append({"issue": row["key"], "id": str(row["id"]), "what": what, "by": g.user.account_id})


def asked_silently(control) -> str:
    """For an edit or a worklog: "silent", "mail", or "ignore" if Jira answers success and does nothing."""
    if request.args.get("notifyUsers") != "false":
        return "mail"
    if g.user.administers:
        return "silent"
    if control.silent_without_right == "refused":
        raise ApiError(403, REFUSED)
    return "ignore" if control.silent_without_right == "edit_ignored" else "mail"
