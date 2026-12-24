#!/usr/bin/env python3
"""Check a run of examples/support-to-development against the mock.

1. The results in the example's database, against the same questions answered in plain Python from the data set
   (mock_jira.support.build), without the extension, the mock's HTTP or SQL.
2. The example's README: every ```sql block is a part of one of its .sql files, every ```text block a part of what
   the run printed.
3. The dashboard's committed data, against what the run wrote.

Usage: check_example.py <work directory of the run> <its output> ; needs CLI. Run it with the mock's Python.
"""

import csv
import datetime as dt
import io
import os
import re
import statistics
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
EXAMPLE = ROOT / "examples" / "support-to-development"
sys.path.insert(0, str(ROOT / "mock"))

from mock_jira import support as s  # noqa: E402

failures: list[str] = []


def same(what: str, expected, found) -> None:
    if expected != found:
        failures.append(f"{what}: from the data set {expected!r}, from the example {found!r}")


def query(database: Path | str, sql: str) -> list[list[str]]:
    out = subprocess.run([os.environ["CLI"], "-init", os.devnull, "-bail", "-csv", "-noheader", str(database), "-c",
                          "SET TimeZone='UTC';", "-c", sql], text=True, capture_output=True, check=True,
                         env=os.environ | {"DUCKDB_AGENT_MODE": "0"}).stdout
    return list(csv.reader(io.StringIO(out)))


def hours(a: dt.datetime, b: dt.datetime) -> float:
    """Days between two times, counted in hour boundaries as date_diff('hour') does."""
    cut = dict(minute=0, second=0, microsecond=0)
    return (b.replace(**cut) - a.replace(**cut)) / dt.timedelta(hours=1) / 24


def days(a: dt.datetime, b: dt.datetime) -> int:
    return (b.date() - a.date()).days


# ------------------------------------------------------------------ the answers, from the data set
data = s.build()
record = {r["slug"]: r for r in data["issues"]}
complaints = {r["slug"]: r for r in data["issues"] if r["project"] == s.SUP}
bugs = {r["slug"]: r for r in data["issues"] if r["type"] == s.BUG}
category = {i: c for i, (_, c) in s.STATUSES.items()}
rank = s.PRIORITIES.index
versions = {name: (released, s.stamp(release).date()) for name, released, _, release in s.VERSIONS}

direct = set()
for kind, a, b, _ in data["links"]:
    if kind in ("Blocks", "Problem/Incident", "Relates"):
        direct |= {(c, bug) for c, bug in ((a, b), (b, a)) if c in complaints and bug in bugs}
waits = {pair: None for pair in direct}  # (complaint, bug) -> the complaint it duplicates
for kind, a, b, _ in data["links"]:
    if kind == "Duplicate" and a in complaints and not any(c == a for c, _ in direct):
        waits |= {(a, bug): b for c, bug in direct if c == b}

is_open = {c for c, r in complaints.items() if category[r["status"]] != "done"}
closed_bug = {b for b, r in bugs.items() if category[r["status"]] == "done"}
fixed_bug = {b for b in closed_bug if s.RESOLUTIONS.get(bugs[b]["resolution"]) == "Done"}
bugs_of: dict[str, list[str]] = {}
for c, b in sorted(waits):
    bugs_of.setdefault(c, []).append(b)


def key(slug: str) -> str:
    return record[slug]["key"]


def bug_times(b: str) -> tuple[dt.datetime | None, dt.datetime | None]:
    moves = [(when, int(items[0]["to"])) for slug, when, _, items in data["history"] if slug == b]
    started = min((w for w, to in moves if category[to] == "indeterminate"), default=None)
    closed = max((w for w, to in moves if category[to] == "done"), default=None) if b in closed_bug else None
    return started, closed


def journey(c: str) -> dict:
    r, mine = complaints[c], bugs_of[c]
    targets = {waits[c, b] or b for b in mine}
    linked = min((when for _, a, b, when in data["links"] if (a == c and b in targets) or (b == c and a in targets)),
                 default=None)
    started = min((t for b in mine if (t := bug_times(b)[0])), default=None)
    closed = [bug_times(b)[1] for b in mine]
    closed = max(closed) if all(closed) else None
    linked_at = max(linked, r["created"]) if linked else r["created"]
    told = r["resolved"] if c not in is_open else None
    at = {"created": r["created"], "linked": linked_at if linked else None,
          "started": max(started, linked_at) if started else None,
          "fixed": max(closed, linked_at) if closed else None, "told": told, "released": None}
    releases = [bugs[b]["version"] for b in mine if bugs[b]["version"]]
    if at["fixed"]:
        if any(not versions[v][0] for v in releases):
            at["released"] = told
        else:
            date = max((versions[v][1] for v in releases), default=None)
            date = dt.datetime.combine(date, dt.time()) if date else None
            bound = min((t for t in (date, told) if t), default=None)
            at["released"] = max(at["fixed"], bound) if bound else at["fixed"]
    return at


journeys = {c: journey(c) for c in bugs_of}
STAGES = (("created", "linked"), ("linked", "started"), ("started", "fixed"), ("fixed", "released"), ("released", "told"))
whole = [j for c, j in journeys.items() if c not in is_open and all(j[x] for x in ("linked", "started", "fixed"))]


def stage_of(c: str) -> tuple[str, int]:
    if c not in journeys:
        return "0", days(complaints[c]["created"], s.AS_OF)
    j = journeys[c]
    number = "4" if j["released"] else "3" if j["fixed"] else "2" if j["started"] else "1"
    since = next(j[x] for x in ("released", "fixed", "started", "linked", "created") if j[x])
    return number, days(since, s.AS_OF)


def releases() -> dict:
    out = {}
    for c, b in waits:
        if c in is_open:
            found = out.setdefault(bugs[b]["version"] or "(no fix version)", (set(), set(), set()))
            found[0].add(b)
            found[1].add(c)
            found[2].add(complaints[c]["customer"])
    return {name: tuple(len(x) for x in found) for name, found in out.items()}


def pain() -> dict:
    out = {}
    for b in bugs:
        mine = [complaints[c] for c, x in waits if x == b and c in is_open]
        if mine:
            out[key(b)] = (len({r["customer"] for r in mine}), len(mine),
                           min((r["priority"] for r in mine), key=rank), bugs[b]["priority"],
                           max(days(r["created"], s.AS_OF) for r in mine))
    return out


to_tell = {c for c in is_open if c in bugs_of and all(b in closed_bug for b in bugs_of[c])}
without = is_open - set(bugs_of)
story_linked = {c for _, a, b, _ in data["links"] for c, o in ((a, b), (b, a))
                if c in without and record[o]["project"] == s.DEV}
late = next(name for name, released, _, _ in s.VERSIONS if not released)
affected = {(c, b) for c, b in waits if c in is_open and bugs[b]["version"] == late}

# ------------------------------------------------------------------ compared with the example's tables
work, output = Path(sys.argv[1]), Path(sys.argv[2]).read_text()
db = work / "support.duckdb"

same("links", len(data["links"]), int(query(db, "SELECT count(*) FROM links")[0][0]))
same("link directions", sorted((k, key(a), key(b)) for k, a, b, _ in data["links"]),
     sorted(map(tuple, query(db, "SELECT type, source, target FROM links"))))
same("complaint waits for bug", sorted((key(c), key(b), key(v) if v else "") for (c, b), v in waits.items()),
     sorted((a, b, "" if v == "NULL" else v) for a, b, v in query(db, "SELECT complaint, bug, via FROM waits")))
same("open complaints per release", releases(),
     {r[0]: tuple(map(int, r[1:])) for r in query(db, """
          SELECT coalesce(b.release, '(no fix version)'), count(DISTINCT b.key), count(DISTINCT c.key),
                 count(DISTINCT c.customer)
          FROM waits w JOIN complaints c ON c.key = w.complaint AND c.category <> 'done' JOIN bugs b ON b.key = w.bug
          GROUP BY ALL""")})
same("open complaints without a bug", sorted(map(key, without)), sorted(r[0] for r in query(db, "FROM no_bug")))
same("to tell", sorted(map(key, to_tell)), sorted(r[0] for r in query(db, "SELECT complaint FROM to_tell")))
same("to tell, not fixed", sum(any(b not in fixed_bug for b in bugs_of[c]) for c in to_tell),
     int(query(db, "SELECT count(*) FROM to_tell WHERE news = 'closed without a fix'")[0][0]))
same("bugs that hurt", pain(), {r[0]: (int(r[1]), int(r[2]), r[3], r[4], int(r[5])) for r in query(
    db, "SELECT bug, customers, complaints, asked, rated, oldest_days FROM bug_pain")})
same("late release", (len({complaints[c]["customer"] for c, _ in affected}), len({c for c, _ in affected}),
                      len({b for _, b in affected}), len({c for c, b in affected if b in closed_bug})),
     tuple(map(int, query(db, """SELECT count(DISTINCT customer), count(DISTINCT complaint), count(DISTINCT bug),
                                        count(DISTINCT complaint) FILTER (bug_closed) FROM affected""")[0])))
medians = [round(statistics.median(hours(j[a], j[b]) for j in whole), 1) for a, b in STAGES]
same("median days per stage", medians, [round(statistics.median(float(r[i]) for r in rows), 1) for rows in [query(db, """
    SELECT date_diff('hour', created, linked_at) / 24, date_diff('hour', linked_at, started_at) / 24,
           date_diff('hour', started_at, fixed_at) / 24, date_diff('hour', fixed_at, released_at) / 24,
           date_diff('hour', released_at, told_at) / 24
    FROM journey WHERE told AND linked_at IS NOT NULL AND started_at IS NOT NULL AND fixed_at IS NOT NULL""")]
                             for i in range(5)])
printed = re.findall(r"│ (?:until linked|waiting for dev|development at|waiting for the rel|released, customer)[^│]*│"
                     r" *(\d+) *│ *([\d.]+) *│", output)
same("median days per stage, as printed", [(len(whole), m) for m in medians], [(int(n), float(m)) for n, m in printed])
same("open complaints by stage", sorted((key(c), *stage_of(c)) for c in is_open),
     sorted((a, b[0], int(d)) for a, b, d in query(db, "SELECT complaint, stage, days_in_stage FROM stuck")))

actions = {}
for b, (_, _, asked, rated, _) in ((b, pain()[key(b)]) for b in bugs if key(b) in pain()):
    action = ("1" if b in closed_bug else "2" if rank(rated) - rank(asked) >= 2 else
              "3" if any(x == b for _, x in affected) else "4" if not bugs[b]["version"] else None)
    if action:
        actions[key(b)] = action
actions |= {key(c): "5" for c in without - story_linked if days(complaints[c]["created"], s.AS_OF) > 7}
with open(work / "out" / "meeting.csv", newline="") as f:
    same("meeting list", actions, {r["issue"]: r["action"][0] for r in csv.DictReader(f)})

# ------------------------------------------------------------------ the README and the dashboard's data
page = (EXAMPLE / "README.md").read_text() if (EXAMPLE / "README.md").exists() else ""
sources = [p.read_text() for p in sorted(EXAMPLE.glob("*.sql"))]
checked = {"sql": 0, "text": 0}
for found in re.finditer(r"^```(sql|text)\n(.*?)^```$", page, re.M | re.S):
    language, block = found[1], found[2]
    checked[language] += 1
    if not any(block in source for source in (sources if language == "sql" else [output])):
        where = page[:found.start()].count("\n") + 1
        failures.append(f"README.md, line {where}: this {language} block is not in "
                        f"{'any .sql file' if language == 'sql' else 'the output of the run'}")
if not checked["sql"] or not checked["text"]:
    failures.append(f"README.md: no examples to check ({checked})")

committed = sorted(p.name for p in (EXAMPLE / "dashboard" / "data").glob("*.parquet"))
fresh = sorted(p.name for p in (work / "out" / "dashboard").glob("*.parquet"))
same("dashboard files", committed, fresh)
for name in set(committed) & set(fresh):
    a, b = (f"(FROM read_parquet('{p}'))" for p in (EXAMPLE / "dashboard" / "data" / name, work / "out" / "dashboard" / name))
    rows = query(":memory:", f"SELECT (SELECT count(*) FROM {a}) - (SELECT count(*) FROM {b}), "
                             f"(SELECT count(*) FROM ({a} EXCEPT {b})), (SELECT count(*) FROM ({b} EXCEPT {a}))")
    if rows[0] != ["0", "0", "0"]:
        failures.append(f"dashboard/data/{name} is not what a run writes: rows more, rows only committed, rows only "
                        f"new: {rows[0]}; write it again with DASHBOARD_DATA (README.md)")

for failure in failures:
    print(f"FAIL: {failure}")
if not failures:
    print(f"support-to-development: the results agree with the data set; README: {checked['sql']} sql and "
          f"{checked['text']} output blocks; {len(committed)} dashboard files")
sys.exit(1 if failures else 0)
