"""The site's records in DuckDB. Times are UTC. Search reads a copy of the issues that can lag behind the writes."""

from __future__ import annotations

import datetime as dt
import threading
import time
from dataclasses import replace
from typing import Any

import duckdb

from . import seed
from .auth import User
from .errors import ApiError
from .fields import BY_ID, FIELDS, SQL_TYPES, STORED, Field

TABLES = {
    "project": "id BIGINT, key VARCHAR, name VARCHAR, lead VARCHAR, archived BOOLEAN, "
               "type VARCHAR",  # NULL: software
    "person": "account_id VARCHAR, display_name VARCHAR, email VARCHAR, active BOOLEAN, time_zone VARCHAR, account_type VARCHAR",
    "issuetype": "id BIGINT, name VARCHAR, subtask BOOLEAN, level INTEGER",
    "status": "id BIGINT, name VARCHAR, category VARCHAR, description VARCHAR, "
              "project_id BIGINT",  # project_id: a status of a team-managed project; NULL: shared
    "priority": "id BIGINT, name VARCHAR",
    "resolution": "id BIGINT, name VARCHAR",
    "version": "id BIGINT, project_id BIGINT, name VARCHAR, released BOOLEAN, archived BOOLEAN, start_date DATE, "
               "release_date DATE, description VARCHAR",
    "component": "id BIGINT, project_id BIGINT, name VARCHAR, description VARCHAR, lead VARCHAR",
    "board": "id BIGINT, project_id BIGINT, name VARCHAR, type VARCHAR",
    "sprint": "id BIGINT, board_id BIGINT, name VARCHAR, state VARCHAR, start_date TIMESTAMP, end_date TIMESTAMP, "
              "complete_date TIMESTAMP, goal VARCHAR",
    "board_sprint": "id BIGINT, board_id BIGINT, sprint_id BIGINT",  # sprints that a board shows but another one made
    "issue": "id BIGINT, key VARCHAR, num BIGINT, restricted BOOLEAN, has_files BOOLEAN, "  # has_files: for JQL, as search sees it
             + ", ".join(f'"{f.id}" {SQL_TYPES[f.kind]}' for f in STORED),
    "comment": "id BIGINT, issue_id BIGINT, author VARCHAR, body VARCHAR, created TIMESTAMP, updated TIMESTAMP, "
               "update_author VARCHAR, visibility VARCHAR",  # both NULL unless the seed edited and restricted it
    "worklog": "id BIGINT, issue_id BIGINT, author VARCHAR, comment VARCHAR, started TIMESTAMP, seconds BIGINT, "
               "created TIMESTAMP, updated TIMESTAMP",
    "changelog": "id BIGINT, issue_id BIGINT, author VARCHAR, created TIMESTAMP, items VARCHAR",
    "attachment": "id BIGINT, issue_id BIGINT, filename VARCHAR, content BLOB, mime_type VARCHAR, "  # NULL: the part had none
                  "author VARCHAR, created TIMESTAMP",
    "issuelink": "id BIGINT, blocker BIGINT, blocked BIGINT, kind VARCHAR",  # blocker: the outward end; kind NULL: Blocks
    "moved": "id BIGINT, key VARCHAR, issue_id BIGINT",  # the keys that moved issues had
    "property": "id BIGINT, kind VARCHAR, owner BIGINT, key VARCHAR, value VARCHAR",  # of issues, comments and worklogs
}


class Store:
    def __init__(self, data=seed) -> None:
        """data: the module that fills the site; FIELD_NAMES are the labels it gives to custom fields, WORKFLOWS the rules of
        the transitions by project and issue type."""
        self.field_names: dict[str, str] = getattr(data, "FIELD_NAMES", {})
        self.workflows: dict = getattr(data, "WORKFLOWS", {})
        self.lock = threading.RLock()
        self.con = duckdb.connect(config={"allocator_background_threads": True})
        for table, columns in TABLES.items():
            self.con.execute(f"CREATE TABLE {table} ({columns})")
        self.con.execute("CREATE TABLE searchable AS FROM issue")
        data.load(self)
        for table in TABLES:
            self.con.execute(f"CREATE TABLE seed_{table} AS FROM {table}")
        self.reset()

    def reset(self) -> None:
        """Back to the seed, in milliseconds."""
        with self.lock:
            for table in TABLES:
                self.con.execute(f"CREATE OR REPLACE TABLE {table} AS FROM seed_{table}")
            self.con.execute("CREATE OR REPLACE TABLE searchable AS FROM issue")
            self.index_lag = 0.0
            self.last_file = 0  # the id of the newest file: none is used twice
            set_clock(0)
            self.pending: dict[int, float] = {}  # issue id -> when search sees its present state
            self.frozen = False  # the index takes nothing in until it is thawed
            self.unlisted: frozenset[int] = frozenset()  # issues that no search lists, unless it reconciles them
            # what a test takes away from the login of now (changes.py)
            self.hidden_projects: frozenset[str] = frozenset()
            self.hidden_issues: frozenset[int] = frozenset()
            self.administer_only: frozenset[str] = frozenset()  # projects that it may administer but not browse
            self.archived_issues: dict[int, dt.datetime] = {}  # issue id -> when it was archived (J-78)
            self.hidden_fields: frozenset[str] = frozenset()  # removed or hidden: nobody is told of them (J-152)
            self.renamed = dict(self.field_names)  # field id -> the label it has now

    def rows(self, sql: str, params: list[Any] | tuple[Any, ...] = ()) -> list[dict[str, Any]]:
        with self.lock:
            cursor = self.con.execute(sql, list(params))
            names = [d[0] for d in cursor.description]
            return [dict(zip(names, row)) for row in cursor.fetchall()]

    def one(self, sql: str, params: list[Any] | tuple[Any, ...] = ()) -> dict[str, Any] | None:
        return next(iter(self.rows(sql, params)), None)

    def insert(self, table: str, **values: Any) -> int:
        """Inserts a row with the next id and returns the id."""
        with self.lock:
            if "id" not in values and table != "person":
                values["id"] = self.con.execute(f"SELECT coalesce(max(id), 10000) + 1 FROM {table}").fetchone()[0]
            columns = ", ".join(f'"{c}"' for c in values)
            self.con.execute(f"INSERT INTO {table} ({columns}) VALUES ({', '.join('?' * len(values))})", list(values.values()))
            return values.get("id", 0)

    # ---------------------------------------------------------------- issues
    @staticmethod
    def visible(user: User) -> str:
        """SQL condition on issue: what the user may browse."""
        hidden = ", ".join(f"'{key}'" for key in sorted(user.hidden_projects)) or "''"
        issues = "".join(f" AND id <> {int(i)}" for i in sorted(user.hidden_issues))
        return (f"project NOT IN (SELECT id FROM project WHERE key IN ({hidden})){issues}"
                + ("" if user.sees_restricted else " AND NOT restricted"))

    def searched(self) -> str:
        """SQL condition on issue: no search finds an archived one, nor one of an archived project (J-78)."""
        ids = "".join(f" AND id <> {int(i)}" for i in sorted(self.archived_issues))
        return f"project NOT IN (SELECT id FROM project WHERE archived){ids}"

    def issues(self, user: User, ids_or_keys: list[str]) -> list[dict[str, Any]]:
        """The ones that exist and that the user may browse, by id."""
        wanted = [i.upper() for i in ids_or_keys]
        return self.rows(f"SELECT * FROM issue WHERE (id::VARCHAR IN (SELECT unnest($1::VARCHAR[])) OR "
                         f"key IN (SELECT unnest($1::VARCHAR[])) OR "
                         f"id IN (SELECT issue_id FROM moved WHERE key IN (SELECT unnest($1::VARCHAR[])))) "
                         f"AND {self.visible(user)} ORDER BY id", [wanted])

    def issue(self, user: User, id_or_key: str) -> dict[str, Any] | None:
        return next(iter(self.issues(user, [id_or_key])), None)

    def next_number(self, project_id: int) -> int:
        """The number of a project's next key; that of an issue that moved away is not used again."""
        return self.one("SELECT greatest((SELECT coalesce(max(num), 0) FROM issue WHERE project = $1), "
                        "(SELECT coalesce(max(split_part(m.key, '-', 2)::BIGINT), 0) FROM moved m JOIN project p "
                        "ON m.key LIKE p.key || '-%' WHERE p.id = $1)) + 1 AS n", [project_id])["n"]

    # ---------------------------------------------------------------- fields
    def field(self, field_id: str) -> Field:
        f = BY_ID[field_id]
        return replace(f, name=self.renamed[field_id]) if field_id in self.renamed else f

    def fields(self) -> list[Field]:
        return [self.field(f.id) for f in FIELDS if f.id not in self.hidden_fields]

    def clause(self, name: str) -> Field | None:
        """The field that a JQL name stands for."""
        return next((f for f in self.fields() if name.lower() in (c.lower() for c in f.describe()["clauseNames"])), None)

    def custom_field(self, field_id: str) -> str:
        if field_id not in BY_ID or not BY_ID[field_id].custom:
            raise ApiError(400, f"no custom field '{field_id}'")
        return field_id

    def rename_field(self, field_id: str, name: str) -> None:
        self.renamed[self.custom_field(field_id)] = name

    def hide_field(self, field_id: str, hidden: bool) -> None:
        self.hidden_fields = (self.hidden_fields - {field_id}) | ({self.custom_field(field_id)} if hidden else set())

    def touched(self, issue_id: int) -> None:
        """An issue was written: search sees it now, or after the lag."""
        with self.lock:
            self.pending[issue_id] = time.monotonic() + self.index_lag
            self.catch_up()

    def filed(self, issue_id: int) -> None:
        """A file was added or removed: JQL sees it like any write."""
        with self.lock:
            self.con.execute("UPDATE issue SET has_files = EXISTS (SELECT 1 FROM attachment WHERE issue_id = $1) "
                             "WHERE id = $1", [issue_id])
            self.touched(issue_id)

    def freeze(self) -> None:
        with self.lock:
            self.catch_up()
            self.frozen = True

    def thaw(self) -> None:
        """The index takes in everything, also what its lag still holds back."""
        with self.lock:
            self.frozen = False
            self.pending = dict.fromkeys(self.pending, 0.0)
            self.catch_up()

    def catch_up(self) -> None:
        with self.lock:
            if self.frozen:
                return
            due = [i for i, at in self.pending.items() if at <= time.monotonic()]
            for issue_id in due:
                del self.pending[issue_id]
                self.con.execute("DELETE FROM searchable WHERE id = ?", [issue_id])
                self.con.execute("INSERT INTO searchable FROM issue WHERE id = ?", [issue_id])


CLOCK_OFFSET = dt.timedelta()  # of the site's clock against this machine's; one mock serves one site


def set_clock(seconds: float) -> None:
    global CLOCK_OFFSET
    CLOCK_OFFSET = dt.timedelta(seconds=seconds)


def now() -> dt.datetime:
    """UTC with milliseconds, as Jira stores it, by the site's clock."""
    t = dt.datetime.now(dt.timezone.utc).replace(tzinfo=None) + CLOCK_OFFSET
    return t.replace(microsecond=t.microsecond // 1000 * 1000)
