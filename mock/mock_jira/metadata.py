"""Everything that describes the site: the user, fields, projects, versions, components, people, boards, sprints."""

from __future__ import annotations

from typing import Any

from flask import Flask, Response, g, jsonify, request

from .errors import ApiError

API = "/rest/api/3"
AGILE = "/rest/agile/1.0"


def page(values: list[Any], default: int = 50, most: int = 100) -> dict[str, Any]:
    """The startAt/maxResults pages of every endpoint but the search."""
    start = max(0, request.args.get("startAt", 0, int))
    size = min(max(1, request.args.get("maxResults", default, int)), most, g.max_list_page)
    return {"maxResults": size, "startAt": start, "total": len(values), "isLast": start + size >= len(values),
            "values": values[start:start + size]}


def register(app: Flask, site) -> None:
    store = site.store

    def project_of(key: str) -> dict[str, Any]:
        found = next((p for p in projects() if key in (p["key"], str(p["id"]))), None)
        if found is None:
            raise ApiError(404, f"No project could be found with key '{key}'.")
        return found

    def projects(status: tuple[str, ...] = ("live",), administered: bool = False) -> list[dict[str, Any]]:
        hidden = g.user.hidden_projects - (store.administer_only if administered else frozenset())
        return [p for p in store.rows("SELECT * FROM project ORDER BY key")
                if p["key"] not in hidden and ("archived" if p["archived"] else "live") in status]

    @app.get(f"{API}/myself")
    def myself() -> Response:
        g.needs_login()
        return jsonify(g.render.person(g.user.account_id) | {"locale": site.control.locale})

    @app.get(f"{API}/serverInfo")
    def server_info() -> Response:
        return jsonify({"baseUrl": request.host_url.rstrip("/"), "deploymentType": "Cloud", "version": "1001.0.0-SNAPSHOT",
                        "versionNumbers": [1001, 0, 0], "serverTitle": "Mock Jira"})

    @app.get(f"{API}/field")
    def fields() -> Response:
        return jsonify([f.describe() for f in store.fields() if site.control.linking or f.id != "issuelinks"])

    @app.get(f"{API}/<any(status, priority, resolution, issuetype):table>")
    def names(table: str) -> Response:
        rows = store.rows(f"SELECT * FROM {table} ORDER BY id")
        if table == "status":  # those of projects that the user cannot see are left out (J-64, not checked)
            seen = {p["id"] for p in projects(("live", "archived"))}
            rows = [r for r in rows if r["project_id"] is None or r["project_id"] in seen]
        return jsonify([g.render.named(table, r["id"]) for r in rows])

    @app.get(f"{API}/<any(priority, resolution):table>/search")
    def name_pages(table: str) -> Response:
        out = page(names(table).get_json())
        out["self"] = request.url
        if not out["isLast"]:
            out["nextPage"] = f"{request.base_url}?startAt={out['startAt'] + out['maxResults']}&maxResults={out['maxResults']}"
        return jsonify(out)

    @app.get(f"{API}/project/search")
    def project_search() -> Response:
        asked = [e for e in request.args.get("expand", "").split(",") if e]
        if g.strict and set(asked) - {"lead"}:
            raise ApiError(400, f"mock strict mode: unknown expand '{sorted(set(asked) - {'lead'})[0]}'")
        status = request.args.getlist("status") or ["live"]
        if g.strict and set(status) - {"live", "archived"}:
            raise ApiError(400, f"mock strict mode: unknown status '{sorted(set(status) - {'live', 'archived'})[0]}'")
        wanted = request.args.getlist("id")
        action = request.args.get("action", "view")  # view: browse or administer (J-77)
        if g.strict and action not in ("view", "browse", "edit", "create"):
            raise ApiError(400, f"mock strict mode: unknown action '{action}'")
        return jsonify(page([g.render.project(p["id"]) | ({"archived": True} if p["archived"] else {})
                             | ({"lead": g.render.person(p["lead"])} if "lead" in asked else {})
                             for p in projects(tuple(status), administered=action == "view")
                             if not wanted or str(p["id"]) in wanted]))

    @app.get(f"{API}/project/<key>")
    def project(key: str) -> Response:
        p = project_of(key)
        types = [g.render.named("issuetype", t["id"]) for t in store.rows("SELECT id FROM issuetype ORDER BY id")]
        return jsonify(g.render.project(p["id"]) | {"lead": g.render.person(p["lead"]), "issueTypes": types})

    def of_project(table: str, key: str) -> list[dict[str, Any]]:
        rows = store.rows(f"SELECT id FROM {table} WHERE project_id = ? ORDER BY id", [project_of(key)["id"]])
        return [g.render.named(table, r["id"]) for r in rows]

    @app.get(f"{API}/project/<key>/versions")
    def versions(key: str) -> Response:
        return jsonify(of_project("version", key))

    @app.get(f"{API}/project/<key>/version")
    def version_page(key: str) -> Response:
        return jsonify(page(of_project("version", key)))

    @app.get(f"{API}/project/<key>/components")
    def components(key: str) -> Response:
        return jsonify(of_project("component", key))

    @app.get(f"{API}/project/<key>/statuses")
    def project_statuses(key: str) -> Response:
        """Per issue type: the shared ones, and those that a team-managed project made for itself."""
        rows = store.rows("SELECT id FROM status WHERE project_id IS NULL OR project_id = ? ORDER BY id",
                          [project_of(key)["id"]])
        statuses = [g.render.named("status", r["id"]) for r in rows]
        return jsonify([g.render.named("issuetype", t["id"]) | {"statuses": statuses}
                        for t in store.rows("SELECT id FROM issuetype ORDER BY id")])

    @app.get(f"{API}/users/search")
    def users() -> Response:
        g.needs_login()
        if not site.control.browse_users:
            raise ApiError(403, "Mock: you may not browse users and groups.")
        people = [g.render.person(p["account_id"]) for p in store.rows("SELECT account_id FROM person ORDER BY account_id")]
        if request.args.get("startAt", 0, int) < 0:
            raise ApiError(400, "Mock: startAt must not be negative.")
        if request.args.get("maxResults", 1, int) == 0:  # observed: the default size
            return jsonify(people[request.args.get("startAt", 0, int):][:50])
        return jsonify(page(people)["values"])

    @app.get(f"{AGILE}/board")
    def boards() -> Response:
        only = request.args.get("projectKeyOrId")
        ids = [project_of(only)["id"]] if only else [p["id"] for p in projects()]
        rows = [b for b in store.rows("SELECT * FROM board ORDER BY id") if b["project_id"] in ids]
        return jsonify(page([_board(b) for b in rows]))

    def _board(b: dict[str, Any]) -> dict[str, Any]:
        p = g.render.project(b["project_id"])
        return {"id": b["id"], "self": f"{request.host_url}rest/agile/1.0/board/{b['id']}", "name": b["name"], "type": b["type"],
                "location": {"projectId": int(p["id"]), "projectKey": p["key"], "projectName": p["name"],
                             "displayName": f"{p['name']} ({p['key']})"}, "isPrivate": False}

    @app.get(f"{AGILE}/board/<int:board_id>/sprint")
    def sprints(board_id: int) -> Response:
        board = store.one("SELECT * FROM board WHERE id = ?", [board_id])
        if board is None or board["project_id"] not in [p["id"] for p in projects()]:
            raise ApiError(404, "Requested board cannot be viewed because it either does not exist or you do not have permission to view it.")
        rows = store.rows("SELECT id FROM sprint WHERE board_id = $1 OR id IN (SELECT sprint_id FROM board_sprint WHERE board_id = $1) "
                          "ORDER BY id", [board_id])
        # a team-managed board (simple) has sprints only if they are switched on: M-20
        if board["type"] == "kanban" or (board["type"] == "simple" and not rows):
            raise ApiError(400, "The board does not support sprints")
        values = [{("originBoardId" if k == "boardId" else k): v for k, v in g.render.sprint(r["id"]).items()} for r in rows]
        return jsonify(page(values))
