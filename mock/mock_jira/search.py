"""/search/jql, /search/approximate-count, /jql/parse and the removed /search."""

from __future__ import annotations

import secrets
from dataclasses import dataclass
from typing import Any

from flask import Flask, Response, g, jsonify, request

from .errors import ApiError
from .jql_parse import JqlSyntaxError, Query, parse
from .jql_sql import Compiled, Compiler
from .properties import with_properties
from .render import unknown_fields, wanted_fields

API = "/rest/api/3"
MEMBERS = {"jql", "nextPageToken", "maxResults", "fields", "expand", "properties", "fieldsByKeys", "failFast", "reconcileIssues",
           "includeArchivedProjects"}
MAX_RECONCILE = 50


@dataclass(frozen=True)
class Position:
    """Where the next page starts: behind the last delivered issue that is still found. So a deleted or changed issue
    shifts nothing, and one that comes in before that place is not seen."""
    user: str
    jql: str
    delivered: tuple[int, ...]


def read_query(jql: Any) -> Query:
    try:
        query = parse(jql if isinstance(jql, str) else "")
    except JqlSyntaxError as e:
        raise ApiError(400, str(e)) from None
    if query.where is None:
        raise ApiError(400, "Unbounded JQL queries are not allowed here. Please add a search restriction to your query.")
    return query


def register(app: Flask, site) -> None:
    store = site.store
    tokens: dict[str, Position] = {}

    def source(reconcile: list[int]) -> str:
        """What search knows: the lagging copy without the unlisted issues, but the present state of those to reconcile."""
        store.catch_up()
        if not reconcile and not store.unlisted:
            return "searchable"
        ids = ", ".join(str(int(i)) for i in reconcile) or "NULL"
        without = ", ".join(str(i) for i in sorted({*store.unlisted, *map(int, reconcile)}))
        return f"(FROM searchable WHERE id NOT IN ({without}) UNION ALL FROM issue WHERE id IN ({ids}))"

    def rows(query: Query, table: str) -> list[dict[str, Any]]:
        c: Compiled = Compiler(store, g.user, table).compile(query)
        serious = [p.message for p in c.problems if not p.usual]
        if g.strict and serious:
            raise ApiError(400, *("mock strict mode: " + m for m in serious))
        return store.rows(f"SELECT * FROM {table} WHERE {store.visible(g.user)} AND {store.searched()} AND {c.where} ORDER BY {c.order}", c.params)

    def body() -> dict[str, Any]:
        if request.method == "POST":
            sent = request.get_json(silent=True)
            if not isinstance(sent, dict) or set(sent) - MEMBERS:
                raise ApiError(400, "Invalid request payload. Refer to the REST API documentation and try again.")
            return sent
        sent = request.args.to_dict()
        for name in ("fields", "reconcileIssues"):
            if name in sent:
                sent[name] = [v for item in request.args.getlist(name) for v in item.split(",")]
        return sent

    @app.route(f"{API}/search/jql", methods=["GET", "POST"])
    def search() -> Response:
        sent = body()
        jql = sent.get("jql", "")
        query = read_query(jql)
        size = int(sent.get("maxResults", 50))
        if not 1 <= size <= 5000:
            raise ApiError(400, "The max results parameter has to be between 1 and 5,000.")
        names = sent.get("fields") or ["id"]
        if g.strict and unknown_fields(names):
            raise ApiError(400, f"mock strict mode: unknown field '{unknown_fields(names)[0]}'")
        reconcile = sent.get("reconcileIssues") or []
        if len(reconcile) > MAX_RECONCILE:
            raise ApiError(400, f"The max number of issues to reconcile is {MAX_RECONCILE}.")
        found = rows(query, source(reconcile))
        before = _delivered(sent.get("nextPageToken"), jql)
        place = {r["id"]: i for i, r in enumerate(found)}
        start = next((place[i] + 1 for i in reversed(before) if i in place), 0)
        if names == ["id"]:
            page = found[start:start + min(size, site.control.max_id_page)]
            issues = [{"id": str(r["id"])} for r in page]
        else:
            page = found[start:start + min(size, site.control.max_page)]
            wanted = wanted_fields(names)
            # observed: only the filter lags. An issue that is deleted and still listed brings no fields, and is left out.
            present = {r["id"]: r for r in store.issues(g.user, [str(r["id"]) for r in page])}
            asked = sent.get("properties") or []
            issues = [with_properties(store, g.render.issue(present[r["id"]], wanted), asked) for r in page if r["id"] in present]
        out: dict[str, Any] = {"issues": issues}
        last = start + len(page) >= len(found)
        if not last:
            out["nextPageToken"] = secrets.token_urlsafe(24)
            tokens[out["nextPageToken"]] = Position(g.user.name, jql, before + tuple(r["id"] for r in page))
        return jsonify(out | {"isLast": last})

    def _delivered(token: str | None, jql: str) -> tuple[int, ...]:
        if not token:
            return ()
        at = tokens.get(token)
        if at is None or (at.user, at.jql) != (g.user.name, jql):
            raise ApiError(400, "The provided next page token is invalid or expired.")
        return at.delivered

    @app.post(f"{API}/search/approximate-count")
    def count() -> Response:
        return jsonify({"count": len(rows(read_query((request.get_json(silent=True) or {}).get("jql")), source([])))})

    @app.route(f"{API}/search", methods=["GET", "POST"])
    def removed() -> Response:
        raise ApiError(410, "The requested API has been removed. Please migrate to the /rest/api/3/search/jql API. A full migration "
                            "guideline is available at https://developer.atlassian.com/changelog/#CHANGE-2046")

    @app.post(f"{API}/jql/parse")
    def parse_queries() -> Response:
        """Only the parts that a client needs to check a query: the errors, and whether there is a structure."""
        validation = request.args.get("validation", "strict")
        results = []
        for jql in request.get_json()["queries"]:
            try:
                query = parse(jql)
            except JqlSyntaxError as e:
                results.append({"query": jql, "errors": [str(e)], "warnings": []})
                continue
            problems = [p.message for p in Compiler(store, g.user, "searchable").compile(query).problems]
            if validation == "none" or not problems:
                results.append({"query": jql, "structure": {}})
            else:
                results.append({"query": jql, "errors": problems} | ({"structure": {}} if validation == "warn" else {}))
        return jsonify({"queries": results})
