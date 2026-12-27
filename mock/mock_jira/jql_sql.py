"""A parsed query as SQL over the issues.

A site does not refuse a condition that it cannot resolve: the condition matches nothing, and a malformed number empties
the whole result. Such problems are collected here, for strict mode and for /jql/parse.
"""

from __future__ import annotations

import datetime as dt
import re
from dataclasses import dataclass, field
from typing import Any
from zoneinfo import ZoneInfo

from .auth import User
from .fields import Field
from .jql_parse import Clause, Group, Query, Value
from .render import CATEGORIES
from .textsearch import matching_ids

ORDERED = ("<", "<=", ">", ">=")
EQUAL = ("=", "!=", "in", "not in")
ALLOWED = {  # besides IS [NOT] EMPTY
    "text": ("~", "!~"), "adf": ("~", "!~"), "number": EQUAL + ORDERED, "date": EQUAL + ORDERED, "datetime": EQUAL + ORDERED,
    "issue": EQUAL + ORDERED,
    "files": (),  # IS [NOT] EMPTY alone (J-202)
}
WRITTEN_TIME = re.compile(r"(\d{4})([-/])(\d\d?)\2(\d\d?)(?: (\d\d?):(\d\d?)(:\d\d)?)?")
NOT_FOUND = "Issue does not exist or you do not have permission to see it."


@dataclass
class Problem:
    message: str
    usual: bool = False  # a value that may simply not exist: no reason for strict mode to refuse the query
    empties_all: bool = False


@dataclass
class Compiled:
    where: str
    params: list[Any]
    order: str
    problems: list[Problem] = field(default_factory=list)


def written_time(year, _, month, day, hour, minute, seconds) -> tuple[dt.datetime | None, bool]:
    """The wall clock time, and whether only the search accepts the text: it ignores seconds, and days up to 31 run over."""
    if not 1 <= int(day) <= 31:
        return None, False
    try:
        first = dt.datetime(int(year), int(month), 1, int(hour or 0), int(minute or 0))
    except ValueError:
        return None, False
    try:
        local = first + dt.timedelta(days=int(day) - 1)
    except OverflowError:
        return None, False
    return local, local.month != first.month or seconds is not None


class Compiler:
    def __init__(self, store, user: User, source: str) -> None:
        self.store, self.user, self.source = store, user, source
        self.params: list[Any] = []
        self.problems: list[Problem] = []
        self.by_name: dict[str, int] | None = None

    def compile(self, query: Query) -> Compiled:
        where = self.node(query.where) if query.where else "true"
        if any(p.empties_all for p in self.problems):
            where, self.params = "false", []
        order = self.order(query)
        return Compiled(where, self.params, order, self.problems)

    # ---------------------------------------------------------------- conditions
    def node(self, node: Clause | Group) -> str:
        if isinstance(node, Group):
            return "(" + f" {node.operator} ".join(self.node(c) for c in node.children) + ")"
        if node.field.lower() == "text":
            return self.text(node, ["summary", "description"])
        f = self.store.clause(node.field)
        if f is None:
            return self.nothing(f"Field '{node.field}' does not exist or you do not have permission to view it.")
        if node.operator in ("is", "is not"):
            if not node.values[0].empty:
                return self.nothing(f"The operator '{node.operator}' is only supported with EMPTY.")
            return self.empty(f) if node.operator == "is" else f"(NOT {self.empty(f)})"
        if node.operator not in ALLOWED.get(f.kind, EQUAL) or (f.id == "parent" and node.operator in ORDERED):
            return self.nothing(f"The operator '{node.operator}' is not supported by the '{node.field}' field.")
        if f.kind in ("text", "adf"):
            return self.text(node, [f.id])
        if node.operator in ORDERED:
            return self.ordered(f, node)
        return self.equality(f, node)

    def nothing(self, message: str, **more: bool) -> str:
        self.problems.append(Problem(message, **more))
        return "false"

    def bind(self, value: Any) -> str:
        self.params.append(value)
        return "?"

    @staticmethod
    def empty(f: Field) -> str:
        if f.id == "issuekey" or f.kind == "category":
            return "false"  # every issue has one
        if f.kind == "files":
            return "(NOT coalesce(has_files, false))"
        if f.kind in ("labels", "names", "options", "sprints"):
            return f'(len(coalesce("{f.id}", [])) = 0)'
        return f'("{f.id}" IS NULL)'

    def equality(self, f: Field, node: Clause) -> str:
        negative = node.operator in ("!=", "not in")
        parts = []
        known = len(self.problems)
        found_issue = False
        for value in node.values:
            if value.empty or (f.id == "resolution" and value.text.lower() == "unresolved"):
                parts.append(self.empty(f))
                continue
            if value.function and value.text == "openSprints" and node.operator in ("=", "!="):
                self.nothing(f"Operator '{node.operator}' does not support the function 'openSprints()'.")
                continue
            stored_values = self.resolve(f, node, value)
            found_issue = found_issue or (f.kind == "issue" and bool(stored_values))
            for stored in stored_values:
                if f.kind == "category":
                    parts.append(f"status IN (SELECT id FROM status WHERE category = {self.bind(stored)})")
                elif f.kind == "labels":
                    parts.append(f'list_contains(list_transform("{f.id}", lambda x: lower(x)), lower({self.bind(stored)}))')
                elif f.kind in ("names", "options", "sprints"):
                    parts.append(f'coalesce(list_contains("{f.id}", {self.bind(stored)}), false)')
                else:
                    parts.append(f'coalesce("{self.column(f)}" = {self.bind(stored)}, false)')
        if found_issue and node.operator in ("in", "not in"):
            del self.problems[known:]  # observed: in a list with a known issue, an unknown one is no error
        found = "(" + (" or ".join(parts) or "false") + ")"
        return f"(NOT {self.empty(f)} and NOT {found})" if negative else found

    def ordered(self, f: Field, node: Clause) -> str:
        stored = self.resolve(f, node, node.values[0])
        if f.kind == "issue":
            if not stored:
                self.problems[-1].usual = False  # a range from an issue that does not exist loses its rows
                return "false"
            bound = self.store.one("SELECT project, num FROM issue WHERE id = ?", [stored[0]])
            return f"(project = {self.bind(bound['project'])} and num {node.operator} {self.bind(bound['num'])})"
        if not stored:
            return "false"
        return f'coalesce("{f.id}" {node.operator} {self.bind(stored[0])}, false)'

    @staticmethod
    def column(f: Field) -> str:
        return "id" if f.id == "issuekey" else f.id

    def text(self, node: Clause, columns: list[str]) -> str:
        ids = matching_ids(self.store, self.source, columns, node.values[0].text)
        found = f"(id IN (SELECT unnest({self.bind(ids)}::BIGINT[])))"
        return found if node.operator == "~" else f"(NOT {found})"

    # ---------------------------------------------------------------- values
    def resolve(self, f: Field, node: Clause, value: Value) -> list[Any]:
        """The stored values that a JQL value stands for: none if it does not exist, several versions of one name."""
        match f.kind:
            case "number":
                try:
                    return [float(value.text)]
                except ValueError:
                    self.nothing(f"Value '{value.text}' for the '{node.field}' field is not a valid number.", empties_all=True)
                    return []
            case "date" | "datetime":
                return self.moment(f, node, value)
            case "user":
                return [self.user.account_id] if value.function and value.text == "currentUser" else [value.text]
            case "labels":
                return [value.text]
            case "category":
                found = [key for key, (number, name) in CATEGORIES.items()
                         if value.text.lower() in (str(number), key, name.lower())]
                return found or self.missing(f"The value '{value.text}' does not exist for the field '{node.field}'.")
            case "sprints" if value.function and value.text == "openSprints":
                rows = self.store.rows(f"SELECT id FROM sprint WHERE state = 'active' AND {self.browsable('sprint')}")
                return [r["id"] for r in rows]
            case "issue":
                found = self.issue_ids().get(value.text.upper())
                return [found] if found else self.missing(NOT_FOUND)
            case "option" | "options":
                found = [f.option_id(o) for o in f.options if o.lower() == value.text.lower()]
                return found or self.missing(f"The option '{value.text}' for field '{node.field}' does not exist.")
            case "project":
                rows = self.store.rows("SELECT id FROM project WHERE (key = upper(?) OR lower(name) = lower(?) OR id::VARCHAR = ?) "
                                       f"AND {self.browsable('project')}", [value.text] * 3)
            case _:
                table = {"fixVersions": "version", "versions": "version", "components": "component"}.get(
                    f.id, "sprint" if f.kind == "sprints" else f.id)
                seen = self.browsable(table)
                rows = (self.store.rows(f"SELECT id FROM {table} WHERE lower(name) = lower(?) AND {seen}", [value.text])
                        or self.store.rows(f"SELECT id FROM {table} WHERE id::VARCHAR = ? AND {seen}", [value.text]))
        return [r["id"] for r in rows] or self.missing(
            f"The value '{value.text}' does not exist for the field '{node.field}'.")

    def issue_ids(self) -> dict[str, int]:
        """Id, key and earlier keys -> id, of what the user may browse. Read once, as a list can hold thousands."""
        if self.by_name is None:
            seen = f"SELECT id FROM issue WHERE {self.store.visible(self.user)}"
            rows = self.store.rows(f"SELECT issue_id AS id, key AS name FROM moved WHERE issue_id IN ({seen}) UNION ALL "
                                   f"SELECT id, unnest([id::VARCHAR, key]) FROM issue WHERE id IN ({seen})")
            self.by_name = {r["name"]: r["id"] for r in rows}
        return self.by_name

    def browsable(self, table: str) -> str:
        """SQL condition on a table of names: JQL does not know what belongs to a project that the user may not see."""
        hidden = ", ".join(f"'{key}'" for key in sorted(self.user.hidden_projects)) or "''"
        projects = f"(SELECT id FROM project WHERE key NOT IN ({hidden}))"
        match table:
            case "project":
                return f"id IN {projects}"
            case "version" | "component":
                return f"project_id IN {projects}"
            case "sprint":
                return f"board_id IN (SELECT id FROM board WHERE project_id IN {projects})"
            case _:
                return "true"

    def missing(self, message: str) -> list[Any]:
        self.nothing(message, usual=True)
        return []

    def moment(self, f: Field, node: Clause, value: Value) -> list[Any]:
        zone = ZoneInfo(self.user.time_zone)
        local = None
        if value.function and value.text == "now":
            local = dt.datetime.now(zone).replace(tzinfo=None)
        elif m := re.fullmatch(r"-(\d+)([wdhm])", value.text):
            unit = {"w": "weeks", "d": "days", "h": "hours", "m": "minutes"}[m.group(2)]
            local = dt.datetime.now(zone).replace(tzinfo=None) - dt.timedelta(**{unit: int(m.group(1))})
        lenient = False
        if local is None and (m := WRITTEN_TIME.fullmatch(value.text)):
            local, lenient = written_time(*m.groups())
        if local is None:
            self.nothing(f"Date value '{value.text}' for field '{node.field}' is invalid. Valid formats include: "
                         "'yyyy/MM/dd HH:mm', 'yyyy-MM-dd HH:mm', 'yyyy/MM/dd', 'yyyy-MM-dd', or a period format e.g. "
                         "'-5d', '4w 2d'.")
            return []
        if lenient:
            self.nothing(f"Date value '{value.text}' for field '{node.field}' is invalid.")  # the search takes it all the same
        if f.kind == "date":
            return [local.date()]
        if not 1900 < local.year < 9999:  # a conversion overflows at the edges of the calendar
            return [local]
        return [local.replace(tzinfo=zone).astimezone(dt.timezone.utc).replace(tzinfo=None)]

    # ---------------------------------------------------------------- order
    def order(self, query: Query) -> str:
        """Fields that cannot be sorted are ignored; the parser reports those that do not exist (J-55). Times sort newest first unless ASC is written; so do keys at the end."""
        terms = []
        for name, direction in query.order:
            f = self.store.clause(name)
            if f is None:
                self.problems.append(Problem(f"Not able to sort using field '{name}'.", usual=True))
                continue
            if f.kind in ("labels", "names", "options", "sprints", "json", "category", "files"):
                continue
            down = " DESC" if direction == "desc" or (direction is None and f.kind == "datetime") else ""
            if f.id == "issuekey":
                terms += ["project" + down, "num" + down]
            else:
                terms.append(f'"{f.id}"{down} NULLS LAST')
        return ", ".join(terms + ["project DESC", "num DESC"])
