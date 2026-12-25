"""GET /mypermissions: what the asker may do, anywhere or in one project (J-143)."""

from __future__ import annotations

from flask import Flask, Response, g, jsonify, request

from .errors import ApiError

# key: type, name, and who has it
PERMISSIONS = {
    "ADMINISTER": ("GLOBAL", "Administer Jira", lambda u: u.administers),
    "ADMINISTER_PROJECTS": ("PROJECT", "Administer Projects", lambda u: u.administers),
    "BROWSE_PROJECTS": ("PROJECT", "Browse Projects", lambda u: bool(u.name)),
    "CREATE_ISSUES": ("PROJECT", "Create Issues", lambda u: bool(u.name)),
    "EDIT_ISSUES": ("PROJECT", "Edit Issues", lambda u: bool(u.name)),
    "DELETE_ISSUES": ("PROJECT", "Delete Issues", lambda u: u.may_delete),
    "TRANSITION_ISSUES": ("PROJECT", "Transition Issues", lambda u: bool(u.name)),
    "ADD_COMMENTS": ("PROJECT", "Add Comments", lambda u: bool(u.name)),
    "WORK_ON_ISSUES": ("PROJECT", "Work On Issues", lambda u: bool(u.name)),
    "LINK_ISSUES": ("PROJECT", "Link Issues", lambda u: bool(u.name)),
}


def register(app: Flask, site) -> None:
    @app.get("/rest/api/3/mypermissions")
    def mine() -> Response:
        asked = [k for k in request.args.get("permissions", "").split(",") if k]
        if not asked:
            raise ApiError(400, "Mock: the parameter 'permissions' is required.")
        for key in asked:
            if key not in PERMISSIONS:
                raise ApiError(400, f"Mock: unrecognized permission key '{key}'.")
        project = request.args.get("projectKey")
        if project is None and request.args.get("projectId"):
            found = site.store.one("SELECT key FROM project WHERE id::VARCHAR = ?", [request.args["projectId"]])
            project = found["key"] if found else request.args["projectId"]
        if project is not None and (project in g.user.hidden_projects
                                    or site.store.one("SELECT id FROM project WHERE key = ?", [project]) is None):
            raise ApiError(404, f"No project could be found with key '{project}'.")
        return jsonify({"permissions": {key: {"id": str(list(PERMISSIONS).index(key)), "key": key, "name": name, "type": kind,
                                              "havePermission": has(g.user)}
                                        for key, (kind, name, has) in ((k, PERMISSIONS[k]) for k in asked)}})
