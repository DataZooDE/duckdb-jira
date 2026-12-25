"""Issues by id: read, create, edit, delete, transitions, comments, worklogs, changelogs."""

from __future__ import annotations

import base64
import json
from typing import Any

from flask import Flask, Response, g, jsonify, request

from . import changes
from .errors import ApiError, BareError
from .fields import BY_ID
from .metadata import API, page
from .properties import add_properties, properties_of, with_properties
from .render import LINK_TYPES, link_change, unknown_fields, wanted_fields
from .store import now
from .write_fields import FieldError, FieldWriter, check_document, parse_time

NOT_FOUND = "Issue does not exist or you do not have permission to see it."
MAX_CREATE = 50
MULTI_VALUED = {"attachment", "comment", "issuelinks", "votes", "watches", "worklog"}  # measured for all fields of a site (J-66)
SLOW_EXPANDS = {"changelog", "editmeta", "operations", "renderedFields", "transitions", "versionedRepresentations"}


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


def register(app: Flask, site) -> None:
    store = site.store

    def issue_of(id_or_key: str) -> dict[str, Any]:
        row = store.issue(g.user, id_or_key)
        if row is None:
            raise ApiError(404, NOT_FOUND)
        return row

    @app.get(f"{API}/issue/<id_or_key>")
    def read(id_or_key: str) -> Response:
        row = issue_of(id_or_key)
        if site.control.comments_inside is None:
            g.render.inside["comment"] = 100  # observed: an issue by itself brings more comments than one in a list
        out = g.render.issue(row, wanted_fields([request.args.get("fields", "*all")]))
        if "comment" in out.get("fields", {}) and site.control.comments_inside is None:  # alone, it names how many it brought
            out["fields"]["comment"]["maxResults"] = len(out["fields"]["comment"]["comments"])
        return jsonify(out)

    # ---------------------------------------------------------------- create
    def create_one(update: dict[str, Any]) -> dict[str, str]:
        writer = FieldWriter(store, g.user)
        values, errors = writer.prepare(update.get("fields", {}))
        if not errors:
            if not (values.get("summary") or "").strip():
                raise ApiError(400, "Summary: Summary is required.", summary="Summary is required.")
            errors = {n: m for n, m in (("project", "valid project is required"), ("issuetype", "Specify a valid issue type"))
                      if values.get(n) is None}
        if not errors and values.get("parent") is None:
            if store.one("SELECT subtask FROM issuetype WHERE id = ?", [values["issuetype"]])["subtask"]:
                errors = {"parent": "Issue type is a sub-task but parent issue key or id not specified."}
        if errors:
            raise ApiError(400, **errors)
        with store.lock:
            project = store.one("SELECT key FROM project WHERE id = ?", [values["project"]])["key"]
            number = store.next_number(values["project"])
            at = now()
            lists = {f.id: [] for f in BY_ID.values() if f.kind in ("labels", "names", "options", "sprints")}
            defaults = {"status": 10010, "priority": 3, "creator": g.user.account_id, "reporter": g.user.account_id,
                        "created": at, "updated": at, "statuscategorychangedate": at, "restricted": False}
            id_ = store.insert("issue", **lists | defaults | values | {"key": f"{project}-{number}", "num": number})
            add_properties(store, "issue", id_, update.get("properties"))
            store.touched(id_)
        return {"id": str(id_), "key": f"{project}-{number}", "self": f"{request.host_url}rest/api/3/issue/{id_}"}

    @app.post(f"{API}/issue")
    def create() -> Response:
        g.needs_login()
        response = jsonify(create_one(body()))
        response.status_code = 201
        return response

    @app.post(f"{API}/issue/bulk")
    def create_many() -> Response:
        g.needs_login()
        updates = body().get("issueUpdates", [])
        if len(updates) > MAX_CREATE:
            raise ApiError(400, f"No more than {MAX_CREATE} issues can be created in a single request.")
        issues, errors = [], []
        for number, update in enumerate(updates):
            try:
                issues.append(create_one(update))
            except ApiError as e:
                errors.append({"status": e.status, "elementErrors": {"errorMessages": list(e.messages), "errors": e.fields},
                               "failedElementNumber": number})
        response = jsonify({"issues": issues, "errors": errors})
        response.status_code = 201 if issues else 400
        return response

    # ---------------------------------------------------------------- change
    @app.put(f"{API}/issue/<id_or_key>")
    def edit(id_or_key: str) -> Response:
        row = issue_of(id_or_key)
        sent = body()
        if g.strict and set(sent) - {"fields", "properties"}:
            raise ApiError(400, "mock strict mode: only 'fields' and 'properties' of an edit are known")
        values, errors = FieldWriter(store, g.user).prepare(sent.get("fields", {}))
        if "summary" in values and not (values["summary"] or "").strip():
            errors["summary"] = "You must specify a summary of the issue."
        if errors:
            raise ApiError(400, **errors)
        changes.change(store, g.render, g.user, row, values)
        add_properties(store, "issue", row["id"], sent.get("properties"))
        if request.args.get("returnIssue") != "true":
            return Response(status=204)
        wanted = list(sent.get("fields") or {}) or wanted_fields(["*all"])  # observed: the edited fields, or all
        return jsonify(g.render.issue(issue_of(str(row["id"])), wanted))

    @app.delete(f"{API}/issue/<id_or_key>")
    def delete(id_or_key: str) -> Response:
        row = issue_of(id_or_key)
        if not g.user.may_delete:
            raise ApiError(403, "You do not have permission to delete issues in this project.")
        children = store.rows("SELECT i.id FROM issue i JOIN issuetype t ON t.id = i.issuetype WHERE i.parent = ? AND t.subtask",
                              [row["id"]])
        if children and request.args.get("deleteSubtasks") != "true":
            raise ApiError(400, f"The issue '{row['key']}' has subtasks. You must specify the 'deleteSubtasks' parameter to delete "
                                "this issue and all its subtasks.")
        for id_ in [row["id"], *(c["id"] for c in children)]:
            changes.delete(store, id_)
        return Response(status=204)

    @app.get(f"{API}/issue/<id_or_key>/transitions")
    def transitions(id_or_key: str) -> Response:
        issue_of(id_or_key)
        return jsonify({"expand": "transitions", "transitions": [
            {"id": str(10 * n + 1), "name": s["name"], "to": g.render.named("status", s["id"]), "hasScreen": False,
             "isGlobal": True, "isInitial": False, "isAvailable": True, "isConditional": False, "isLooped": False}
            for n, s in enumerate(store.rows("SELECT id, name FROM status ORDER BY id"), 1)]})

    @app.post(f"{API}/issue/<id_or_key>/transitions")
    def transition(id_or_key: str) -> Response:
        row = issue_of(id_or_key)
        wanted = str(body().get("transition", {}).get("id"))
        target = {str(10 * n + 1): s for n, s in enumerate(store.rows("SELECT id, category FROM status ORDER BY id"), 1)}.get(wanted)
        if target is None:
            raise ApiError(400, f"Transition id '{wanted}' is not valid for this issue.")
        done, at = target["category"] == "done", now()
        changes.change(store, g.render, g.user, row, {"resolution": 10000 if done else None, "status": target["id"],
                                                      "resolutiondate": at if done else None, "statuscategorychangedate": at})
        return Response(status=204)

    @app.post(f"{API}/issueLink")
    def add_link() -> Response:
        """The issue given as `inwardIssue` is the source: it "blocks" the other one (J-53)."""
        sent = body()
        known_members(sent, "type", "inwardIssue", "outwardIssue")
        kind = sent.get("type", {}).get("name")
        if kind not in LINK_TYPES:
            raise ApiError(404, f"Mock: no issue link type with name '{kind}' found.")
        source, target = (issue_of(str(sent[end].get("id") or sent[end].get("key"))) for end in ("inwardIssue", "outwardIssue"))
        if source["id"] == target["id"]:  # J-69, not measured; the text is invented
            raise ApiError(400, "Mock: an issue cannot be linked to itself.")
        store.insert("issuelink", blocker=source["id"], blocked=target["id"], kind=kind)
        for row, other, phrase in ((source, target, "outward"), (target, source, "inward")):
            store.insert("changelog", issue_id=row["id"], author=g.user.account_id, created=now(),
                         items=json.dumps([link_change(kind, phrase, other["key"])], ensure_ascii=False))
            changes.bump(store, row["id"])
        return Response(status=201)

    # ---------------------------------------------------------------- comments and worklogs
    def children(what: str, id_or_key: str) -> Response:
        row = issue_of(id_or_key)
        rows = store.rows(f"SELECT * FROM {what} WHERE issue_id = ? ORDER BY id", [row["id"]])
        most = 100 if what == "comment" else 5000  # measured: both the default and the most
        out = [getattr(g.render, what)(r) for r in rows]
        if "properties" in request.args.get("expand", "").split(","):
            for item, r in zip(out, rows):
                item["properties"] = [{"key": k, "value": v} for k, v in properties_of(store, what, r["id"]).items()]
        p = page(out, most, most)
        return jsonify({"startAt": p["startAt"], "maxResults": p["maxResults"], "total": p["total"], what + "s": p["values"]})

    def add_child(what: str, id_or_key: str, properties: Any = None, **values: Any) -> Response:
        row, at = issue_of(id_or_key), now()
        id_ = store.insert(what, issue_id=row["id"], author=g.user.account_id, created=at, updated=at, **values)
        add_properties(store, what, id_, properties)
        changes.bump(store, row["id"])
        response = jsonify(getattr(g.render, what)(store.one(f"SELECT * FROM {what} WHERE id = ?", [id_])))
        response.status_code = 201
        return response

    @app.get(f"{API}/issue/<id_or_key>/comment")
    def comments(id_or_key: str) -> Response:
        return children("comment", id_or_key)

    @app.post(f"{API}/issue/<id_or_key>/comment")
    def add_comment(id_or_key: str) -> Response:
        try:
            return add_child("comment", id_or_key, body().get("properties"), body=check_document(body().get("body")))
        except FieldError as e:
            raise ApiError(400, comment=str(e)) from None

    @app.get(f"{API}/issue/<id_or_key>/worklog")
    def worklogs(id_or_key: str) -> Response:
        return children("worklog", id_or_key)

    @app.post(f"{API}/issue/<id_or_key>/worklog")
    def add_worklog(id_or_key: str) -> Response:
        sent = body()
        try:
            comment = check_document(sent["comment"]) if sent.get("comment") else None
            started = parse_time(sent["started"]) if "started" in sent else now()
        except FieldError as e:
            raise ApiError(400, worklog=str(e)) from None
        if not isinstance(sent.get("timeSpentSeconds"), int) or sent["timeSpentSeconds"] <= 0:
            raise ApiError(400, timeLogged="You must indicate the time spent working.")
        return add_child("worklog", id_or_key, sent.get("properties"), comment=comment, started=started, seconds=sent["timeSpentSeconds"])

    # ---------------------------------------------------------------- many issues at once
    @app.post(f"{API}/issue/bulkfetch")
    def bulk_fetch() -> Response:
        sent = body()
        known_members(sent, "issueIdsOrKeys", "fields", "expand", "properties", "fieldsByKeys")
        ids, names = [str(i) for i in sent.get("issueIdsOrKeys", [])], sent.get("fields") or []
        known_fields(names)
        eligible = (0 < len(names) <= 100 and not any(n.startswith(("*", "-")) or n in MULTI_VALUED | site.control.multi_valued for n in names)
                    and not SLOW_EXPANDS & set(sent.get("expand") or []))
        limit = 1000 if eligible else 100
        if not 0 < len(ids) <= limit:
            raise BareError(400, f"You are requesting to load too many issues. You may only load a maximum of {limit:,} issues by ID "
                                 "or key at a time.")
        rows = store.issues(g.user, ids)
        failing = {str(i).upper() for i in g.fault.spec.get("issue_errors", [])} if g.fault else set()
        failed = [r for r in rows if failing & {str(r["id"]), r["key"]}]
        asked = sent.get("properties") or []
        issues = [with_properties(store, g.render.issue(r, wanted_fields(names)), asked) for r in rows if r not in failed]
        message = g.fault.spec.get("message", "Mock: the issue could not be loaded.") if failed else ""
        errors = [{"id": str(r["id"]), "errorMessage": message} for r in failed]
        return jsonify({"expand": "names,schema", "issues": issues, "issueErrors": errors})

    def history(row: dict[str, Any], created: Any, items: list[dict[str, Any]]) -> dict[str, Any]:
        return {"id": str(row["id"]), "author": g.render.person(row["author"]), "created": created, "items": items}

    @app.get(f"{API}/issue/<id_or_key>/changelog")
    def changelog(id_or_key: str) -> Response:
        rows = store.rows("SELECT * FROM changelog WHERE issue_id = ? ORDER BY created, id", [issue_of(id_or_key)["id"]])
        return jsonify(page([history(r, g.render.time(r["created"]), json.loads(r["items"])) for r in rows], 100))

    @app.post(f"{API}/changelog/bulkfetch")
    def changelogs() -> Response:
        """Observed: newest first, times in milliseconds since 1970, and no members that are null."""
        sent = body()
        known_members(sent, "issueIdsOrKeys", "fieldIds", "maxResults", "nextPageToken")
        ids = [str(i) for i in sent.get("issueIdsOrKeys", [])]
        if not 0 < len(ids) <= 1000:
            raise ApiError(400, "The number of issue ids or keys must be between 1 and 1000.")
        if len(sent.get("fieldIds") or []) > 10:
            raise ApiError(400, "Mock: at most 10 field ids can be given.")
        known_fields(sent.get("fieldIds") or [])
        found = [r["id"] for r in store.issues(g.user, ids)]
        rows = store.rows("SELECT *, epoch_us(created) AS us FROM changelog WHERE issue_id IN (SELECT unnest(?::BIGINT[])) "
                          "ORDER BY issue_id, created DESC, id DESC",
                          [found])
        wanted = set(sent.get("fieldIds") or [])
        rows = [r for r in rows if not wanted or wanted & {i.get("fieldId") for i in json.loads(r["items"])}]
        def place(r: dict[str, Any]) -> list[int]:
            return [r["issue_id"], -r["us"], -r["id"]]

        # measured (J-62): a token goes on behind the last change that was brought, whatever happened to the others
        if sent.get("nextPageToken"):
            behind = json.loads(base64.b64decode(sent["nextPageToken"]))
            rows = [r for r in rows if place(r) > behind]
        size = min(max(1, int(sent.get("maxResults", 1000))), 10000, site.control.max_list_page)
        by_issue: dict[str, list[dict[str, Any]]] = {}
        for r in rows[:size]:
            items = [{k: v for k, v in i.items() if v is not None} for i in json.loads(r["items"])]
            millis = store.one("SELECT epoch_ms(?::TIMESTAMP) AS ms", [r["created"]])["ms"]
            by_issue.setdefault(str(r["issue_id"]), []).append(history(r, millis, items))
        # observed: the issues of a page come in no fixed order; here the highest id first
        out: dict[str, Any] = {"issueChangeLogs": [{"issueId": i, "changeHistories": h} for i, h in reversed(by_issue.items())]}
        if size < len(rows):
            out["nextPageToken"] = base64.b64encode(json.dumps(place(rows[size - 1])).encode()).decode()
        return jsonify(out)
