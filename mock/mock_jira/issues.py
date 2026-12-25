"""Issues by id: read, create, edit, delete, comments, worklogs, changelogs."""

from __future__ import annotations

import base64
import json
from typing import Any

from flask import Flask, Response, g, jsonify, request

from . import changes, notify, updates, workflow
from .errors import ApiError, BareError
from .fields import BY_ID
from .metadata import API, page
from .payload import body, issue_of, known_fields, known_members
from .properties import add_properties, properties_of, with_properties
from .render import LINK_TYPES, wanted_fields
from .store import now
from .write_fields import FieldError, FieldWriter, check_document, parse_time

MAX_CREATE = 50
MULTI_VALUED = {"attachment", "comment", "issuelinks", "votes", "watches", "worklog"}  # measured for all fields of a site (J-66)
SLOW_EXPANDS = {"changelog", "editmeta", "operations", "renderedFields", "transitions", "versionedRepresentations"}
EMPTY_DOCUMENT = json.dumps({"type": "doc", "version": 1, "content": []})


def documents(values: dict[str, Any], nothing: str | None) -> dict[str, Any]:
    """A document without content is stored by a create as null, and by an edit, also one to null, as an empty one (J-131)."""
    for name, value in values.items():
        if BY_ID[name].kind == "adf" and (value is None or not json.loads(value)["content"]):
            values[name] = nothing
    return values


def register(app: Flask, site) -> None:
    store = site.store

    @app.get(f"{API}/issue/<id_or_key>")
    def read(id_or_key: str) -> Response:
        row = issue_of(store, id_or_key)
        if site.control.comments_inside is None:
            g.render.inside["comment"] = 100  # observed: an issue by itself brings more comments than one in a list
        out = g.render.issue(row, wanted_fields([request.args.get("fields", "*all")]))
        if "comment" in out.get("fields", {}) and site.control.comments_inside is None:  # alone, it names how many it brought
            out["fields"]["comment"]["maxResults"] = len(out["fields"]["comment"]["comments"])
        return jsonify(out)

    # ---------------------------------------------------------------- create
    def create_one(update: dict[str, Any]) -> dict[str, str]:
        writer = FieldWriter(store, g.user)
        sent = update.get("fields", {})
        values, errors = writer.prepare(sent)
        if not errors and "priority" in sent and sent["priority"] is None:  # J-130
            errors = {"priority": "Specify the Priority (name) in the string format"}
        if not errors:
            documents(values, None)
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
        notify.mail(site.control, "create", {"key": f"{project}-{number}", "id": id_})
        return {"id": str(id_), "key": f"{project}-{number}", "self": f"{request.host_url}rest/api/3/issue/{id_}"}

    @app.post(f"{API}/issue")
    def create() -> Response:  # with a wrong token the project cannot be seen: no 401 (J-124)
        response = jsonify(create_one(body()))
        response.status_code = 201
        return response

    @app.post(f"{API}/issue/bulk")
    def create_many() -> Response:
        updates = body().get("issueUpdates", [])
        if len(updates) > MAX_CREATE:
            raise ApiError(400, f"No more than {MAX_CREATE} issues can be created in a single request.")
        issues, errors = [], []
        fault = g.fault.spec if g.fault else {}
        for number, update in enumerate(updates):
            if number in fault.get("elements", []):
                if fault.get("after"):
                    create_one(update)
                errors.append({"status": fault.get("element_status", 500), "failedElementNumber": number, "elementErrors": {
                    "errorMessages": [fault.get("message", "Mock fault")], "errors": {}}})
                continue
            try:
                issues.append(create_one(update))
            except ApiError as e:
                errors.append({"status": e.status, "elementErrors": {"errorMessages": list(e.messages), "errors": e.fields},
                               "failedElementNumber": number})
        if fault.get("reorder"):
            issues.reverse()
        response = jsonify({"issues": issues, "errors": errors})
        response.status_code = 201 if issues else 400
        return response

    # ---------------------------------------------------------------- change
    @app.put(f"{API}/issue/<id_or_key>")
    def edit(id_or_key: str) -> Response:
        row = issue_of(store, id_or_key)
        sent = body()
        if g.strict and set(sent) - {"fields", "properties", "update"}:
            raise ApiError(400, "mock strict mode: only 'fields', 'properties' and 'update' of an edit are known")
        values, errors = FieldWriter(store, g.user).prepare(sent.get("fields", {}), also=("resolution",))  # J-122
        if "summary" in values and not (values["summary"] or "").strip():
            errors["summary"] = "You must specify a summary of the issue."
        if errors:
            raise ApiError(400, **errors)
        documents(values, EMPTY_DOCUMENT)
        actions = updates.prepare(store, row, sent.get("update"))
        asked = "ignore" if g.fault and g.fault.spec.get("ignore") else notify.asked_silently(site.control)
        if asked != "ignore":
            changed = changes.change(store, g.render, g.user, row, values)
            for act in actions:
                act()
            if (changed or actions) and asked == "mail":
                notify.mail(site.control, "edit", row)
            add_properties(store, "issue", row["id"], sent.get("properties"))
        if request.args.get("returnIssue") != "true":
            return Response(status=204)
        wanted = list(sent.get("fields") or {}) or wanted_fields(["*all"])  # observed: the edited fields, or all
        return jsonify(g.render.issue(issue_of(store, str(row["id"])), wanted))

    @app.delete(f"{API}/issue/<id_or_key>")
    def delete(id_or_key: str) -> Response:
        row = issue_of(store, id_or_key)
        if not g.user.may_delete:
            raise ApiError(403, "You do not have permission to delete issues in this project.")
        children = store.rows("SELECT i.id FROM issue i JOIN issuetype t ON t.id = i.issuetype WHERE i.parent = ? AND t.subtask",
                              [row["id"]])
        if children and request.args.get("deleteSubtasks") != "true":
            raise ApiError(400, f"The issue '{row['key']}' has subtasks.  You must specify the 'deleteSubtasks' parameter to delete "
                                "this issue and all its subtasks.")
        for id_ in [row["id"], *(c["id"] for c in children)]:
            notify.mail(site.control, "delete", store.one("SELECT id, key FROM issue WHERE id = ?", [id_]))
            changes.delete(store, id_)
        return Response(status=204)

    @app.get(f"{API}/issueLinkType")
    def link_types() -> Response:
        return jsonify({"issueLinkTypes": [{"name": name, "self": f"{request.host_url}rest/api/3/issueLinkType/{t['id']}"} | t
                                           for name, t in LINK_TYPES.items()]})

    @app.post(f"{API}/issueLink")
    def add_link() -> Response:
        """The issue given as `inwardIssue` is the source: it "blocks" the other one (J-53)."""
        sent = body()
        known_members(sent, "type", "inwardIssue", "outwardIssue")
        kind = sent.get("type", {}).get("name")
        if kind not in LINK_TYPES:
            raise ApiError(404, f"Mock: no issue link type with name '{kind}' found.")
        ends = [sent.get(end) or {} for end in ("inwardIssue", "outwardIssue")]
        if not all(e.get("id") or e.get("key") for e in ends):
            raise ApiError(400, "Mock: a link needs an inwardIssue and an outwardIssue.")
        source, target = (issue_of(store, str(e.get("id") or e.get("key"))) for e in ends)
        if not changes.linked(store, source, target, kind):  # measured: the same again makes none and moves nothing (J-160)
            changes.link(store, g.user, source, target, kind)
            notify.mail(site.control, "link", source)
        return Response(status=201, mimetype="application/json")  # measured: without a body all the same

    # ---------------------------------------------------------------- comments and worklogs
    def children(what: str, id_or_key: str) -> Response:
        row = issue_of(store, id_or_key)
        rows = store.rows(f"SELECT * FROM {what} WHERE issue_id = ? ORDER BY id", [row["id"]])
        most = 100 if what == "comment" else 5000  # measured: both the default and the most
        out = [getattr(g.render, what)(r) for r in rows]
        if "properties" in request.args.get("expand", "").split(","):
            for item, r in zip(out, rows):
                item["properties"] = [{"key": k, "value": v} for k, v in properties_of(store, what, r["id"]).items()]
        p = page(out, most, most)
        return jsonify({"startAt": p["startAt"], "maxResults": p["maxResults"], "total": p["total"], what + "s": p["values"]})

    def add_child(what: str, id_or_key: str, properties: Any = None, asked: str = "mail", **values: Any) -> Response:
        row, at = issue_of(store, id_or_key), now()
        made = {"issue_id": row["id"], "author": g.user.account_id, "created": at, "updated": at} | values
        if asked == "ignore":  # as if it had been made
            stored = {"id": 0, "visibility": None, "update_author": None} | made
        else:
            id_ = store.insert(what, **made)
            add_properties(store, what, id_, properties)
            changes.bump(store, row["id"])
            stored = store.one(f"SELECT * FROM {what} WHERE id = ?", [id_])
            if asked == "mail":
                notify.mail(site.control, what, row)
        response = jsonify(getattr(g.render, what)(stored))
        response.status_code = 201
        return response

    @app.get(f"{API}/issue/<id_or_key>/comment")
    def comments(id_or_key: str) -> Response:
        return children("comment", id_or_key)

    @app.post(f"{API}/issue/<id_or_key>/comment")
    def add_comment(id_or_key: str) -> Response:
        issue_of(store, id_or_key)  # who cannot see the issue learns nothing about the body (J-124)
        try:
            return add_child("comment", id_or_key, body().get("properties"), body=check_document(body().get("body")))
        except FieldError as e:
            raise ApiError(400, comment=str(e)) from None

    @app.get(f"{API}/issue/<id_or_key>/worklog")
    def worklogs(id_or_key: str) -> Response:
        return children("worklog", id_or_key)

    @app.post(f"{API}/issue/<id_or_key>/worklog")
    def add_worklog(id_or_key: str) -> Response:
        issue_of(store, id_or_key)
        sent = body()
        try:
            comment = check_document(sent["comment"]) if sent.get("comment") else None
            started = parse_time(sent["started"]) if "started" in sent else now()
        except FieldError as e:
            raise ApiError(400, worklog=str(e)) from None
        if not isinstance(sent.get("timeSpentSeconds"), int) or sent["timeSpentSeconds"] <= 0:
            raise ApiError(400, timeLogged="You must indicate the time spent working.")
        return add_child("worklog", id_or_key, sent.get("properties"), notify.asked_silently(site.control), comment=comment, started=started, seconds=sent["timeSpentSeconds"])

    # ---------------------------------------------------------------- many issues at once
    def omitted(row: dict[str, Any]) -> bool:
        """A fault leaves this issue out of the answer, and no error names it (J-35, J-79)."""
        names = {str(i).upper() for i in g.fault.spec.get("omit", [])} if g.fault else set()
        return bool(names & {str(row["id"]), row["key"]})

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
        rows = [r for r in store.issues(g.user, ids) if not omitted(r)]
        failing = {str(i).upper() for i in g.fault.spec.get("issue_errors", [])} if g.fault else set()
        failed = [r for r in rows if failing & {str(r["id"]), r["key"]}]
        asked = sent.get("properties") or []
        expand = sent.get("expand") or []
        if g.strict and "transitions.fields" in expand:  # measured: they come without fields; this one was not tried
            raise ApiError(400, "mock strict mode: unknown expand 'transitions.fields'")
        issues = []
        for r in (r for r in rows if r not in failed):
            one = with_properties(store, g.render.issue(r, wanted_fields(names)), asked)
            if "transitions" in expand:
                one["transitions"] = workflow.transitions_of(store, site.control, r, with_fields=False)
            issues.append(one)
        message = g.fault.spec.get("message", "Mock: the issue could not be loaded.") if failed else ""
        errors = [{"id": str(r["id"]), "errorMessage": message} for r in failed]
        return jsonify({"expand": "names,schema", "issues": issues, "issueErrors": errors})

    def history(row: dict[str, Any], created: Any, items: list[dict[str, Any]]) -> dict[str, Any]:
        return {"id": str(row["id"]), "author": g.render.person(row["author"]), "created": created, "items": items}

    @app.get(f"{API}/issue/<id_or_key>/changelog")
    def changelog(id_or_key: str) -> Response:
        rows = store.rows("SELECT * FROM changelog WHERE issue_id = ? ORDER BY created, id", [issue_of(store, id_or_key)["id"]])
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
        found = [r["id"] for r in store.issues(g.user, ids) if not omitted(r)]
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
