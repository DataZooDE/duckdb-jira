"""What a test can set up and look at: /__mock."""

from __future__ import annotations

import hashlib
import threading
import time
from dataclasses import dataclass, field
from typing import Any

from flask import Flask, Response, jsonify, request

from . import changes
from .auth import Logins
from .errors import error
from .faults import Faults
from .fields import BY_ID
from .notify import ANSWERS
from .render import TRANSLATIONS
from .store import set_clock


@dataclass
class Control:
    locale: str = "en_US"  # of every user
    browse_users: bool = True  # the global right "Browse users and groups"
    comments_inside: int | None = None  # how many an issue brings: 20 in a list, 100 by itself (J-43)
    worklogs_inside: int = 20  # measured
    max_page: int = 100  # observed: with any field besides id, a page holds at most 100 issues
    max_id_page: int = 5000  # with the field id alone
    hidden_ends: str = "left_out"  # a link to an issue that the user cannot see; or "bare", "shown" (J-65, not measured)
    multi_valued: frozenset[str] = frozenset()  # more fields that limit a bulkfetch to 100 issues (J-66)
    linking: bool = True  # issue linking is switched on (J-71)
    required_in_transition: dict[str, list[str]] = field(default_factory=dict)  # transition id: fields it requires (J-142)
    max_list_page: int = 5000  # of the other lists, and in changes of the bulk changelog; a short page need not be the last
    open_projects: frozenset[str] = frozenset()  # everybody browses and changes these, also with a wrong token (J-149)
    silent_without_right: str = "parameter_ignored"  # notifyUsers=false of who may not ask for it (J-128); see notify.py
    attachments_enabled: bool = True
    upload_limit: int = 1 << 30  # bytes of one file (J-201)
    log: list[dict[str, Any]] = field(default_factory=list)
    mails: list[dict[str, str]] = field(default_factory=list)  # what Jira would have mailed about
    faults: Faults = field(default_factory=Faults)
    lock: threading.Lock = field(default_factory=threading.Lock)

    def record(self, user: str) -> dict[str, Any]:
        entry = {
            "ts": time.time(), "method": request.method, "path": request.path, "args": request.args.to_dict(),
            "body": request.get_json(silent=True), "user": user, "conn": f"{request.remote_addr}:{request.environ.get('REMOTE_PORT')}",
            "user_agent": request.headers.get("User-Agent"),
        }
        with self.lock:
            self.log.append(entry)
        return entry


def register(app: Flask, site) -> None:
    @app.post("/__mock/reset")
    def reset() -> Response:
        site.control = Control()
        site.logins = Logins()
        site.store.reset()
        return jsonify({"ok": True})

    @app.post("/__mock/config")
    def config() -> Response:
        body = request.get_json()
        for name, value in body.items():
            if name in ("oauth", "consent"):
                apply = site.logins.oauth.configure if name == "oauth" else site.logins.oauth.answer_next
                if wrong := apply(value):
                    return error(400, wrong)
            elif name == "index_lag":
                site.store.index_lag = float(value)
            elif name == "clock_offset":
                set_clock(float(value))
            elif name == "locale":
                if value not in TRANSLATIONS:
                    return error(400, f"the mock speaks {' and '.join(TRANSLATIONS)}, not '{value}'")
                site.control.locale = value
            elif name in ("browse_users", "linking", "attachments_enabled"):
                setattr(site.control, name, bool(value))
            elif name == "required_in_transition":
                unknown = sorted({f for fields in value.values() for f in fields if f not in BY_ID})
                if unknown:
                    return error(400, f"unknown field '{unknown[0]}'")
                site.control.required_in_transition = value
            elif name == "open_projects":
                site.control.open_projects = frozenset(value)
            elif name == "silent_without_right":
                if value not in ANSWERS:
                    return error(400, f"silent_without_right is refused, parameter_ignored or edit_ignored, not '{value}'")
                site.control.silent_without_right = value
            elif name == "multi_valued":
                site.control.multi_valued = frozenset(value)
            elif name == "hidden_ends":
                if value not in ("left_out", "bare", "shown"):
                    return error(400, f"hidden_ends is left_out, bare or shown, not '{value}'")
                site.control.hidden_ends = value
            elif name in ("comments_inside", "worklogs_inside"):
                setattr(site.control, name, int(value))
            elif name in ("max_page", "max_id_page", "max_list_page", "upload_limit"):
                setattr(site.control, name, int(value))
            else:
                return error(400, f"unknown setting '{name}'")
        return jsonify({"ok": True})

    @app.post("/__mock/change")
    def change() -> Response:
        changes.apply(site.store, request.get_json())
        return jsonify({"ok": True})

    @app.post("/__mock/faults")
    def faults() -> Response:
        """Replaces the faults that are still waiting."""
        site.control.faults = Faults(request.get_json())
        return jsonify({"ok": True})

    @app.get("/__mock/attachments")
    def attachments() -> Response:
        rows = site.store.rows("SELECT a.*, i.key FROM attachment a JOIN issue i ON i.id = a.issue_id ORDER BY a.id")
        return jsonify([{"id": str(r["id"]), "issue": r["key"], "filename": r["filename"], "size": len(r["content"]),
                         "mime_type": r["mime_type"], "sha256": hashlib.sha256(r["content"]).hexdigest()} for r in rows])

    @app.route("/__mock/mails", methods=["GET", "DELETE"])
    def mails() -> Response:
        if request.method == "DELETE":
            site.control.mails.clear()
        return jsonify(site.control.mails)

    @app.route("/__mock/requests", methods=["GET", "DELETE"])
    def requests() -> Response:
        if request.method == "DELETE":
            site.control.log.clear()
        return jsonify(site.control.log)
