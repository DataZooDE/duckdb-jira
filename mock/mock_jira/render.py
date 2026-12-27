"""Records as Jira's JSON. Times are shown in the zone of the user who asks."""

from __future__ import annotations

import datetime as dt
import json
from typing import Any
from zoneinfo import ZoneInfo

from .auth import SERVICE, SERVICE_NAME
from .fields import BY_ID, FIELDS, Field

CATEGORIES = {"undefined": (1, "No Category"), "new": (2, "To Do"), "indeterminate": (4, "In Progress"), "done": (3, "Done")}

# Jira translates its own names for the user's language; what a team made up stays as it is written. Invented where not
# obvious, and not measured (M-21).
TRANSLATIONS = {"en_US": {}, "de_DE": {
    "status": {"To Do": "Zu erledigen", "In Progress": "In Arbeit", "Done": "Fertig"},
    "category": {"No Category": "Keine Kategorie", "To Do": "Zu erledigen", "In Progress": "In Arbeit", "Done": "Fertig"},
    "issuetype": {"Task": "Aufgabe", "Bug": "Fehler", "Sub-task": "Unteraufgabe"},
    "priority": {"Highest": "Höchste", "High": "Hoch", "Medium": "Mittel", "Low": "Niedrig", "Lowest": "Niedrigste"},
    "resolution": {"Done": "Fertig", "Won't Do": "Wird nicht erledigt", "Duplicate": "Duplikat",
                   "Cannot Reproduce": "Nicht reproduzierbar"}}}

# the id and the phrases of each link type, as Jira names them by default
LINK_TYPES = {
    "Blocks": {"id": "10000", "inward": "is blocked by", "outward": "blocks"},
    "Relates": {"id": "10001", "inward": "relates to", "outward": "relates to"},
    "Duplicate": {"id": "10002", "inward": "is duplicated by", "outward": "duplicates"},
    "Problem/Incident": {"id": "10003", "inward": "is caused by", "outward": "causes"},
}


def link_change(kind: str, phrase: str, key: str) -> dict[str, Any]:
    """What the history of one end says about a new link to `key` (J-63); phrase: "outward" at the source, else "inward"."""
    return {"field": "Link", "fieldtype": "jira", "from": None, "fromString": None, "to": key,
            "toString": f"This work item {LINK_TYPES[kind][phrase]} {key}"}


class Renderer:
    """Looks each referenced record up once, so that a page of issues needs few queries."""

    def __init__(self, store, time_zone: str, base: str, locale: str = "en_US",
                 inside: tuple[int, int] = (20, 20)) -> None:
        self.store, self.zone, self.base = store, ZoneInfo(time_zone), base.rstrip("/") + "/rest/api/3"
        self.known: dict[tuple[str, Any], Any] = {}
        self.translations = TRANSLATIONS[locale]
        self.inside = dict(zip(("comment", "worklog"), inside))  # how many come inside an issue
        self.user = None  # who asks; None: everything is seen
        self.hidden_ends = "left_out"  # of a link to an issue that the user cannot see: see Control
        self.linking = True

    def lookup(self, table: str, id_: Any, column: str = "id") -> dict[str, Any] | None:
        if id_ is None:
            return None
        if (table, id_, column) not in self.known:
            self.known[table, id_, column] = self.store.one(f"SELECT * FROM {table} WHERE {column} = ?", [id_])
        return self.known[table, id_, column]

    def translated(self, table: str, name: str) -> str:
        return self.translations.get(table, {}).get(name, name)

    def category(self, key: str) -> dict[str, Any]:
        number, name = CATEGORIES[key]
        return {"id": number, "key": key, "name": self.translated("category", name)}

    def time(self, value: dt.datetime | None) -> str | None:
        if value is None:
            return None
        local = value.replace(tzinfo=dt.timezone.utc).astimezone(self.zone)
        return local.strftime("%Y-%m-%dT%H:%M:%S.") + f"{local.microsecond // 1000:03d}" + local.strftime("%z")

    def person(self, account_id: str | None) -> dict[str, Any] | None:
        p = self.lookup("person", account_id, "account_id")
        if p is None and account_id == SERVICE.account_id:  # no row: the lists of users stay as they are
            p = {"account_type": "app", "display_name": SERVICE_NAME, "active": True, "time_zone": SERVICE.time_zone,
                 "email": None}
        if p is None:
            return None
        out = {"self": f"{self.base}/user?accountId={account_id}", "accountId": account_id, "accountType": p["account_type"],
               "displayName": p["display_name"], "active": p["active"], "timeZone": p["time_zone"]}
        return out | ({"emailAddress": p["email"]} if p["email"] else {})

    def project(self, id_: int) -> dict[str, Any]:
        p = self.lookup("project", id_)
        team = self.lookup("status", id_, "project_id") is not None  # it made a status of its own
        return {"self": f"{self.base}/project/{id_}", "id": str(id_), "key": p["key"], "name": p["name"],
                "projectTypeKey": p["type"] or "software", "simplified": team, "style": "next-gen" if team else "classic"}

    def named(self, table: str, id_: int | None) -> dict[str, Any] | None:
        """status, priority, resolution, issuetype, version, component."""
        r = self.lookup(table, id_)
        if r is None:
            return None
        out: dict[str, Any] = {"self": f"{self.base}/{table}/{id_}", "id": str(id_), "name": self.translated(table, r["name"])}
        if table == "status":
            out["statusCategory"] = self.category(r["category"])
            out |= {"description": r["description"]} if r["description"] else {}
            out |= {"scope": {"type": "PROJECT", "project": {"id": str(r["project_id"])}}} if r["project_id"] else {}
        elif table == "issuetype":
            out |= {"subtask": r["subtask"], "hierarchyLevel": r["level"]}
        elif table == "version":
            out |= {"archived": r["archived"], "released": r["released"], "projectId": r["project_id"]}
            out |= {name: r[column].isoformat() for name, column in (("startDate", "start_date"), ("releaseDate", "release_date"))
                    if r[column]}
            out |= {"description": r["description"]} if r["description"] else {}
        elif table == "component":
            out |= {"description": r["description"]} if r["description"] else {}
            out |= {"lead": self.person(r["lead"])} if r["lead"] else {}
        return out

    def sprint(self, id_: int) -> dict[str, Any]:
        s = self.lookup("sprint", id_)
        out = {"id": id_, "name": s["name"], "state": s["state"], "boardId": s["board_id"], "goal": s["goal"] or ""}
        for name, column in (("startDate", "start_date"), ("endDate", "end_date"), ("completeDate", "complete_date")):
            if s[column]:
                out[name] = s[column].strftime("%Y-%m-%dT%H:%M:%S.000Z")
        return out

    # ---------------------------------------------------------------- issues
    def value(self, field: Field, row: dict[str, Any]) -> Any:
        if field.kind == "json":
            return self.children(field.id, row["id"])
        if field.kind == "files":  # J-195: all of them, a plain list
            return [self.file(r) for r in self.store.rows(
                "SELECT * EXCLUDE (content), octet_length(content) AS size FROM attachment WHERE issue_id = ? "
                "ORDER BY date_trunc('second', created), md5(id::VARCHAR)",  # measured: those of one request in any order
                [row["id"]])]
        if field.kind == "subtasks":
            return [self.stub(r["id"]) for r in self.store.rows(
                "SELECT i.id FROM issue i JOIN issuetype t ON t.id = i.issuetype WHERE i.parent = ? AND t.subtask ORDER BY i.id",
                [row["id"]])]
        if field.kind == "links":
            return self.links(row["id"])
        if field.kind == "category":
            return self.category(self.lookup("status", row["status"])["category"])
        raw = row[field.id]
        if raw is None:
            return None
        match field.kind:
            case "adf":
                return json.loads(raw)
            case "date":
                return raw.isoformat()
            case "datetime":
                return self.time(raw)
            case "user":
                return self.person(raw)
            case "name":
                return self.named(field.id, raw)
            case "project":
                return self.project(raw)
            case "names":
                return [self.named("component" if field.id == "components" else "version", v) for v in raw]
            case "option":
                return self.option(field, raw)
            case "options":
                return [self.option(field, v) for v in raw] or None
            case "sprints":
                return [self.sprint(v) for v in raw] or None
            case "issue":
                parent = self.lookup("issue", raw)
                return {"id": str(raw), "key": parent["key"], "self": f"{self.base}/issue/{raw}",
                        "fields": {"summary": parent["summary"], "issuetype": self.named("issuetype", parent["issuetype"])}}
            case _:
                return raw

    def stub(self, id_: int) -> dict[str, Any]:
        """Another issue, as a subtask or a link names it."""
        r = self.lookup("issue", id_)
        return {"id": str(id_), "key": r["key"], "self": f"{self.base}/issue/{id_}", "fields": {
            "summary": r["summary"], "status": self.named("status", r["status"]),
            "priority": self.named("priority", r["priority"]), "issuetype": self.named("issuetype", r["issuetype"])}}

    def links(self, issue_id: int) -> list[dict[str, Any]]:
        """A link names the other end only (J-53): outwards from the source (the one that blocks), inwards from the target.
        One of an issue to itself is there with both."""
        out = []
        for r in self.store.rows("SELECT * FROM issuelink WHERE $1 IN (blocker, blocked) ORDER BY id", [issue_id]):
            name = r["kind"] or "Blocks"
            number = LINK_TYPES[name]["id"]
            kind = {"id": number, "name": name, "inward": LINK_TYPES[name]["inward"], "outward": LINK_TYPES[name]["outward"],
                    "self": f"{self.base}/issueLinkType/{number}"}
            ends = [("outwardIssue", r["blocked"])] if r["blocker"] == issue_id else []
            ends += [("inwardIssue", r["blocker"])] if r["blocked"] == issue_id else []
            for end, other in ends:
                entry = {"id": str(r["id"]), "self": f"{self.base}/issueLink/{r['id']}", "type": kind}
                hidden = self.user and self.hidden_ends != "shown" and self.store.issue(self.user, str(other)) is None
                if not hidden:
                    out.append(entry | {end: self.stub(other)})
                elif self.hidden_ends == "bare":
                    out.append(entry)
        return out

    def option(self, field: Field, id_: str) -> dict[str, str]:
        return {"self": f"{self.base}/customFieldOption/{id_}", "value": field.options[int(id_) - field.number * 10], "id": id_}

    def issue(self, row: dict[str, Any], wanted: list[str] | None = None) -> dict[str, Any]:
        """wanted: field ids; None for all of them."""
        fields = {f.id: self.value(f, row) for f in FIELDS
                  if f.id != "issuekey" and (wanted is None or f.id in wanted) and f.id not in self.store.hidden_fields and (self.linking or f.id != "issuelinks")}
        # not a field of /field: it comes when it is named, and with *all for an archived issue (J-151)
        archived = self.store.archived_issues.get(row["id"])
        if wanted is None or "archiveddate" in wanted or (archived and "*all" in wanted):
            if archived or (wanted is not None and "archiveddate" in wanted):
                fields["archiveddate"] = self.time(archived)
        if fields.get("parent", 0) is None:
            del fields["parent"]  # J-31: an issue without a parent has no such member
        out = {"expand": "operations,versionedRepresentations,editmeta,changelog,renderedFields", "id": str(row["id"]),
               "self": f"{self.base}/issue/{row['id']}", "key": row["key"]}
        return out | {"fields": fields} if fields else out  # J-54

    def children(self, what: str, issue_id: int) -> dict[str, Any]:
        """The page inside an issue: of the comments the newest, of the worklogs the oldest (J-43)."""
        rows = self.store.rows(f"SELECT * FROM {what} WHERE issue_id = ? ORDER BY id", [issue_id])
        limit = self.inside[what]
        start = max(0, len(rows) - limit) if what == "comment" else 0
        return {what + "s": [getattr(self, what)(r) for r in rows[start:start + limit]], "maxResults": limit, "total": len(rows),
                "startAt": start}

    def file(self, row: dict[str, Any]) -> dict[str, Any]:
        out = {"self": f"{self.base}/attachment/{row['id']}", "id": str(row["id"]), "filename": row["filename"],
               "author": self.person(row["author"]), "created": self.time(row["created"]), "size": row["size"]}
        out |= {} if row["mime_type"] is None else {"mimeType": row["mime_type"]}  # no type is guessed
        return out | {"content": f"{self.base}/attachment/content/{row['id']}"}

    def comment(self, row: dict[str, Any]) -> dict[str, Any]:
        author = self.person(row["author"])
        out = {"self": f"{self.base}/issue/{row['issue_id']}/comment/{row['id']}", "id": str(row["id"]), "author": author,
               "body": json.loads(row["body"]), "updateAuthor": self.person(row["update_author"]) or author,
               "created": self.time(row["created"]), "updated": self.time(row["updated"]), "jsdPublic": True}
        return out | ({"visibility": json.loads(row["visibility"])} if row["visibility"] else {})

    def worklog(self, row: dict[str, Any]) -> dict[str, Any]:
        author = self.person(row["author"])
        minutes = row["seconds"] // 60
        spent = " ".join(p for p in (f"{minutes // 60}h" if minutes >= 60 else "", f"{minutes % 60}m" if minutes % 60 else "") if p)
        out = {"self": f"{self.base}/issue/{row['issue_id']}/worklog/{row['id']}", "id": str(row["id"]),
               "issueId": str(row["issue_id"]), "author": author, "updateAuthor": author, "created": self.time(row["created"]),
               "updated": self.time(row["updated"]), "started": self.time(row["started"]), "timeSpent": spent or "0m",
               "timeSpentSeconds": row["seconds"]}
        return out | ({"comment": json.loads(row["comment"])} if row["comment"] else {})


def wanted_fields(names: list[str]) -> list[str]:
    """fields= of a request as field ids: *all, *navigable, -excluded, clause names are not accepted."""
    names = [n.strip() for item in names for n in item.split(",") if n.strip()]
    plus = [n for n in names if not n.startswith("-")]
    every = [f.id for f in FIELDS if f.id != "issuekey"]
    chosen = set(plus)
    if "*all" in plus or not plus:
        chosen |= set(every)
    if "*navigable" in plus:
        chosen |= set(every) - {"comment", "worklog"}
    minus = {n[1:] for n in names if n.startswith("-")}
    extra = ["*all"] if "*all" in plus or not plus else []
    extra += ["archiveddate"] if "archiveddate" in plus else []
    return [f for f in every if f in chosen - minus] + extra


def unknown_fields(names: list[str]) -> list[str]:
    names = [n.strip().lstrip("-") for item in names for n in item.split(",") if n.strip()]
    return [n for n in names if n not in BY_ID and n not in ("*all", "*navigable", "id", "key", "archiveddate")]
