"""A pump maker's development (DEV), customer support (SUP) and personnel (HR) projects. All invented, always the same."""

from __future__ import annotations

import datetime as dt
import json
import random

from .fields import BY_ID

BASE = dt.datetime(2026, 1, 5, 7, 30, 12, 345000)

PEOPLE = [  # account id, name, email (None: hidden by the profile), active, time zone
    ("712020:a0000001", "Mara Lindqvist", "admin@example.com", True, "Europe/Berlin"),
    ("712020:a0000002", "Tomasz Wrona", "agent@example.com", True, "America/New_York"),
    ("712020:a0000003", "Jürgen Weiß", None, True, "Europe/Berlin"),
    ("712020:a0000004", "Zoë 🚀 Ngata", "zoe@example.com", True, "Pacific/Auckland"),
    ("712020:a0000005", "Priya Raman", "priya@example.com", True, "Asia/Kolkata"),
    ("712020:a0000006", "Former Colleague", None, False, "UTC"),
]
APP = ("712020:a0000007", "Build Robot", None, True, "UTC")  # an app is a user too (M-17)
DEV, SUP, HR = 10000, 10001, 10002
OLD = 9000  # archived, without issues; a low id leaves the next ones to the projects a test adds
TASK, BUG, STORY, EPIC, SUBTASK = 10001, 10002, 10003, 10004, 10005
TODO, PROGRESS, DONE = 10010, 10011, 10012

# The one workflow with rules: a defect in support goes step by step, and has two ways to Done (J-140).
# status: (transition id, name, target, fields of its screen) of what is open from there; no other transition of the site
# has a screen (measured: none, J-121)
WORKFLOWS = {(SUP, BUG): {
    TODO: ((21, "In Progress", PROGRESS, ()),),
    PROGRESS: ((11, "To Do", TODO, ()), (31, "Close", DONE, ("resolution",)), (41, "Reject", DONE, ("resolution",))),
    DONE: ((11, "To Do", TODO, ()),),
}}

BUGS = ["Druckanzeige zeigt falschen Wert bei Kälte", "Seal leaks above 8 bar", "Firmware update hangs at 99 %",
        "Pump restarts after power loss 🔥", "Login page shows \"null\"", "Dichtung löst sich", "Vibration at 2,900 rpm",
        "Export to CSV drops umlauts (ä, ö, ü)"]
STORIES = ["Fernwartung per VPN", "Show remaining seal life", "Alarm by SMS ☎️", "Wartungsplan als PDF",
           "Sign in with company account", "Compare two pumps", "API for flow rates", "Offline mode"]
LABELS = ["leak", "kühlung", "Regression", "customer-visible", "back\\slash", "q\"uote", "it's"]


def adf(*paragraphs: str) -> str:
    return json.dumps({"type": "doc", "version": 1, "content": [
        {"type": "paragraph", "content": [{"type": "text", "text": p}]} for p in paragraphs]}, ensure_ascii=False)


def files(store) -> None:
    """A few files on issues of the support. They leave the issues as they are: no history, no other `updated`."""
    csv = "pump;bar;°C\nP-100;7.9;-4\nP-200;8.4;-2\nP-300;6.1;5\n"
    xml = ('<?xml version="1.0" encoding="UTF-8"?>\n<Invoice><Buyer>Müller Kühlung GmbH</Buyer>'
           '<Note>Maß geprüft, Übergabe in Köln</Note></Invoice>\n')
    edi = ("UNB+UNOC:3+4012345000009:14+4098765000002:14+260105:0730+1'UNH+1+ORDERS:D:96A:UN'BGM+220+PO-4711+9'"
           "NAD+BY+++Müller Kühlung GmbH'UNT+4+1'UNZ+1+1'")
    pdf = b"%PDF-1.4\n" + bytes(range(256)) + b"\n%%EOF\n"
    for n, (key, name, mime, content) in enumerate((
            ("SUP-2", "pressures.csv", "text/csv", csv.encode()), ("SUP-2", "invoice.xml", "application/xml", xml.encode()),
            ("SUP-3", "orders.edi", None, edi.encode("iso-8859-1")), ("SUP-4", "report.pdf", "application/pdf", pdf),
            ("SUP-5", "log.txt", "text/plain", b"first run\n"), ("SUP-5", "log.txt", "text/plain", b"second run\n"),
            ("SUP-11", "confidential.txt", "text/plain", b"for administrators\n"))):  # SUP-11 is restricted
        issue = store.one("SELECT id, created FROM issue WHERE key = ?", [key])
        store.insert("attachment", issue_id=issue["id"], filename=name, content=content, mime_type=mime,
                     author=PEOPLE[1 + n % 3][0], created=issue["created"] + dt.timedelta(minutes=1 + n))
    store.con.execute("UPDATE issue SET has_files = true WHERE id IN (SELECT issue_id FROM attachment)")


def load(store) -> None:
    rng = random.Random(7)
    for account_id, name, email, active, zone in [*PEOPLE, APP]:
        store.insert("person", account_id=account_id, display_name=name, email=email, active=active, time_zone=zone,
                     account_type="app" if account_id == APP[0] else "atlassian")
    for id_, key, name in ((DEV, "DEV", "Pump Controller"), (SUP, "SUP", "Kundendienst & Support"), (HR, "HR", "Personal")):
        store.insert("project", id=id_, key=key, name=name, lead=PEOPLE[0][0], archived=False)
    store.insert("project", id=OLD, key="OLD", name="Altanlagen", lead=PEOPLE[2][0], archived=True)
    for id_, name, subtask, level in ((TASK, "Task", False, 0), (BUG, "Bug", False, 0), (STORY, "Story", False, 0),
                                      (EPIC, "Epic", False, 1), (SUBTASK, "Sub-task", True, -1)):
        store.insert("issuetype", id=id_, name=name, subtask=subtask, level=level)
    for id_, name, category in ((TODO, "To Do", "new"), (PROGRESS, "In Progress", "indeterminate"), (DONE, "Done", "done")):
        store.insert("status", id=id_, name=name, category=category)
    for id_, name in enumerate(("Highest", "High", "Medium", "Low", "Lowest"), 1):
        store.insert("priority", id=id_, name=name)
    for id_, name in enumerate(("Done", "Won't Do", "Duplicate", "Cannot Reproduce"), 10000):
        store.insert("resolution", id=id_, name=name)
    d = dt.date
    versions = [store.insert("version", project_id=DEV, name=n, released=r, archived=False, start_date=s, release_date=e,
                             description=t) for n, r, s, e, t in (
        ("2.0", True, d(2025, 11, 3), d(2026, 2, 27), "Remote access"), ("2.1", False, d(2026, 3, 2), d(2026, 5, 29), None),
        ("3.0 Größe", False, None, None, None))]
    components = [store.insert("component", project_id=DEV, name=n, description=t, lead=lead) for n, t, lead in (
        ("API", None, None), ("Firmware", "Everything on the controller", PEOPLE[2][0]), ("Web-Oberfläche", None, None))]
    store.insert("board", id=1, project_id=DEV, name="DEV Scrum", type="scrum")
    store.insert("board", id=2, project_id=SUP, name="SUP Kanban", type="kanban")
    start = dt.datetime(2026, 1, 12, 8)
    fortnight = dt.timedelta(days=14)
    sprints = [
        store.insert("sprint", id=1, board_id=1, name="DEV Sprint 1", state="closed", start_date=start,
                     end_date=start + fortnight, complete_date=start + fortnight, goal="Remote access works"),
        store.insert("sprint", id=2, board_id=1, name="DEV Sprint 2", state="active", start_date=start + fortnight,
                     end_date=start + 2 * fortnight, goal=""),
        store.insert("sprint", id=3, board_id=1, name="DEV Sprint 3 🎯", state="future")]

    numbers = {DEV: 0, SUP: 0, HR: 0}
    keys = {DEV: "DEV", SUP: "SUP", HR: "HR"}

    def issue(project: int, type_: int, summary: str, at: dt.datetime, status: int = TODO, **more) -> int:
        numbers[project] += 1
        closed = at + dt.timedelta(days=3, minutes=17) if status == DONE else None
        values = {
            "key": f"{keys[project]}-{numbers[project]}", "num": numbers[project], "restricted": False, "project": project,
            "issuetype": type_, "summary": summary, "status": status, "priority": 3, "creator": PEOPLE[1][0],
            "reporter": PEOPLE[1][0], "labels": [], "fixVersions": [], "versions": [], "components": [],
            "customfield_10020": [], "customfield_10031": [], "created": at, "resolutiondate": closed,
            "updated": closed or at + dt.timedelta(hours=2, seconds=5), "statuscategorychangedate": closed or at,
            "resolution": 10000 if status == DONE else None, **more}
        id_ = store.insert("issue", **values)
        if status != TODO:
            items = [{"field": "status", "fieldtype": "jira", "fieldId": "status", "from": str(TODO), "fromString": "To Do",
                      "to": str(status), "toString": "Done" if status == DONE else "In Progress"}]
            if status == DONE:
                items.append({"field": "resolution", "fieldtype": "jira", "fieldId": "resolution", "from": None,
                              "fromString": None, "to": "10000", "toString": "Done"})
            store.insert("changelog", issue_id=id_, author=PEOPLE[2][0], created=values["updated"],
                         items=json.dumps(items, ensure_ascii=False))
        return id_

    def common(i: int) -> dict:
        person = rng.choice([p[0] for p in PEOPLE[1:5]] + [None])
        return {"assignee": person, "priority": rng.choice([1, 2, 3, 3, 3, 4, 5]),
                "labels": rng.sample(LABELS, rng.choice([0, 0, 1, 2])),
                "description": adf(f"Seeded text {i}.", "Prüfung bei 5 °C 😀") if i % 4 else None,
                "duedate": dt.date(2026, 2, 1) + dt.timedelta(days=i) if i % 3 == 0 else None}

    hour = dt.timedelta(hours=1)
    epics = [issue(DEV, EPIC, s, BASE + i * hour, PROGRESS) for i, s in enumerate(
        ("Remote maintenance", "Predictive maintenance", "Neue Oberfläche ✨"))]
    for i in range(24):
        at = BASE + dt.timedelta(hours=7 * i + 5, minutes=rng.randint(0, 59), seconds=rng.randint(0, 59))
        sprint = sprints[i // 8]
        status = DONE if sprint == 1 else rng.choice([TODO, PROGRESS]) if sprint == 2 else TODO
        story = issue(DEV, STORY, f"{STORIES[i % len(STORIES)]} ({i + 1})", at, status, parent=rng.choice(epics),
                      customfield_10016=rng.choice([None, 0.5, 1.0, 2.0, 3.0, 5.0, 8.0]),
                      customfield_10020=[1, 2] if i == 8 else [sprint], customfield_10032=rng.choice([None, PEOPLE[4][0]]),
                      customfield_10033=dt.date(2026, 6, 1) + dt.timedelta(days=i) if i % 5 == 0 else None,
                      fixVersions=[rng.choice(versions)] if i % 2 else [], components=rng.sample(components, i % 3),
                      **common(i))
        if i % 6 == 0:
            issue(DEV, SUBTASK, f"Tests for story {i + 1}", at + hour, TODO, parent=story)
    severity = BY_ID["customfield_10035"]
    tier = BY_ID["customfield_10030"]
    regions = BY_ID["customfield_10031"]
    for i in range(48):
        at = BASE + dt.timedelta(hours=11 * i, minutes=rng.randint(0, 59), seconds=rng.randint(0, 59))
        project = DEV if i % 6 == 0 else SUP
        id_ = issue(
            project, BUG if i % 3 else TASK, f"{BUGS[i % len(BUGS)]} ({i + 1})", at, rng.choice([TODO, PROGRESS, DONE]),
            restricted=project == SUP and i == 13, versions=[versions[0]] if project == DEV else [],
            customfield_10030=tier.option_id(rng.choice(tier.options)) if i % 4 else None,
            customfield_10031=[regions.option_id(r) for r in rng.sample(regions.options, i % 3)],
            customfield_10034=at + dt.timedelta(days=2) if i % 2 else None,
            customfield_10035=severity.option_id(rng.choice(severity.options)) if i % 2 else None,
            customfield_10036=float(rng.randint(-1, 3)) if i % 5 == 0 else None,
            customfield_10037=adf("O-Ring gealtert") if i % 7 == 0 else None,
            customfield_10038=rng.choice(["R-290", "Wasser/Glykol", ""]) or None, **common(i))
        for n in range(i % 3):
            when = at + dt.timedelta(hours=n + 1)
            store.insert("comment", issue_id=id_, author=PEOPLE[1 + n][0], body=adf(f"Antwort {n + 1}: geprüft ✅"),
                         created=when, updated=when)
        if i % 4 == 1:
            store.insert("worklog", issue_id=id_, author=PEOPLE[2][0], comment=adf("Vor Ort") if i % 8 == 1 else None,
                         started=at + hour, seconds=900 * (1 + i % 5), created=at + 2 * hour, updated=at + 2 * hour)
    # The development project has comments and hours too; DEV-4 has neither.
    for n, (key, comments, worklogs) in enumerate((("DEV-1", 2, 0), ("DEV-2", 1, 1), ("DEV-5", 3, 1), ("DEV-6", 0, 2),
                                                   ("DEV-9", 1, 1))):
        found = store.one("SELECT id, created FROM issue WHERE key = ?", [key])
        for k in range(comments):
            when = found["created"] + (k + 1) * hour
            store.insert("comment", issue_id=found["id"], author=PEOPLE[(n + k) % 4][0], body=adf(f"Notiz {k + 1} zu {key}"),
                         created=when, updated=when)
        for k in range(worklogs):
            when = found["created"] + (k + 2) * hour
            store.insert("worklog", issue_id=found["id"], author=PEOPLE[(n + k) % 4][0], comment=None, started=when - hour,
                         seconds=1800 * (k + 1), created=when, updated=when)
    ids = {r["key"]: r["id"] for r in store.rows("SELECT id, key FROM issue")}
    for blocker, blocked in (("DEV-4", "DEV-6"), ("DEV-7", "SUP-2")):
        store.insert("issuelink", blocker=ids[blocker], blocked=ids[blocked])
    # One that somebody still waits for: an open story of the development blocks an open issue of the support.
    still_open = [store.one("SELECT i.id FROM issue i JOIN issuetype t ON t.id = i.issuetype WHERE i.project = ? AND "
                            "t.level = 0 AND i.status <> ? AND NOT i.restricted ORDER BY i.id", [p, DONE])["id"]
                  for p in (DEV, SUP)]
    store.insert("issuelink", blocker=still_open[0], blocked=still_open[1])
    # And one inside the support: that issue blocks the next open one.
    after = store.one("SELECT i.id FROM issue i JOIN issuetype t ON t.id = i.issuetype WHERE i.project = ? AND t.level = 0 "
                      "AND i.status <> ? AND NOT i.restricted AND i.id > ? ORDER BY i.id", [SUP, DONE, still_open[1]])["id"]
    store.insert("issuelink", blocker=still_open[1], blocked=after)
    # One comment that a role alone may read, edited by somebody else a day later.
    store.con.execute("UPDATE comment SET update_author = ?, updated = updated + INTERVAL 1 DAY, visibility = ? WHERE id = "
                      "(SELECT c.id FROM comment c JOIN issue i ON i.id = c.issue_id WHERE i.key = 'DEV-5' ORDER BY c.id "
                      "LIMIT 1 OFFSET 1)",
                      [PEOPLE[0][0], json.dumps({"type": "role", "value": "Developers", "identifier": "Developers"})])
    files(store)
    for i, summary in enumerate(("Gehaltsrunde 2026", "Neue Kollegin in Halle 3")):
        issue(HR, TASK, summary, BASE + i * hour)
    # Issues created at the same time can get ids and keys in opposite order, as observed.
    a, b = (store.one("SELECT id FROM issue WHERE key = ?", [k])["id"] for k in ("SUP-20", "SUP-21"))
    for id_, number in ((a, 21), (b, 20)):
        store.con.execute("UPDATE issue SET key = ?, num = ? WHERE id = ?", [f"SUP-{number}", number, id_])
