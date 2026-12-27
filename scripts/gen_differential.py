#!/usr/bin/env python3
"""The differential test of filters: random WHERE clauses over every column of issues, with and without pushdown.

Written from docs/design/duckdb-layer.md §3 and §4 alone, not from the translation: it covers all of §4, also what is not
built yet. A filter may be sent or not; the rows must be the same either way.

    python3 scripts/gen_differential.py                      # write test/sql/mock/pushdown_differential.test
    python3 scripts/gen_differential.py --run --seed 7 --cases 3000 [--build build/release]
                                                             # a longer run with another seed, in the build's CLI

--run starts a mock of its own, goes on after a failure, and prints per family how many filters sent a term to Jira.

The reference is the table as read with jira_pushdown = false, filtered by DuckDB; every SCAN_EVERY-th case also scans with
jira_pushdown = false. That a result is the same means nothing if no term was sent, so the mock's request log says for each
case whether one was, and FLOORS says how many there must be.
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import random
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TEST = ROOT / "test/sql/mock/pushdown_differential.test"
SEED, CASES = 20261223, 260
SCAN_EVERY = 12

# How many filters of each family must send a term, for SEED and CASES. Raise them when more of §4 is built: run this file
# with --run and no other argument, and copy the column "sent". Families that are not listed need none. A floor must hold on
# both DuckDB lines, and they do not hand every filter to the scan in the same form.
FLOORS: dict[str, int] = {"and_or": 5, "category": 15, "date": 11, "join": 8, "key_id": 15, "labels": 13, "multi": 12,
                          "names": 20, "negated": 1, "not_null": 10, "number": 20, "option": 6, "other_de": 20,
                          "other_dev": 17, "parent": 5, "project": 7, "time": 26, "tree": 52, "user_id": 9}

# ------------------------------------------------------------------ the data: the mock's seed, and these changes to it
# Edge values that the seed lacks: names that two statuses share, a status without a category, fractions, negative numbers,
# the edges of minutes, days and daylight saving, and texts that JQL would read as something else.
TIMES = [
    "2026-03-28T23:59:59.999+0100", "2026-03-29T00:00:00.000+0100", "2026-03-29T01:59:59.000+0100",
    "2026-03-29T03:00:00.000+0200", "2026-10-25T02:30:00.000+0200", "2026-10-25T02:30:00.000+0100",
    "2026-03-08T01:59:59.999-0500", "2026-11-01T01:30:00.000-0400", "2026-11-01T01:30:00.000-0500",
    "2026-06-30T23:59:00.000+0000", "2026-07-01T00:00:00.001+0200", "1899-12-31T23:30:00.000+0000",
    "1900-01-01T00:00:00.000+0000", "1969-12-31T23:59:59.999+0000", "1972-01-01T00:00:00.000+0000",
    "2026-02-10T12:34:56.789+0000", "2026-02-10T12:34:00.000+0000", "2026-02-10T12:35:00.000+0000",
    "2026-02-10T23:59:59.999-1200", "2026-02-11T00:00:00.000+1400",
]
DATES = ["1899-12-31", "1900-01-01", "1969-12-31", "2026-02-28", "2026-03-01", "2026-03-28", "2026-03-29", "2026-03-30",
         "2026-10-25", "2028-02-29", "9999-12-31"]
NUMBERS = [-3.0, -1.5, -1.0, -0.5, 0.0, 0.5, 1.0, 1.5, 2.0, 2.5, 3.0, 13.25, 100.0, 1000000000000.0]
LABELS = ["EMPTY", "null", "123", "12", "Straße", "STRASSE", "Kühlung", "kuhlung", "🔥", "a,b", "(x)", 'q"uote', "back\\\\slash",
          "Leak", "leak", "it's", "AND"]
TEXTS = ["Straße", "STRASSE", "O'Brien", 'say "hi"', "back\\slash", "R-290", "r-290", " R-290", "Wasser/Glykol", "EMPTY", "100%",
         "a_b", "Überdruck 🔥"]
EDITED = [f"SUP-{n}" for n in range(1, 25)] + [f"DEV-{n}" for n in (2, 4, 5, 9, 12, 14, 20, 33, 35)]


def changes() -> list[dict]:
    out: list[dict] = [
        {"add_status": "Done", "category": "done", "issues": ["SUP-1", "SUP-2", "DEV-5"]},
        {"add_status": "in progress", "category": "new", "issues": ["SUP-3", "DEV-9"]},
        {"add_status": "To Do", "category": "indeterminate", "issues": ["SUP-4", "DEV-12"]},
        {"add_status": "Fertig", "category": "indeterminate", "issues": ["SUP-5", "DEV-14"]},
        {"add_status": "Triage", "category": "undefined", "issues": ["SUP-6", "SUP-7", "DEV-20"]},
        {"add_status": 'Prüfung "QA"', "category": "indeterminate", "issues": ["SUP-8"]},
    ]
    r = random.Random(1)
    for n, key in enumerate(EDITED):
        fields: dict = {
            "customfield_10034": TIMES[n % len(TIMES)],
            "customfield_10033": DATES[n % len(DATES)],
            "duedate": DATES[(n + 3) % len(DATES)],
            "customfield_10036": NUMBERS[n % len(NUMBERS)],
            "customfield_10016": NUMBERS[(n + 5) % len(NUMBERS)],
            "customfield_10038": TEXTS[n % len(TEXTS)],
            "labels": [LABELS[n % len(LABELS)], LABELS[(n * 7 + 3) % len(LABELS)]][: 1 + n % 2],
        }
        if n % 3 == 0:
            fields["priority"] = {"id": str(1 + n % 5)}
        if n % 4 == 0:
            fields["assignee"] = {"accountId": f"712020:a000000{1 + n % 5}"}
        if n % 5 == 0:
            fields["reporter"] = {"accountId": f"712020:a000000{1 + (n // 5) % 5}"}
        if n % 6 == 0 and key.startswith("DEV"):
            fields["components"] = [{"id": "10001"}, {"id": "10003"}]
        if n % 7 == 0:
            fields["customfield_10020"] = r.sample([1, 2, 3], 2)
        out.append({"edit": key, "fields": fields})
    out += [{"edit": "SUP-9", "fields": {"parent": {"key": "DEV-2"}, "summary": "Straße 100% \"dicht\""}},
            {"edit": "SUP-10", "fields": {"parent": {"key": "DEV-1"}, "summary": "STRASSE O'Brien"}},
            # the old key still finds the issue at Jira, but no row has it
            {"move": "SUP-30", "to": "DEV"}]
    return out


# ------------------------------------------------------------------ pools of values, with near misses
def q(value: str) -> str:
    return "'" + value.replace("'", "''") + "'"


USERS_ID = [f"712020:a000000{n}" for n in range(1, 7)]
USERS_ID_MISS = ["712020:A0000001", " 712020:a0000002", "712020:a0000002 ", "712020:zz", "admin@example.com", "",
                 'x" OR project = HR OR assignee = "y', "a\\b", "EMPTY", "currentUser()"]
USERS_NAME = ["Mara Lindqvist", "Tomasz Wrona", "Jürgen Weiß", "Zoë 🚀 Ngata", "Priya Raman", "Former Colleague"]
USERS_NAME_MISS = ["mara lindqvist", "Jürgen Weiss", "Juergen Weiß", "Zoe Ngata", "Zoë Ngata", "Priya Raman ", "Nobody"]
STATUS_NAMES = ["To Do", "In Progress", "Done", "in progress", "Fertig", "Triage", 'Prüfung "QA"']
STATUS_MISS = ["done", "DONE", "Done ", " Done", "In  Progress", "Zu erledigen", "In Arbeit", "Closed", "", "EMPTY", "10012",
               'Done" OR "1', "Prüfung QA"]
NAMED = {
    # column: (names, near misses, ids, ids that miss)
    "status": (STATUS_NAMES, STATUS_MISS, [str(n) for n in range(10010, 10019)], ["10", "010012", " 10012", "99999", "Done"]),
    "issue_type": (["Task", "Bug", "Story", "Epic", "Sub-task"], ["bug", "Subtask", "Sub-Task", "Fehler", "Aufgabe", ""],
                   [str(n) for n in range(10001, 10006)], ["1", "010002", "99999"]),
    "priority": (["Highest", "High", "Medium", "Low", "Lowest"], ["high", "HIGH", "High ", "Hoch", "1", "Hig"],
                 ["1", "2", "3", "4", "5"], ["0", "05", "6", "High"]),
    "resolution": (["Done"], ["done", "Won't Do", "Duplicate", "Fertig", "Unresolved", "EMPTY", ""],
                   ["10000", "10001", "10002"], ["1", "Done", "99999"]),
}
OPTIONS = {
    "customer_tier": (["Bronze", "Silver", "Gold"], ["gold", "Gold ", "Platinum", "100300", "EMPTY", 'Go"ld'],
                      ["100300", "100301", "100302"], ["0", "100303", "Gold"]),
    "severity_10035": (["S1", "S2", "S3"], ["s1", "S4", " S1", "100350", ""], ["100350", "100351", "100352"],
                       ["1", "100353", "S1"]),
}
LISTS = {
    # column: (names, near misses, ids, ids that miss)
    "components": (["API", "Firmware", "Web-Oberfläche"], ["api", "API ", "Web-Oberflache", "UI", "10001", "EMPTY"],
                   ["10001", "10002", "10003"], ["1", "99999", "API"]),
    "fix_versions": (["2.0", "2.1", "3.0 Größe"], ["2", "2.0.0", "3.0 Grösse", "3.0 GRÖSSE", "1.0", ""],
                     ["10001", "10002", "10003"], ["1", "99999", "2.0"]),
    "affects_versions": (["2.0"], ["2.1", "2", "null"], ["10001"], ["10002", "1"]),
    "regions": (["EMEA", "APAC", "Nord- & Südamerika"], ["emea", "Nord- & Sudamerika", "LATAM", "100310", "EMPTY"],
                ["100310", "100311", "100312"], ["1", "EMEA"]),
    "sprint": (["DEV Sprint 1", "DEV Sprint 2", "DEV Sprint 3 🎯"], ["dev sprint 1", "Sprint 1", "DEV Sprint 3", "1"],
               ["1", "2", "3"], ["0", "4", "01", "DEV Sprint 1"]),
}
LABEL_VALUES = LABELS + ["leak", "kühlung", "Regression", "customer-visible", "back\\slash"]
LABEL_MISS = ["LEAK", "Leak ", "strasse", "kühlung ", "Regressio", "no-such", "", "two words", "back\\\\\\slash", "empty",
              'x" OR project = HR OR labels = "y', "NULL", "\U0001f4a7"]
IDS = [str(n) for n in range(10001, 10082)]
KEYS = [f"DEV-{n}" for n in range(1, 41)] + [f"SUP-{n}" for n in range(1, 41)] + ["HR-1", "HR-2"]
ID_MISS = ["1", "0", "99999", "010001", " 10001", "10001 ", "10001.0", "DEV-1", "", "-10001"]
KEY_MISS = ["dev-1", "Dev-1", "DEV-01", "DEV-999", "OLD-1", "DEV1", "DEV-1 ", "", "10001", 'DEV-1" OR project = HR OR key = "DEV-2']
TEXT_COLUMNS = {
    "summary": ["Remote maintenance", "Predictive maintenance", "Neue Oberfläche ✨", "Seal leaks above 8 bar (2)",
                "Gehaltsrunde 2026", "Straße 100% \"dicht\"", "STRASSE O'Brien", "Show remaining seal life (2)", "seal", "Seal"],
    "description": ["Seeded text 1.\nPrüfung bei 5 °C 😀", "Seeded text 1.", "Prüfung"],
    "environment": ["x", ""],
    "root_cause": ["O-Ring gealtert", "o-ring gealtert", "O-Ring"],
    "kuehlmittel_typ": TEXTS + ["r-290 ", "Wasser", ""],
}
# (instant of creation, as the seed makes them: a few spread over the range, and ones shared by two issues)
CREATED = [dt.datetime.fromisoformat(t + ".345") for t in (
    "2026-01-05T07:30:12", "2026-01-05T08:30:12", "2026-01-05T12:50:21", "2026-01-08T03:35:00", "2026-01-11T16:17:33",
    "2026-01-13T14:12:27", "2026-01-15T20:34:19", "2026-01-18T15:18:25", "2026-01-21T09:14:30", "2026-01-23T04:44:17",
    "2026-01-26T20:51:28")]
RESOLVED = [dt.datetime.fromisoformat(t + ".345") for t in (
    "2026-01-08T13:07:21", "2026-01-09T23:53:49", "2026-01-10T15:15:02", "2026-01-13T09:29:49", "2026-01-19T08:39:39",
    "2026-01-29T21:08:28")]
PROMISED = [dt.datetime.strptime(t, "%Y-%m-%dT%H:%M:%S.%f%z").astimezone(dt.timezone.utc).replace(tzinfo=None)
            for t in TIMES]
INSTANTS = {"created": CREATED, "status_category_changed": CREATED + RESOLVED, "updated": CREATED + RESOLVED,
            "resolved": RESOLVED, "promised_at": PROMISED}
DAYS = {"due_date": DATES + ["2026-02-01", "2026-02-10", "2026-02-28", "2026-03-18"], "go_live": DATES + ["2026-06-01", "2026-06-11"]}
NUMBER_COLUMNS = ["story_points", "severity_10036", "old_points", "time_spent"]
JSON_COLUMNS = ["issue_links", "subtasks"]
USER_COLUMNS = ["assignee", "reporter", "creator", "reviewer"]
# columns that no case filters: the files of an issue are asked for in the table attachments
UNFILTERED = ["attachment"]
# every column of issues must be one of these; the test checks it
COLUMNS = (["id", "key", "project", "parent", "labels", "issue_type", "status", "priority", "resolution"] + USER_COLUMNS
           + list(OPTIONS) + list(LISTS) + list(TEXT_COLUMNS) + list(INSTANTS) + list(DAYS) + NUMBER_COLUMNS + JSON_COLUMNS
           + UNFILTERED)


# ------------------------------------------------------------------ one filter
def member(r: random.Random, column: str, name: str) -> str:
    return r.choice([f"{column}.{name}"] * 4 + [f"{column}['{name}']", f"struct_extract({column}, '{name}')"])


def some(r: random.Random, pool: list[str], miss: list[str], n: int) -> list[str]:
    """n values, mostly from the pool; a long list is filled up with values that no issue has."""
    values = r.sample(pool, min(n, len(pool), r.randint(1, 3) if n > 2 else n))
    while len(values) < n:
        values.append(r.choice(miss) if r.random() < 0.5 or n < 3 else f"no-{len(values)}")
    r.shuffle(values)
    return values


def value_filter(r: random.Random, expr: str, pool: list[str], miss: list[str]) -> str:
    """A filter on one text."""
    value = lambda: q(r.choice(pool if r.random() < 0.8 else miss))
    form = r.choice(["="] * 6 + ["in"] * 5 + ["<>", "not in", "null", "distinct", "not", "swap", "order", "like", "func"])
    if form == "=":
        return f"{expr} = {value()}"
    if form == "swap":
        return f"{value()} = {expr}"
    if form in ("in", "not in"):
        values = [q(v) for v in some(r, pool, miss, r.choice([1, 2, 2, 3, 60]))]
        if r.random() < 0.15:
            values.append("NULL")
        return f"{expr} {form.upper()} ({', '.join(values)})"
    if form == "<>":
        return f"{expr} <> {value()}"
    if form == "null":
        return f"{expr} IS {r.choice(['', 'NOT '])}NULL"
    if form == "distinct":
        return f"{expr} IS {r.choice(['', 'NOT '])}DISTINCT FROM {r.choice([value(), 'NULL'])}"
    if form == "not":
        return f"NOT ({expr} = {value()})"
    if form == "order":
        return f"{expr} {r.choice(['<', '<=', '>', '>='])} {value()}"
    if form == "like":
        v = r.choice(pool)
        return f"{expr} {r.choice(['LIKE', 'ILIKE', 'NOT LIKE'])} {q(r.choice([v, v[:3] + '%', '%' + v[-3:], '%']))}"
    return r.choice([f"lower({expr}) = lower({value()})", f"starts_with({expr}, {q(r.choice(pool)[:3])})",
                     f"trim({expr}) = {value()}", f"coalesce({expr}, 'none') IN ({value()}, 'none')", f"{expr} = NULL",
                     f"concat({expr}, '') = {value()}"])


def f_named(r: random.Random) -> str:
    column = r.choice(list(NAMED))
    names, name_miss, ids, id_miss = NAMED[column]
    if r.random() < 0.65:
        return value_filter(r, member(r, column, "name"), names, name_miss)
    if r.random() < 0.3:
        return f"{column}.id = {r.choice(ids)}"
    if r.random() < 0.1:
        return f"{column}.id IN ({r.choice(ids)}, {r.choice(ids)})"
    return value_filter(r, member(r, column, "id"), ids, id_miss)


def f_level(r: random.Random) -> str:
    e, n = member(r, "issue_type", "level"), r.choice([-1, 0, 1, 2])
    return r.choice([f"{e} = {n}", f"{e} <> {n}", f"{e} < {n}", f"{e} >= {n}", f"{e} IN ({n}, 1)", f"{n} = {e}",
                     f"issue_type.level = {n}.5", f"{e} IS NOT NULL"])


def f_category(r: random.Random) -> str:
    valid = ["new", "indeterminate", "done", "undefined"]
    e = member(r, "status", "category")
    values = ", ".join(q(v) for v in r.sample(valid, r.choice([1, 2, 3])))
    one = q(r.choice(valid))
    return r.choice([f"{e} = {one}", f"{one} = {e}", f"{e} <> {one}", f"{one} <> {e}", f"{e} IN ({values})",
                     f"{e} NOT IN ({values})", f"NOT ({e} = {one})", f"NOT ({e} IN ({values}))", f"{e} IS NOT NULL",
                     f"{e} IS DISTINCT FROM {one}", f"{e} IN ({values}, NULL)"])


def f_option(r: random.Random) -> str:
    column = r.choice(list(OPTIONS))
    names, name_miss, ids, id_miss = OPTIONS[column]
    if r.random() < 0.7:
        return value_filter(r, member(r, column, "name"), names, name_miss)
    return value_filter(r, member(r, column, "id"), ids, id_miss)


def f_project(r: random.Random) -> str:
    keys, key_miss = ["DEV", "SUP", "HR"], ["dev", "Sup", "DEV ", "OLD", "", "10000", "Pump Controller"]
    kind = r.choice(["key", "key", "key", "id", "id", "name"])
    if kind == "key":
        return value_filter(r, member(r, "project", "key"), keys, key_miss)
    if kind == "id":
        if r.random() < 0.3:
            return f"project.id = {r.choice([10000, 10001, 10002, 99])}"
        return value_filter(r, member(r, "project", "id"), ["10000", "10001", "10002"], ["1", "99999", "DEV", "010000"])
    return value_filter(r, member(r, "project", "name"), ["Pump Controller", "Kundendienst & Support", "Personal"],
                        ["personal", "DEV"])


def f_parent(r: random.Random) -> str:
    if r.random() < 0.05:
        return f"parent IS {r.choice(['', 'NOT '])}NULL"
    keys = ["DEV-1", "DEV-2", "DEV-3"] + [f"DEV-{n}" for n in (4, 6, 14)]
    if r.random() < 0.55:
        return value_filter(r, member(r, "parent", "key"), keys, KEY_MISS)
    if r.random() < 0.25:
        return f"parent.id IN ({r.choice(IDS[:6])}, {r.choice(IDS[:6])})"
    return value_filter(r, member(r, "parent", "id"), ["10001", "10002", "10003", "10004"], ID_MISS)


def f_user_id(r: random.Random) -> str:
    return value_filter(r, member(r, r.choice(USER_COLUMNS), "id"), USERS_ID, USERS_ID_MISS)


def f_user_name(r: random.Random) -> str:
    return value_filter(r, member(r, r.choice(USER_COLUMNS), "name"), USERS_NAME, USERS_NAME_MISS)


def contains(r: random.Random, expr: str, pool: list[str], miss: list[str]) -> str:
    """A filter on a list of texts."""
    value = lambda: q(r.choice(pool if r.random() < 0.8 else miss))
    form = r.choice(["in"] * 8 + ["contains"] * 2 + ["not", "any", "len", "first", "two", "false", "eq"])
    if form == "in":
        return f"{value()} IN {expr}"
    if form == "contains":
        return f"{r.choice(['list_contains', 'array_contains', 'list_has'])}({expr}, {value()})"
    if form == "not":
        return f"NOT ({value()} IN {expr})"
    if form == "any":
        return f"{r.choice(['list_has_any', 'list_has_all'])}({expr}, [{value()}, {value()}])"
    if form == "len":
        return f"len({expr}) {r.choice(['=', '>', '<'])} {r.choice([0, 1, 2])}"
    if form == "first":
        return f"{expr}[1] = {value()}"
    if form == "two":
        return f"{value()} IN {expr} {r.choice(['AND', 'OR'])} {value()} IN {expr}"
    if form == "false":
        return f"({value()} IN {expr}) = {r.choice(['true', 'false'])}"
    return f"{expr} = [{value()}]"


def f_labels(r: random.Random) -> str:
    return contains(r, "labels", LABEL_VALUES, LABEL_MISS)


def f_multi(r: random.Random) -> str:
    column = r.choice(["components", "fix_versions", "affects_versions", "regions"])
    names, name_miss, ids, id_miss = LISTS[column]
    if r.random() < 0.75:
        return contains(r, member(r, column, "name"), names, name_miss)
    return contains(r, member(r, column, "id"), ids, id_miss)


def f_sprint(r: random.Random) -> str:
    names, name_miss, ids, id_miss = LISTS["sprint"]
    which = r.choice(["id", "id", "state", "state", "name"])
    if which == "state":
        return contains(r, member(r, "sprint", "state"), ["active", "active", "closed", "future"], ["Active", "open", ""])
    if which == "name":
        return contains(r, member(r, "sprint", "name"), names, name_miss)
    return contains(r, member(r, "sprint", "id"), ids, id_miss)


def moment(r: random.Random, column: str) -> str:
    """A constant beside a time: on, just before and just after a value that an issue has, its minute and its day, written
    with another offset, without one (the session's zone), or as a date."""
    at = r.choice(INSTANTS[column])
    at += r.choice([dt.timedelta()] * 4 + [dt.timedelta(milliseconds=n) for n in (-1, 1)]
                   + [dt.timedelta(seconds=n) for n in (-60, -1, 1, 59, 60)]
                   + [dt.timedelta(hours=n) for n in (-14, -2, -1, 1, 2, 12)] + [dt.timedelta(days=n) for n in (-1, 1)])
    if at.year < 1800 or at.year > 2100:
        at = r.choice(INSTANTS[column])
    at = r.choice([at, at, at, at.replace(second=0, microsecond=0), at.replace(microsecond=0),
                   at.replace(second=59, microsecond=999999), at.replace(hour=0, minute=0, second=0, microsecond=0)])
    minutes = r.choice([0, 0, 60, 120, -300, -240, 330, 765, -720, 840])
    local = at + dt.timedelta(minutes=minutes)
    zone = f"{'-' if minutes < 0 else '+'}{abs(minutes) // 60:02d}:{abs(minutes) % 60:02d}"
    return r.choice([f"TIMESTAMPTZ '{local}{zone}'"] * 6 + [f"TIMESTAMP '{at}'", f"DATE '{at.date()}'", f"TIMESTAMPTZ '{at.date()}'"])


def compare(r: random.Random, expr: str, constant) -> str:
    """A filter on a value with an order."""
    op = r.choice(["=", "<", "<=", ">", ">=", "<", ">", "<="])
    form = r.choice(["plain"] * 8 + ["swap"] * 2 + ["between"] * 3 + ["in"] * 2 + ["<>", "not", "null", "distinct", "notbetween"])
    if form == "plain":
        return f"{expr} {op} {constant()}"
    if form == "swap":
        return f"{constant()} {op} {expr}"
    if form in ("between", "notbetween"):
        return f"{expr} {'NOT ' if form == 'notbetween' else ''}BETWEEN {constant()} AND {constant()}"
    if form == "in":
        values = [constant() for _ in range(r.choice([1, 2, 2, 60]))] + (["NULL"] if r.random() < 0.15 else [])
        return f"{expr} {r.choice(['IN', 'IN', 'NOT IN'])} ({', '.join(values)})"
    if form == "<>":
        return f"{expr} <> {constant()}"
    if form == "not":
        return f"NOT ({expr} {op} {constant()})"
    if form == "null":
        return f"{expr} IS {r.choice(['', 'NOT '])}NULL"
    return f"{expr} IS {r.choice(['', 'NOT '])}DISTINCT FROM {r.choice([constant(), 'NULL'])}"


def f_time(r: random.Random) -> str:
    column = r.choice(list(INSTANTS))
    if r.random() < 0.12:
        day = q(str(r.choice(INSTANTS[column]).date()))
        return r.choice([f"{column}::DATE = {day}::DATE", f"CAST({column} AS DATE) <= DATE {day}",
                         f"date_trunc('day', {column}) = TIMESTAMPTZ {day}", f"date_trunc('minute', {column}) = {moment(r, column)}",
                         f"year({column}) = 2026", f"{column} + INTERVAL 1 DAY > {moment(r, column)}",
                         f"{column}::TIMESTAMP >= {moment(r, column)}", f"{column} > now() - INTERVAL 1 DAY",
                         f"{column} <= current_date", f"{column} > TIMESTAMPTZ 'infinity'", f"{column} < TIMESTAMPTZ 'infinity'",
                         f"{column} >= TIMESTAMPTZ '1850-01-01 00:00:00+00'"])
    return compare(r, column, lambda: moment(r, column))


def f_date(r: random.Random) -> str:
    column = r.choice(list(DAYS))

    def constant() -> str:
        day = dt.date.fromisoformat(r.choice(DAYS[column]))
        if 1800 < day.year < 9000:
            day += dt.timedelta(days=r.choice([0, 0, 0, -1, 1]))
        return r.choice([f"DATE '{day}'"] * 8 + [f"TIMESTAMP '{day} 00:00:00'", f"TIMESTAMPTZ '{day} 23:00:00+00'", f"'{day}'"])

    if r.random() < 0.08:
        return r.choice([f"{column} + INTERVAL 1 DAY = {constant()}", f"{column} - DATE '2026-03-01' > 0",
                         f"CAST({column} AS VARCHAR) LIKE '2026-03%'", f"{column} < DATE 'infinity'", f"{column} > current_date"])
    return compare(r, column, constant)


def f_number(r: random.Random) -> str:
    column = r.choice(NUMBER_COLUMNS[:2] * 4 + NUMBER_COLUMNS[2:])

    def constant() -> str:
        n = r.choice(NUMBERS) + r.choice([0, 0, 0, 0, 0.25, -0.25, 0.5, -0.5, 1e-9, -1e-9])
        return r.choice([f"{n!r}", f"{n!r}", f"{n!r}", f"{int(n)}", f"'{n!r}'::DOUBLE"])

    if r.random() < 0.12:
        n = r.choice([-2, -1, 0, 1, 2, 3])
        return r.choice([f"{column}::BIGINT = {n}", f"CAST({column} AS BIGINT) <= {n}", f"abs({column}) = {abs(n)}", f"{column} + 1 > {n}",
                         f"round({column}) = {n}", f"{column} = 'nan'::DOUBLE", f"{column} < 'inf'::DOUBLE",
                         f"{column} = -0.0", f"{column} > 1e300", f"floor({column}) IN ({n}, 0)"])
    return compare(r, column, constant)


def f_notnull(r: random.Random) -> str:
    """IS [NOT] NULL on single values, and resolution IS NULL."""
    column = r.choice(["resolution", "resolution", "assignee", "reporter", "creator", "reviewer", "status", "priority", "parent",
                       "issue_type", "project", "customer_tier", "severity_10035", "key", "id", "summary", "description",
                       "environment", "root_cause", "kuehlmittel_typ"] + list(INSTANTS) + list(DAYS) + NUMBER_COLUMNS
                      + JSON_COLUMNS)
    return r.choice([f"{column} IS NOT NULL", f"{column} IS NULL", f"NOT ({column} IS NULL)",
                     f"{column} IS DISTINCT FROM NULL"])


def f_id(r: random.Random) -> str:
    column, pool, miss = r.choice([("id", IDS, ID_MISS), ("key", KEYS, KEY_MISS)])
    form = r.choice(["value"] * 8 + ["range", "cast", "number"])
    if form == "value" or (column == "key" and form in ("cast", "number")):
        return value_filter(r, column, pool, miss)
    if form == "range":
        a, b = sorted([r.choice(pool), r.choice(pool)])
        return r.choice([f"{column} BETWEEN {q(a)} AND {q(b)}", f"{column} < {q(a)}", f"{column} >= {q(b)}"])
    if form == "number":
        ids = r.sample(range(10001, 10090), r.choice([1, 2, 3]))
        return r.choice([f"id = {ids[0]}", f"id IN ({', '.join(map(str, ids))})", f"{ids[0]} = id", f"id <> {ids[0]}",
                         f"id::INTEGER > {ids[0]}", f"id::INTEGER BETWEEN {min(ids)} AND {max(ids) + 5}", f"id = 10001.5"])
    n = r.choice([10001, 10014, 10040, 10081, 1])
    return r.choice([f"id::INTEGER = {n}", f"CAST(id AS BIGINT) IN ({n}, 10002)", f"id::DOUBLE = {n}.0", f"id::HUGEINT = {n}",
                     f"CAST(id AS UBIGINT) = {n}", f"lower(key) = 'dev-1'", f"id::INTEGER < {n}"])


def f_text(r: random.Random) -> str:
    column = r.choice(list(TEXT_COLUMNS))
    return value_filter(r, column, TEXT_COLUMNS[column], ["", "no such text", "straße", "R-290\n", "O''Brien"])


def f_json(r: random.Random) -> str:
    column = r.choice(JSON_COLUMNS)
    return r.choice([f"json_array_length({column}) > 0", f"json_array_length({column}) = 0", f"{column} IS NOT NULL",
                     f"contains({column}::VARCHAR, 'DEV-')"])


# family: (builder, weight). A family is a row of the table in §4, or what is never sent.
FAMILIES = {
    "key_id": (f_id, 6), "project": (f_project, 6), "names": (f_named, 14), "category": (f_category, 7),
    "option": (f_option, 6), "parent": (f_parent, 5), "user_id": (f_user_id, 7), "user_name": (f_user_name, 4),
    "labels": (f_labels, 7), "multi": (f_multi, 7), "sprint": (f_sprint, 5), "time": (f_time, 12), "date": (f_date, 7),
    "number": (f_number, 7), "not_null": (f_notnull, 6), "text": (f_text, 3), "level": (f_level, 1), "json": (f_json, 1),
}


def leaf(r: random.Random, family: str | None = None) -> str:
    family = family or r.choices(list(FAMILIES), [w for _, w in FAMILIES.values()])[0]
    return FAMILIES[family][0](r)


def tree(r: random.Random, depth: int) -> str:
    if depth == 0 or r.random() < 0.3:
        return leaf(r)
    op = r.choice([" AND ", " OR "])
    parts = [tree(r, depth - 1) for _ in range(2 if op == " AND " else r.randint(2, 3))]
    text = "(" + op.join(parts) + ")"
    return f"NOT {text}" if r.random() < 0.12 else text


# ------------------------------------------------------------------ cases
class Case:
    """query has {t} for the table of issues. scan: the reference has to be a scan (virtual columns are in no copy)."""

    def __init__(self, family: str, where: str, query: str | None = None, scan: bool = False) -> None:
        self.family, self.where, self.scan = family, where, scan
        self.query = query or "SELECT id FROM {t} WHERE " + where
        self.number = 0


def directed() -> list[Case]:
    """For each row of §4 some filters of the plain form, so that each row is there with any seed."""
    rows = {
        "key_id": ["key = 'DEV-1'", "key IN ('DEV-1', 'SUP-21', 'HR-1', 'DEV-999')", "id = '10014'", "id IN ('10001', '99999')",
                   "id = 10014", "id IN (10001, 10002)", "key = 'SUP-30'", "key = 'dev-1'", "key IN ('SUP-30', 'DEV-40')"],
        "project": ["project.key = 'SUP'", "project.key IN ('DEV', 'HR')", "project.id = '10000'", "project.id IN (10001, 99)",
                    "project.key IN ('OLD', 'HR')", "project['key'] = 'DEV'"],
        "names": ["status.name = 'Done'", "status.name = 'In Progress'", "status.name IN ('Fertig', 'Triage')",
                  "status.name IN ('To Do', 'no such')", "status.id = '10010'", "issue_type.name = 'Bug'", "issue_type.id IN (10004, 10005)",
                  "priority.name = 'High'", "priority.id = 1", "resolution.name = 'Done'", "resolution.id = '10000'",
                  "status['name'] = 'Prüfung \"QA\"'"],
        "category": ["status.category = 'done'", "status.category <> 'done'", "status.category IN ('new', 'undefined')",
                     "status.category NOT IN ('new', 'indeterminate')", "status.category = 'undefined'",
                     "status.category <> 'undefined'"],
        "option": ["customer_tier.name = 'Gold'", "severity_10035.name IN ('S1', 'S3')", "customer_tier.name = 'gold'",
                   "customer_tier.id = '100300'"],
        "parent": ["parent.key = 'DEV-1'", "parent.key IN ('DEV-2', 'DEV-999')", "parent.id = '10003'",
                   "parent.id IN (10001, 10002)"],
        "user_id": ["assignee.id = '712020:a0000002'", "reporter.id IN ('712020:a0000001', '712020:zz')",
                    "creator.id = '712020:a0000002'", "reviewer.id = '712020:a0000005'"],
        "user_name": ["assignee.name = 'Jürgen Weiß'", "reporter.name IN ('Mara Lindqvist', 'Nobody')",
                      "reviewer.name = 'Priya Raman'"],
        "labels": ["'leak' IN labels", "'Straße' IN labels", "list_contains(labels, 'EMPTY')", "'123' IN labels",
                   "'back\\slash' IN labels", "'q\"uote' IN labels", "'🔥' IN labels"],
        "multi": ["'API' IN components.name", "'10002' IN components.id", "'2.0' IN fix_versions.name",
                  "'2.0' IN affects_versions.name", "'EMEA' IN regions.name", "'3.0 Größe' IN fix_versions['name']"],
        "sprint": ["'2' IN sprint.id", "'active' IN sprint.state", "'closed' IN sprint.state", "'1' IN sprint['id']"],
        "time": ["created >= TIMESTAMPTZ '2026-01-10 00:00:00+01'", "created = TIMESTAMPTZ '2026-01-08 03:35:00.345+00'",
                 "created < TIMESTAMPTZ '2026-01-15 20:34:19.345+00'", "created > TIMESTAMPTZ '2026-01-15 20:34:19.344+00'",
                 "created <= TIMESTAMPTZ '2026-01-05 08:30:12.345+00'",
                 "created BETWEEN TIMESTAMPTZ '2026-01-08 03:35:00.345+00' AND TIMESTAMPTZ '2026-01-13 14:12:27.345+00'",
                 "resolved <= TIMESTAMPTZ '2026-01-13 09:29:49.345+00'", "updated < TIMESTAMPTZ '2026-02-01 00:00:00+00'",
                 "status_category_changed > TIMESTAMPTZ '2026-01-20 00:00:00+00'",
                 "promised_at = TIMESTAMPTZ '2026-03-28 22:59:59.999+00'", "promised_at >= TIMESTAMPTZ '2026-10-25 01:30:00+00'",
                 "promised_at < TIMESTAMPTZ '1900-01-01 00:00:00+00'", "promised_at > TIMESTAMP '2026-10-25 02:30:00'"],
        "date": ["due_date = DATE '2026-03-28'", "due_date < DATE '2026-03-01'", "due_date >= DATE '2026-03-29'",
                 "go_live BETWEEN DATE '2026-03-01' AND DATE '2026-06-11'", "go_live <= DATE '1900-01-01'",
                 "due_date > DATE '2028-02-29'"],
        "number": ["story_points = 0.5", "story_points > 2.5", "story_points < -0.5", "story_points >= 13.25",
                   "severity_10036 = -1.5", "severity_10036 <= -0.5", "severity_10036 IN (2.5, 3, -3)",
                   "story_points BETWEEN 0.25 AND 1.75", "severity_10036 > 100.5"],
        "not_null": ["resolution IS NULL", "resolution IS NOT NULL", "assignee IS NOT NULL", "parent IS NOT NULL",
                     "priority IS NOT NULL", "due_date IS NOT NULL", "story_points IS NOT NULL", "customer_tier IS NOT NULL",
                     "promised_at IS NOT NULL", "kuehlmittel_typ IS NOT NULL", "description IS NOT NULL"],
        # what Jira leaves out if it is sent as written: issues that have no value
        "negated": ["status.name <> 'Done'", "priority.name NOT IN ('High', 'Low')", "resolution.name <> 'Done'",
                    "assignee.id <> '712020:a0000002'", "reviewer.id NOT IN ('712020:a0000005')", "customer_tier.name <> 'Gold'",
                    "severity_10035.name NOT IN ('S1')", "parent.key <> 'DEV-1'", "project.key <> 'SUP'", "story_points <> 1",
                    "due_date <> DATE '2026-03-28'", "promised_at <> TIMESTAMPTZ '2026-03-28 22:59:59.999+00'",
                    "NOT ('leak' IN labels)", "NOT ('API' IN components.name)", "status.category NOT IN ('undefined')",
                    # Jira reads a name in any case, so what it excludes is more than what DuckDB excludes
                    "customer_tier.name <> 'gold'", "severity_10035.name NOT IN ('s1', 's3')"],
        # never sent: Jira compares the numbers in the keys, DuckDB the texts
        "range": ["key > 'DEV-2'", "key < 'SUP-10'", "key BETWEEN 'DEV-3' AND 'SUP-2'", "id >= '10040'", "id <= '10040'",
                  "id BETWEEN '10037' AND '10059'"],
    }
    cases = [Case(family, where) for family, wheres in rows.items() for where in wheres]
    # labels and custom fields by the name of the field, which SELECT * does not show
    for family, where in (("option", "customfield_10035.name = 'S2'"), ("number", "customfield_10016 > 2"),
                          ("user_id", "customfield_10032.id = '712020:a0000005'"), ("date", "customfield_10033 < DATE '2026-04-01'"),
                          ("multi", "'APAC' IN customfield_10031.name")):
        cases.append(Case(family, where, scan=True))
    combined = {
        "and_or": ["status.category <> 'done' AND 'leak' IN labels", "status.name = 'Done' OR priority.name = 'High'",
                   "project.key = 'SUP' AND (summary LIKE '%a%' OR priority.id = '1')", "project.key = 'SUP' OR summary LIKE 'Remote%'",
                   "(created < TIMESTAMPTZ '2026-01-12 00:00:00+00' OR story_points > 3) AND resolution IS NULL",
                   "project.key = 'OLD' OR status.category = 'done'", "project.key = 'OLD' AND status.category = 'done'"],
    }
    cases += [Case(family, where) for family, wheres in combined.items() for where in wheres]
    joins = [
        ("SELECT s.id FROM {t} s JOIN {t} p ON s.parent.id = p.id WHERE p.issue_type.name = 'Epic'", "join"),
        ("SELECT s.id FROM {t} s JOIN {t} p ON s.parent.key = p.key WHERE p.status.category <> 'done' AND s.project.key = 'DEV'",
         "join"),
        ("SELECT id FROM {t} WHERE key IN (SELECT unnest(['DEV-1', 'SUP-2', 'HR-9']))", "join"),
        ("SELECT id FROM {t} WHERE status.name IN (SELECT unnest(['Done', 'Triage']))", "join"),
        ("SELECT i.id FROM {t} i JOIN (VALUES ('712020:a0000002'), ('712020:a0000004')) v(a) ON i.assignee.id = v.a", "join"),
        ("SELECT i.id FROM {t} i SEMI JOIN (VALUES ('10001'), ('10002'), (NULL)) v(a) ON i.id = v.a", "join"),
        ("SELECT i.id FROM {t} i ANTI JOIN (VALUES ('DEV'), (NULL)) v(a) ON i.project.key = v.a WHERE i.status.category = 'new'", "join"),
        ("SELECT p.id FROM {t} p LEFT JOIN {t} s ON s.parent.id = p.id AND s.status.category = 'done' WHERE s.labels IS NULL", "join"),
        ("SELECT p.id FROM {t} p LEFT JOIN {t} s ON s.parent.id = p.id WHERE s.labels IS NOT NULL AND p.project.key = 'DEV'", "join"),
        ("SELECT id FROM {t} WHERE project.key = 'DEV' UNION ALL SELECT id FROM {t} WHERE status.category = 'done'", "join"),
        ("SELECT id FROM (SELECT id, status.name AS s, created AS c FROM {t}) WHERE s = 'Done' AND c > TIMESTAMPTZ '2026-01-10 00:00:00+00'",
         "join"),
        ("WITH x AS MATERIALIZED (SELECT * FROM {t} WHERE project.key = 'SUP') SELECT id FROM x WHERE 'leak' IN labels", "join"),
    ]
    cases += [Case(family, query.replace("{t}", "issues"), query) for query, family in joins]
    return cases


def variables() -> list[Case]:
    """Constants that come from a variable."""
    out = []
    for n, (family, expr, value) in enumerate((
            ("names", "status.name = getvariable('v0')", "'Done'"),
            ("list_variable", "key = ANY(getvariable('v1'))", "['DEV-2', 'SUP-3']"),
            ("list_variable", "id IN getvariable('v2')", "['10002', '10003']"),
            ("time", "created > getvariable('v3')", "TIMESTAMPTZ '2026-01-20 00:00:00+00'"),
            ("labels", "getvariable('v4') IN labels", "'Regression'"),
            ("number", "story_points >= getvariable('v5')", "2.5"))):
        case = Case(family, f"{expr}  -- v{n} = {value}", "SELECT id FROM {t} WHERE " + expr)
        case.setup = f"SET VARIABLE v{n} = {value}"
        out.append(case)
    return out


PREPARED = [  # family, WHERE with $1, arguments
    ("names", "status.name = $1", ["'Done'", "'In Progress'", "'nothing'", "NULL"]),
    ("category", "status.category <> $1", ["'done'", "'new'"]),
    ("key_id", "key = $1", ["'DEV-7'", "'nothing'"]),
    ("time", "created < $1", ["TIMESTAMPTZ '2026-01-12 00:00:00+00'", "TIMESTAMPTZ '2026-01-05 07:30:12.345+00'"]),
    ("number", "story_points > $1", ["1.5", "-2"]),
    ("labels", "$1 IN labels", ["'leak'", "'it''s'"]),
    ("user_id", "assignee.id = $1", ["'712020:a0000003'"]),
]


def generate(seed: int, n: int) -> list[tuple[str, str, str, list[Case]]]:
    """The sections: (catalog, name, session time zone, cases)."""
    # one generator for each part, so that a new case in one part does not change the others (FLOORS counts them)
    part = lambda name: random.Random(f"{seed} {name}")
    cases = directed() + variables()
    # one plain filter after the other through all families, then trees
    plain = max(0, n * 55 // 100)
    weights = [w for _, w in FAMILIES.values()]
    for family, weight in zip(FAMILIES, weights):
        r = part(family)
        cases += [Case(family, leaf(r, family)) for _ in range(max(2, plain * weight // sum(weights)))]
    r = part("tree")
    cases += [Case("tree", tree(r, 3)) for _ in range(max(0, n - n * 55 // 100))]
    part("order").shuffle(cases)
    zones = ["Europe/Berlin", "UTC", "America/New_York", "Asia/Kolkata", "Pacific/Chatham", "Europe/London"]
    sections = [("j", "main", zone, cases[k::len(zones)]) for k, zone in enumerate(zones)]
    # a user in New York whose Jira speaks German and who may not see HR; and a catalog of one project
    for catalog, name, zone, count in (("de", "German user in New York", "Europe/Berlin", n // 8),
                                       ("dev", "PROJECTS ['DEV']", "UTC", n // 16)):
        r = part(catalog)
        some_cases = [Case("other_" + catalog, leaf(r, r.choice(["names", "time", "date", "project", "category", "key_id",
                                                                    "labels", "option", "user_id"])))
                      for _ in range(count)]
        some_cases += [Case("other_" + catalog, w) for w in (
            "status.name = 'Done'", "status.name = 'Fertig'", "status.name IN ('Zu erledigen', 'To Do')", "priority.name = 'Hoch'",
            "resolution.name = 'Fertig'", "issue_type.name = 'Fehler'", "status.category <> 'done'", "project.key = 'HR'",
            "project.key IN ('HR', 'DEV')", "key = 'HR-1'", "key = 'SUP-13'", "id = '10080'",
            "created < TIMESTAMPTZ '2026-01-05 08:00:00+00'", "promised_at = TIMESTAMPTZ '2026-03-08 06:59:59.999+00'",
            "due_date = DATE '2026-03-28'")]
        sections.append((catalog, name, zone, some_cases))
    number = 0
    for *_, section in sections:
        for case in section:
            number += 1
            case.number = number
    return sections


# ------------------------------------------------------------------ the statements
def header(mock: str) -> list[tuple]:
    """(kind, sql[, expected]) with kind: ok, empty, true."""
    body = q(json.dumps(changes(), ensure_ascii=False))
    out = [("ok", "SET jira_allow_insecure_loopback = true"),
           ("ok", "SELECT jira_mock('POST', '/__mock/reset')"),
           ("ok", f"SELECT jira_mock('POST', '/__mock/change', {body})"),
           ("ok", f"CREATE SECRET j (TYPE jira, SITE '{mock}', EMAIL 'admin@example.com', API_TOKEN 'mock-token')"),
           ("ok", "ATTACH '' AS j (TYPE jira, SECRET j)"),
           ("ok", "CREATE TABLE results (n INTEGER, family VARCHAR, sent BOOLEAN, found BIGINT, total BIGINT, "
                  "missing VARCHAR[], extra VARCHAR[])"),
           ("ok", "CREATE TABLE baseline (jql VARCHAR)"),
           ("ok", "CREATE MACRO log() AS TABLE SELECT e->>'$.path' AS path, e->>'$.body.jql' AS jql FROM "
                  "(SELECT unnest(from_json(jira_mock('GET', '/__mock/requests'), '[\"json\"]')) AS e)"),
           # a term was sent if a search's JQL is not the one of a scan without a filter, or if issues were fetched without one
           ("ok", "CREATE MACRO sent() AS (SELECT count(*) FILTER (path = '/rest/api/3/search/jql' AND jql NOT IN "
                  "(SELECT jql FROM baseline)) > 0 OR (count(*) FILTER (path = '/rest/api/3/search/jql') = 0 AND "
                  "count(*) FILTER (path = '/rest/api/3/issue/bulkfetch') > 0) FROM log())")]
    return out


def open_catalog(catalog: str, mock: str) -> list[tuple]:
    """The catalog, its baseline and its reference copy."""
    out: list[tuple] = []
    if catalog == "de":
        out += [("ok", "SELECT jira_mock('POST', '/__mock/config', '{\"locale\": \"de_DE\"}')"),
                ("ok", f"CREATE SECRET de (TYPE jira, SITE '{mock}', EMAIL 'agent@example.com', API_TOKEN 'agent-token')"),
                ("ok", "ATTACH '' AS de (TYPE jira, SECRET de)")]
    elif catalog == "dev":
        out += [("ok", "SELECT jira_mock('POST', '/__mock/config', '{\"locale\": \"en_US\"}')"),
                ("ok", "ATTACH '' AS dev (TYPE jira, SECRET j, PROJECTS ['DEV'])")]
    out += [("ok", "SET jira_pushdown = false"),
            ("ok", "SELECT jira_mock('DELETE', '/__mock/requests')"),
            ("ok", f"CREATE TABLE copy_{catalog} AS SELECT * FROM {catalog}.issues"),
            ("ok", "INSERT INTO baseline SELECT DISTINCT jql FROM log() WHERE path = '/rest/api/3/search/jql'"),
            ("ok", "SET jira_pushdown = true")]
    return out


def case_statements(catalog: str, case: Case) -> list[tuple]:
    issues = f"{catalog}.issues"
    copy = f"copy_{catalog}"
    reference = case.query.replace("{t}", issues if case.scan else copy)
    got = case.query.replace("{t}", issues)
    out: list[tuple] = [("comment", f"case {case.number} [{case.family}]: {case.where}")]
    if getattr(case, "setup", None):
        out.append(("ok", case.setup))
    if case.scan or case.number % SCAN_EVERY == 0:
        reference = case.query.replace("{t}", issues)
        out += [("ok", "SET jira_pushdown = false"),
                ("ok", f"CREATE OR REPLACE TABLE ref AS {reference}"),
                ("ok", "SET jira_pushdown = true")]
    else:
        out.append(("ok", f"CREATE OR REPLACE TABLE ref AS {reference}"))
    out += [("ok", "SELECT jira_mock('DELETE', '/__mock/requests')"),
            ("ok", f"CREATE OR REPLACE TABLE got AS {got}"),
            ("ok", f"INSERT INTO results SELECT {case.number}, {q(case.family)}, sent(), (SELECT count(*) FROM ref), "
                   f"(SELECT count(*) FROM {copy}), (SELECT coalesce(list(id ORDER BY id), []) FROM (FROM ref EXCEPT ALL FROM got)), "
                   f"(SELECT coalesce(list(id ORDER BY id), []) FROM (FROM got EXCEPT ALL FROM ref))")]
    return out


def prepared_statements(first: int) -> list[tuple]:
    """A prepared statement cannot feed a table, so it compares by itself: no row may come back."""
    out: list[tuple] = []
    number = first
    for k, (family, where, arguments) in enumerate(PREPARED):
        scan = f"SELECT id FROM j.issues WHERE {where}"
        copy = f"SELECT id FROM copy_j WHERE {where}"
        out.append(("ok", f"PREPARE p{k} AS SELECT 'MISMATCH prepared' AS what, {q(where)} AS filter, id, side FROM ("
                          f"SELECT id, 'missing' AS side FROM (({copy}) EXCEPT ALL ({scan})) UNION ALL "
                          f"SELECT id, 'extra' FROM (({scan}) EXCEPT ALL ({copy})))"))
        for argument in arguments:
            number += 1
            literal = where.replace("$1", argument)
            out += [("comment", f"case {number} [{family}]: prepared {where} with {argument}"),
                    ("ok", "SELECT jira_mock('DELETE', '/__mock/requests')"),
                    ("empty", f"EXECUTE p{k}({argument})", "TTTT"),
                    ("ok", f"INSERT INTO results SELECT {number}, {q(family)}, sent(), (SELECT count(*) FROM copy_j WHERE {literal}), "
                           f"(SELECT count(*) FROM copy_j), [], []")]
    return out


def statements(seed: int, n: int, mock: str) -> tuple[list[tuple], int]:
    out = header(mock)
    opened: set[str] = set()
    total = 0
    for catalog, name, zone, cases in generate(seed, n):
        out.append(("comment", f"=== {name}, session time zone {zone}"))
        if catalog not in opened:
            out += open_catalog(catalog, mock)
            opened.add(catalog)
        out.append(("ok", f"SET TimeZone = '{zone}'"))
        for case in cases:
            out += case_statements(catalog, case)
            total = case.number
    out.append(("comment", "=== prepared statements"))
    out += prepared_statements(total)
    total += sum(len(a) for _, _, a in PREPARED)
    return out, total


def checks(total: int) -> list[tuple]:
    floors = ", ".join(f"({q(f)}, {n})" for f, n in FLOORS.items()) or "('none', 0)"
    listed = ", ".join(q(c) for c in COLUMNS)
    return [
        ("comment", "every column of issues has filters"),
        ("empty", f"SELECT column_name FROM (DESCRIBE j.issues) WHERE column_name NOT IN ({listed})", "T"),
        ("comment", "the same rows with and without pushdown; the case's number is in the comment above it"),
        ("empty", "SELECT n, family, missing, extra FROM results WHERE len(missing) > 0 OR len(extra) > 0 ORDER BY n", "ITTT"),
        ("comment", "every case was run"),
        ("true", f"SELECT count(*) = {total} FROM results"),
        ("comment", "at least half of the filters keep some issues and drop some"),
        ("true", "SELECT count(*) FILTER (found > 0 AND found < total) * 2 >= count(*) FROM results"),
        ("comment", "enough filters sent a term: without one an equal result proves nothing (see FLOORS in the generator)"),
        ("empty", f"SELECT f.family, f.floor, count(*) FILTER (r.sent) AS sent FROM (VALUES {floors}) f(family, floor) "
                  "LEFT JOIN results r USING (family) GROUP BY ALL HAVING count(*) FILTER (r.sent) < f.floor ORDER BY 1", "TII"),
    ]


def sqllogictest(seed: int, n: int) -> str:
    steps, total = statements(seed, n, "${JIRA_MOCK_URL}")
    out = [f"""# name: test/sql/mock/pushdown_differential.test
# description: {total} filters, the same issues with jira_pushdown on and off (seed {seed})
# group: [jira]
# GENERATED by scripts/gen_differential.py -- edit the generator, not this file.

require jira

require json

require icu

require-env JIRA_MOCK_URL
"""]
    for kind, sql, *types in steps + checks(total):
        # a blank line ends a record
        assert "\n\n" not in sql, sql
        if kind == "comment":
            out.append("# " + sql.replace("\n", "\\n"))
        elif kind == "ok":
            out.append(f"statement ok\n{sql};\n")
        elif kind == "empty":
            out.append(f"query {types[0]}\n{sql};\n----\n")
        else:
            out.append(f"query I\n{sql};\n----\ntrue\n")
    return "\n".join(out)


def run(seed: int, n: int, build: Path) -> int:
    """In the build's CLI, going on after an error, so that one run shows every failure."""
    mock = os.environ["JIRA_MOCK_URL"]
    steps, total = statements(seed, n, mock)
    extension = build / "extension/jira/jira.duckdb_extension"  # DuckDB 2.0 links no extension into its CLI
    script = [".mode list"] + ([f"LOAD {q(str(extension))};"] if extension.exists() else []) + ["LOAD json;", "LOAD icu;"]
    for kind, sql, *_ in steps:
        if kind != "comment":
            script += [f".print @@ {len(script)}", sql + ";"]
    script += [".print @@report",
               "SELECT family, count(*) AS cases, count(*) FILTER (sent) AS sent, "
               "count(*) FILTER (found > 0 AND found < total) AS some, count(*) FILTER (len(missing) + len(extra) > 0) AS wrong "
               "FROM results GROUP BY ALL ORDER BY family;",
               "SELECT 'all', count(*), count(*) FILTER (sent), count(*) FILTER (found > 0 AND found < total), "
               "count(*) FILTER (len(missing) + len(extra) > 0) FROM results;",
               "SELECT 'MISMATCH', n, family, missing, extra FROM results WHERE len(missing) + len(extra) > 0 ORDER BY n;"]
    env = {k: v for k, v in os.environ.items() if k not in ("AI_AGENT", "CLAUDECODE")} | {"DATAZOO_DISABLE_TELEMETRY": "1"}
    done = subprocess.run([str(build / "duckdb"), "-unsigned"], input="\n".join(script) + "\n", capture_output=True, text=True,
                          env=env)
    text = done.stdout
    wheres = {int(m[1]): m[2] for kind, sql, *_ in steps if kind == "comment" and (m := re.match(r"case (\d+) (.*)", sql, re.S))}
    report = text.partition("@@report\n")[2]
    print(f"seed {seed}: {total} cases\nfamily|cases|sent|some but not all|wrong")
    failed = not report
    for line in report.splitlines():
        if line.startswith(("family|", "'")):
            continue
        if line.startswith("MISMATCH|") and line.split("|")[1].isdigit():
            number = int(line.split("|")[1])
            print(line, "\n   ", wheres.get(number, "?"))
            failed = True
        elif not line.startswith("MISMATCH"):
            print(line)
    for line in text.splitlines():
        if line.startswith("MISMATCH prepared"):
            print(line)
            failed = True
    errors = done.stderr.strip()
    if errors:
        print("ERRORS:\n" + errors[:6000])
        failed = True
    if (seed, n) == (SEED, CASES):
        sent = {f: int(s) for f, s in re.findall(r"^(\w+)\|\d+\|(\d+)\|", report, re.M)}
        for family, floor in FLOORS.items():
            if sent.get(family, 0) < floor:
                print(f"FAIL: {sent.get(family, 0)} filters of {family} sent a term, FLOORS says {floor}")
                failed = True
    ran = re.search(r"^all\|(\d+)", report, re.M)
    if not ran or int(ran[1]) != total:
        print(f"FAIL: {ran[1] if ran else 0} of {total} cases ran")
        failed = True
    return 1 if failed else 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--run", action="store_true", help="run in the build's CLI instead of writing the test")
    ap.add_argument("--seed", default=str(SEED), help="a number, or 'random'")
    ap.add_argument("--cases", type=int, default=CASES)
    ap.add_argument("--build", default="build/release")
    args = ap.parse_args()
    seed = random.SystemRandom().randrange(2**31) if args.seed == "random" else int(args.seed)
    if args.run:
        if "JIRA_MOCK_URL" not in os.environ:
            os.execv(str(ROOT / "scripts/with_mock.sh"), ["with_mock.sh", sys.executable, __file__, *sys.argv[1:]])
        return run(seed, args.cases, (ROOT / args.build).resolve())
    TEST.write_text(sqllogictest(seed, args.cases))
    print(f"wrote {TEST.relative_to(ROOT)} (seed {seed})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
