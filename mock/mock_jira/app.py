"""The Flask app: who asks, what is logged, what strict mode refuses; the endpoints are in their own modules."""

from __future__ import annotations

import datetime as dt
import re
from dataclasses import dataclass, field, replace
from email.utils import format_datetime

from flask import Flask, Response, g, jsonify, request

from . import changes, control, issues, metadata, permissions, search, seed, support, workflow
from .auth import ADMIN, BadBearer, Logins
from .control import Control
from .errors import ApiError, error
from .render import Renderer
from .store import Store, now

PARAMETERS = {"startAt", "maxResults", "projectKeyOrId", "status", "validation", "notifyUsers", "deleteSubtasks", "returnIssue",
              "projectKey", "projectId", "permissions",
              "action"} | search.MEMBERS


@dataclass
class Site:
    store: Store = field(default_factory=Store)
    logins: Logins = field(default_factory=Logins)
    control: Control = field(default_factory=Control)


DATA = {"default": seed, "support": support}  # the data sets a site can start with


def create_app(data: str = "default") -> Flask:
    app = Flask(__name__)
    app.json.sort_keys = False
    app.json.ensure_ascii = False
    site = Site(store=Store(DATA[data]))

    @app.before_request
    def before() -> Response | None:
        g.entry = g.fault = None
        if request.path.startswith("/__mock"):
            return None
        g.strict = request.headers.get("X-Mock-Strict", "true").lower() != "false"
        g.login_failed = False
        g.max_list_page = site.control.max_list_page
        g.fault = site.control.faults.take(request.method, request.path, asked_issues(), by_id)
        try:
            g.user, g.login_failed = site.logins.user(request.headers.get("Authorization"))
            if g.fault and g.fault.spec.get("revoke"):
                site.logins.revoke(g.user.name)
                g.user, g.login_failed = site.logins.user(request.headers.get("Authorization"))
        except BadBearer:
            g.entry = site.control.record("")
            return jsonify({"error": "Failed to parse Connect Session Auth Token"}), 403
        if not g.user.name and site.control.open_projects:
            g.user = replace(g.user, hidden_projects=g.user.hidden_projects - site.control.open_projects)
        g.entry = site.control.record(g.user.name)
        g.needs_login = needs_login
        if g.fault and "do" in g.fault.spec:
            changes.apply(site.store, g.fault.spec["do"])
        g.user = replace(g.user, hidden_issues=site.store.hidden_issues,
                         hidden_projects=g.user.hidden_projects | site.store.hidden_projects | site.store.administer_only)
        if g.fault and (instead := g.fault.instead()) is not None:
            return instead
        g.render = Renderer(site.store, g.user.time_zone, request.host_url, site.control.locale,
                            (20 if site.control.comments_inside is None else site.control.comments_inside,
                             site.control.worklogs_inside))
        g.render.user, g.render.hidden_ends, g.render.linking = g.user, site.control.hidden_ends, site.control.linking
        unknown = sorted(set(request.args) - PARAMETERS - ({"id"} if request.path == "/rest/api/3/project/search" else set()))
        if g.strict and unknown:
            return error(400, f"mock strict mode: unknown parameter '{unknown[0]}'")
        return None

    def asked_issues() -> set[str]:
        """The issues that a bulkfetch, of issues or of changelogs, asks for: by what was written and by id and key."""
        if not request.path.endswith(("/issue/bulkfetch", "/changelog/bulkfetch")):
            return set()
        sent = request.get_json(silent=True)
        written = [str(i) for i in sent.get("issueIdsOrKeys", [])] if isinstance(sent, dict) else []
        rows = site.store.issues(ADMIN, written)  # who asks is not known yet
        return {w.upper() for w in written} | {str(r["id"]) for r in rows} | {r["key"] for r in rows}

    def by_id(path: str) -> str:
        found = re.match(rf"({metadata.API}/issue/)([^/]+)(.*)", path)
        row = found and site.store.issue(ADMIN, found[2])
        return f"{found[1]}{row['id']}{found[3]}" if row else path

    def needs_login() -> None:
        if not g.user.name:
            raise Unauthenticated

    @app.after_request
    def after(response: Response) -> Response:
        if g.entry is not None:
            g.entry["status"] = response.status_code
            if g.get("login_failed"):
                response.headers["X-Seraph-LoginReason"] = "AUTHENTICATED_FAILED"
            if g.get("user") and g.user.name:
                response.headers["X-AACCOUNTID"] = g.user.account_id
            response.headers.setdefault("X-RateLimit-Limit", "25")
            response.headers.setdefault("X-RateLimit-Remaining", "24")
        if g.fault:
            response = g.fault.change(response)
        if not (g.fault and g.fault.spec.get("no_date")):  # the site's clock; server.py adds none
            response.headers.setdefault("Date", format_datetime(now().replace(tzinfo=dt.timezone.utc), usegmt=True))
        return response

    @app.errorhandler(ApiError)
    def api_error(e: ApiError) -> Response:
        return e.response()

    @app.errorhandler(Unauthenticated)
    def unauthenticated(_: Unauthenticated) -> Response:
        return Response("Client must be authenticated to access this resource.", 401, content_type="application/json;charset=UTF-8")

    @app.errorhandler(404)
    def not_found(_) -> Response:
        return error(404, f"no such endpoint: {request.path}")

    control.register(app, site)
    metadata.register(app, site)
    search.register(app, site)
    issues.register(app, site)
    workflow.register(app, site)
    permissions.register(app, site)
    return app


class Unauthenticated(Exception):
    pass
