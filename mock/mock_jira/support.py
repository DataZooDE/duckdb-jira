"""The site of examples/support-to-development: a pump maker whose customers complain in SUP about what DEV has to fix.

All invented: the companies, the people, the pumps and the dates. Always the same. `build` makes the records in plain
Python, `load` puts them into the store; the example's check computes its results from `build` and compares them.

Days count from Monday 5 January 2026. The history ends before AS_OF, the example's "now".
"""

from __future__ import annotations

import datetime as dt
import json
import random

from .render import LINK_TYPES

AS_OF = dt.datetime(2026, 6, 30, 12)
DAY0 = dt.datetime(2026, 1, 5, 8)
FIELD_NAMES = {"customfield_10038": "Customer"}  # a text field of the site, given the name the example asks for

DEV, SUP = 10000, 10001
TASK, BUG, STORY = 10001, 10002, 10003
STATUSES = {  # id: name, category
    10020: ("Open", "new"), 10021: ("With support", "indeterminate"),
    10022: ("Waiting for development", "indeterminate"), 10023: ("Closed", "done"),
    10030: ("Backlog", "new"), 10031: ("In Progress", "indeterminate"), 10032: ("In Review", "indeterminate"),
    10033: ("Done", "done")}
OPEN, WITH_SUPPORT, WAITING, CLOSED, BACKLOG, PROGRESS, REVIEW, DONE = STATUSES
PRIORITIES = ("Highest", "High", "Medium", "Low", "Lowest")  # ids 1 to 5
RESOLUTIONS = {10000: "Done", 10001: "Won't Do", 10002: "Duplicate", 10003: "Cannot Reproduce"}

ADMIN = "712020:a0000001"
AGENTS = ("712020:c0000001", "712020:c0000002", "712020:c0000003")
DEVELOPERS = ("712020:d0000001", "712020:d0000002", "712020:d0000003", "712020:d0000004")
PEOPLE = [(ADMIN, "Mara Lindqvist"), (AGENTS[0], "Tomasz Wrona"), (AGENTS[1], "Özlem Aydın"),
          (AGENTS[2], "Lukas Brandstätter"), (DEVELOPERS[0], "Jürgen Weiß"), (DEVELOPERS[1], "Zoë Ngata"),
          (DEVELOPERS[2], "Priya Raman"), (DEVELOPERS[3], "Björn Åkesson")]

CUSTOMERS = (
    "Musterbräu Nordfeld GmbH", "Beispiel Molkerei Grüntal eG", "Testwerk Kühlanlagen AG", "Fantasia Papier KG",
    "Stadtwerke Musterhausen", "Probewasser Verbund GmbH", "Attrappen Chemie SE", "Nirgendwo Getränke GmbH",
    "Erfunden & Söhne Metallbau", "Dummy Foods Südwest AG", "Planspiel Pharma GmbH", "Schablonen Textil KG",
    "Luftschloss Gewächshäuser", "Märchenwald Sägewerk", "Platzhalter Logistik GmbH", "Modellstadt Fernwärme",
    "Simulacra Brewing Ltd", "Placeholder Dairy Co-op", "Exemple Frères Irrigation", "Ficticia Aguas S.A.")

# name, released, start day, release day
VERSIONS = (("4.1", True, 0, 81), ("4.2", False, 70, 158), ("4.3", False, 150, 263))

# key, summary, DEV priority, fix version, created day, started day, done day, resolution, number of complaints,
# the priority support gives, how customers put it
BUGS = [
    ("seal", "Mechanical seal leaks below 0 °C", "Medium", "4.2", 12, 160, None, None, 9, "Highest", (
        "Seal drips overnight when the hall is unheated", "Puddle under the pump every frosty morning",
        "Gleitringdichtung undicht bei Kälte", "Coolant loss at the shaft below freezing")),
    ("restart", "Controller does not restart after a power failure", "Highest", "4.2", 58, 66, 149, "Done", 5, "Highest", (
        "Pump stays off after the mains came back", "Had to drive out at night to restart the pump",
        "Nach Stromausfall läuft die Pumpe nicht wieder an")),
    ("gauge", "Pressure reading is wrong at low temperature", "High", "4.1", 8, 14, 55, "Done", 6, "High", (
        "Display shows 2 bar more than the gauge on the pipe", "Druckanzeige zeigt morgens falsche Werte",
        "False high-pressure alarm on cold mornings")),
    ("vibration", "Vibration around 2,900 rpm", "Low", None, 20, None, None, None, 4, "High", (
        "Pump shakes the whole frame at full speed", "Loud humming when we run at nominal speed",
        "Starke Vibrationen bei Nenndrehzahl")),
    ("modbus", "Modbus drops the connection after some hours", "Medium", "4.2", 45, 120, None, None, 3, "High", (
        "Our control room loses the pump every afternoon", "Leitsystem verliert die Verbindung",
        "Flow values freeze in SCADA")),
    ("csv", "CSV export drops umlauts", "Low", "4.1", 16, 30, 40, "Done", 3, "Low", (
        "Umlaute fehlen im Export", "Site names are garbled in the report", "Export zeigt Kästchen statt ä, ö, ü")),
    ("firmware", "Firmware update hangs at 99 %", "High", "4.1", 30, 36, 62, "Done", 3, "High", (
        "Update never finishes", "Pump unusable after the update stopped at 99 %", "Update bleibt bei 99 % hängen")),
    ("alarm", "Alarm mail is sent twice", "Medium", "4.2", 70, 130, 144, "Done", 3, "Low", (
        "We get every alarm twice", "Doppelte Alarm-E-Mails", "Duplicate fault messages at night")),
    ("timer", "Weekly timer ignores daylight saving time", "Medium", "4.2", 85, 100, 118, "Done", 2, "Medium", (
        "Night program runs one hour late since March", "Zeitschaltprogramm läuft eine Stunde versetzt")),
    ("login", "Web login fails with special characters in the password", "High", "4.2", 90, 96, 110, "Done", 2, "Medium", (
        "Cannot log in since we changed the password", "Anmeldung mit § im Passwort geht nicht")),
    ("noise", "Noise from the bearing after standstill", "Low", None, 40, 50, 75, "Cannot Reproduce", 2, "Medium", (
        "Grinding noise on the first start on Monday", "Lagergeräusch nach dem Wochenende")),
    ("flow", "Flow counter resets after 100,000 m³", "Medium", "4.3", 100, None, None, None, 2, "Medium", (
        "Billing counter jumped back to zero", "Zählerstand ist plötzlich 0")),
    ("tablet", "Settings page does not fit on a tablet", "Lowest", "4.3", 60, None, None, None, 1, "Low", (
        "Technicians cannot reach the save button on the tablet",)),
    ("sms", "SMS alarm is cut off after 70 characters", "Low", "4.1", 25, 33, 47, "Done", 1, "Medium", (
        "Die SMS endet mitten im Satz",)),
    ("standby", "Standby power is above the data sheet", "Low", "4.3", 110, 165, None, None, 1, "Low", (
        "Pump draws 14 W in standby, the data sheet says 6",)),
    ("manual", "Wrong torque value in the French manual", "Medium", "4.1", 35, 37, 39, "Done", 1, "Medium", (
        "Couple de serrage faux dans la notice",)),
    ("dryrun", "Dry-run protection trips too early", "High", "4.2", 105, 140, None, None, 1, "High", (
        "Pump stops although the tank is half full",)),
    ("sensor", "Temperature sensor cable is not recognised", "Medium", "4.3", 125, None, None, None, 1, "Medium", (
        "Neuer Fühler wird nicht erkannt",)),
    # found by development itself: no customer is waiting
    ("logrot", "Log files fill the flash memory", "High", "4.2", 80, 90, 108, "Done", 0, "", ()),
    ("tls", "Web server still offers TLS 1.0", "Medium", "4.3", 95, None, None, None, 0, "", ()),
    ("unit", "Unit test of the PID controller is flaky", "Low", None, 130, None, None, None, 0, "", ()),
    ("icon", "Icons are blurred on high-resolution screens", "Lowest", None, 33, None, None, None, 0, "", ()),
    ("memory", "Memory leak in the trend chart", "Medium", "4.1", 18, 22, 44, "Done", 0, "", ()),
    ("backup", "Configuration backup omits the user list", "Medium", "4.2", 115, 150, None, None, 0, "", ()),
    ("locale", "Decimal comma is lost in the English interface", "Low", "4.3", 140, None, None, None, 0, "", ()),
]

# complaints that no bug fixes: summary, priority, day, closed day
OTHER = [
    ("Question: which seal kit fits the P-200?", "Low", 9, 11), ("Spare impeller delivery takes too long", "Medium", 33, 45),
    ("Wish: show the remaining life of the seal", "Low", 52, None), ("Wish: alarm by push message", "Low", 74, None),
    ("Pump makes a knocking noise since installation", "High", 139, None),
    ("Invoice shows the wrong serial number", "Low", 101, 104), ("Leckage am Saugflansch nach Montage", "High", 162, None),
    ("Controller display stays dark", "Highest", 170, None), ("Training for two new technicians", "Lowest", 121, 133),
    ("Flow is 10 % below the pump curve", "Medium", 148, None),
]

STORIES = ("Show the remaining life of the seal", "Alarm by push message", "Remote maintenance over VPN")
PLACES = ("Halle 1", "Halle 3", "boiler house", "cooling loop", "Werk Süd", "pump station 2", "Kühlhaus", "line 4")


def stamp(day: float) -> dt.datetime:
    """Day number as a time, to the millisecond as Jira stores it."""
    at = DAY0 + dt.timedelta(days=day)
    return at.replace(microsecond=at.microsecond // 1000 * 1000)


def build() -> dict:
    rng = random.Random(2026)
    issues, links, history, comments = [], [], [], []

    def issue(slug, project, type_, summary, priority, created, **more) -> dict:
        record = {"slug": slug, "project": project, "type": type_, "summary": summary, "priority": priority,
                  "created": created, "status": OPEN if project == SUP else BACKLOG, "resolution": None, "resolved": None,
                  "customer": None, "version": None, "sprints": [], "assignee": None, **more}
        issues.append(record)
        return record

    def status(record, when, to, author, resolution=None) -> None:
        items = [{"field": "status", "fieldtype": "jira", "fieldId": "status", "from": str(record["status"]),
                  "fromString": STATUSES[record["status"]][0], "to": str(to), "toString": STATUSES[to][0]}]
        if resolution:
            number = next(i for i, name in RESOLUTIONS.items() if name == resolution)
            items.append({"field": "resolution", "fieldtype": "jira", "fieldId": "resolution", "from": None,
                          "fromString": None, "to": str(number), "toString": resolution})
            record["resolution"], record["resolved"] = number, when
        record["status"] = to
        history.append((record["slug"], when, author, items))

    def comment(record, when, author, text) -> None:
        comments.append((record["slug"], when, author, text))

    def link(kind, source, target, when) -> None:
        """source <outward phrase> target: blocks, relates to, duplicates, causes."""
        links.append((kind, source["slug"], target["slug"], when))

    # ---------------------------------------------------------------- development
    sprints = [(n + 1, f"DEV Sprint {n + 1}", stamp(14 * n), stamp(14 * n + 14)) for n in range(14)]
    bugs = {}
    for slug, summary, priority, version, created, started, done, resolution, *_ in BUGS:
        developer = DEVELOPERS[len(bugs) % len(DEVELOPERS)]
        bug = issue(slug, DEV, BUG, summary, priority, stamp(created + 0.1), version=version,
                    assignee=developer if started is not None else None)
        bugs[slug] = bug
        if started is not None:
            status(bug, stamp(started + 0.15), PROGRESS, developer)
            end = stamp(done) if done is not None else AS_OF
            bug["sprints"] = [n for n, _, first, last in sprints if first <= end and last > stamp(started)]
        if done is not None:
            if resolution == "Done":
                status(bug, stamp(max(done - 2, started + 0.5)), REVIEW, developer)
            status(bug, stamp(done + 0.2), DONE, developer, resolution)
    stories = [issue(f"story{n}", DEV, STORY, summary, "Medium", stamp(40 + 20 * n)) for n, summary in enumerate(STORIES)]
    link("Blocks", bugs["logrot"], bugs["backup"], stamp(116))

    # ---------------------------------------------------------------- support
    def complaint(slug, customer, summary, priority, created) -> dict:
        record = issue(slug, SUP, TASK, summary, priority, stamp(created), customer=customer, assignee=rng.choice(AGENTS))
        taken = created + rng.uniform(0.05, 0.6)
        status(record, stamp(taken), WITH_SUPPORT, record["assignee"])
        comment(record, stamp(taken + 0.01), record["assignee"], "Danke für die Meldung, wir prüfen das.")
        return record

    def close(record, day, text) -> None:
        comment(record, stamp(day - 0.01), record["assignee"], text)
        status(record, stamp(day), CLOSED, record["assignee"], "Done")

    customers = list(CUSTOMERS)
    rng.shuffle(customers)
    today = (AS_OF - DAY0).days
    turn = 0
    made: dict[str, list] = {}
    for slug, _, _, version, created, _, done, resolution, count, priority, phrases in BUGS:
        bug = bugs[slug]
        released = next((v for v in VERSIONS if v[0] == version and v[1]), None)
        last = min(170, released[3] + 12 if released else done + 40 if done else 170)
        first = max(1, created - 6)
        for n in range(count):
            day = round(first + (last - first) * (n + rng.uniform(0.1, 0.7)) / count, 3)
            customer = customers[turn % len(customers)]
            turn += 1
            own = PRIORITIES[min(4, PRIORITIES.index(priority) + (1 if n % 3 == 2 else 0))]
            record = complaint(f"{slug}-{n}", customer, f"{phrases[n % len(phrases)]} ({rng.choice(PLACES)})", own, day)
            made.setdefault(slug, []).append(record)
            if slug in ("seal", "gauge", "modbus") and n == count - 1:  # recorded as a duplicate of the first one
                original = made[slug][0]
                when = day + rng.uniform(0.5, 2)
                link("Duplicate", record, original, stamp(when))
                comment(record, stamp(when), record["assignee"], f"Gleiche Ursache wie beim Fall von {original['customer']}.")
                status(record, stamp(when + 0.01), WAITING, record["assignee"])
                continue
            # support finds the bug after a few days, sometimes after weeks; never before the bug is written down
            when = max(day + 0.7, created + 0.3) + rng.choice((0.3, 0.8, 1.5, 2, 3, 5, 8, 21))
            if when > today - 1:
                continue  # not linked yet
            kind = ("Blocks", "Blocks", "Blocks", "Problem/Incident", "Relates")[(turn + n) % 5]
            source, target = (record, bug) if kind == "Relates" else (bug, record)
            link(kind, source, target, stamp(when))
            if slug == "restart" and n == 0:  # linked a second time by a colleague: one complaint, two links
                link("Relates", record, bug, stamp(when + 3))
            status(record, stamp(when + 0.01), WAITING, record["assignee"])
            comment(record, stamp(when + 0.02), record["assignee"], "An die Entwicklung weitergegeben.")
            if done is None and day < 130 and n % 2 == 0:
                comment(record, stamp(min(max(day + 30, when + 2), 172)), record["assignee"], "Kunde fragt nach dem Stand.")
            if released and resolution == "Done":
                told = max(released[3], when) + rng.uniform(1, 9)
                if told < 170 and not (slug == "gauge" and n % 2 == 1) and not (slug == "firmware" and n == 2):
                    close(record, told, f"Kunde informiert: behoben mit Version {version}.")
    # the second complaint about the frozen seal also waits for the vibration to be fixed
    link("Blocks", bugs["vibration"], made["seal"][1], stamp(90))

    for n, (summary, priority, day, closed) in enumerate(OTHER):
        record = complaint(f"other-{n}", customers[(turn + 3 * n) % len(customers)], summary, priority, day)
        if closed:
            close(record, closed, "Beantwortet, Kunde ist zufrieden.")
        if summary.startswith("Wish: show"):
            link("Relates", record, stories[0], stamp(day + 2))
        if summary.startswith("Wish: alarm"):
            link("Relates", record, stories[1], stamp(day + 1))

    # ---------------------------------------------------------------- numbers and keys, in the order of creation
    issues.sort(key=lambda r: (r["created"], r["slug"]))
    numbers = {SUP: 0, DEV: 0}
    for record in issues:
        numbers[record["project"]] += 1
        record["num"] = numbers[record["project"]]
        record["key"] = f"{'SUP' if record['project'] == SUP else 'DEV'}-{record['num']}"
    return {"issues": issues, "links": links, "history": history, "comments": comments, "sprints": sprints}


def load(store) -> None:
    data = build()
    for account_id, name in PEOPLE:
        store.insert("person", account_id=account_id, display_name=name, active=True, time_zone="Europe/Berlin",
                     email="admin@example.com" if account_id == ADMIN else None, account_type="atlassian")
    for id_, key, name in ((DEV, "DEV", "Pump Development"), (SUP, "SUP", "Customer Support")):
        store.insert("project", id=id_, key=key, name=name, lead=ADMIN, archived=False)
    for id_, name in ((TASK, "Task"), (BUG, "Bug"), (STORY, "Story")):
        store.insert("issuetype", id=id_, name=name, subtask=False, level=0)
    for id_, (name, category) in STATUSES.items():
        store.insert("status", id=id_, name=name, category=category)
    for id_, name in enumerate(PRIORITIES, 1):
        store.insert("priority", id=id_, name=name)
    for id_, name in RESOLUTIONS.items():
        store.insert("resolution", id=id_, name=name)
    version_ids = {name: store.insert("version", project_id=DEV, name=name, released=released, archived=False,
                                      start_date=stamp(start).date(), release_date=stamp(release).date())
                   for name, released, start, release in VERSIONS}
    store.insert("board", id=1, project_id=DEV, name="DEV Scrum", type="scrum")
    for number, name, first, last in data["sprints"]:
        state = "closed" if last < AS_OF else "active" if first <= AS_OF else "future"
        store.insert("sprint", id=number, board_id=1, name=name, state=state, start_date=first, end_date=last,
                     complete_date=last if state == "closed" else None)

    by_slug = {r["slug"]: r for r in data["issues"]}
    ids = {slug: 10001 + n for n, slug in enumerate(by_slug)}
    changes: dict[str, list] = {}
    for slug, when, author, items in data["history"]:
        changes.setdefault(slug, []).append((when, author, items))
    for kind, source, target, when in data["links"]:
        store.insert("issuelink", blocker=ids[source], blocked=ids[target], kind=kind)
        # Jira writes a link into the history of both ends, each with its own phrase
        author = by_slug[source]["assignee"] or by_slug[target]["assignee"] or ADMIN
        for slug, other, phrase in ((source, target, "outward"), (target, source, "inward")):
            key = by_slug[other]["key"]
            item = {"field": "Link", "fieldtype": "jira", "from": None, "fromString": None, "to": key,
                    "toString": f"This issue {LINK_TYPES[kind][phrase]} {key}"}
            changes.setdefault(slug, []).append((when, author, [item]))

    said: dict[str, list] = {}
    for slug, when, author, text in data["comments"]:
        said.setdefault(slug, []).append((when, author, text))
    for slug, record in by_slug.items():
        mine = sorted(changes.get(slug, []), key=lambda c: c[0])
        moved = [when for when, _, items in mine if items[0]["field"] == "status"]
        updated = max([record["created"], *(c[0] for c in mine), *(c[0] for c in said.get(slug, []))])
        id_ = store.insert(
            "issue", id=ids[slug], key=record["key"], num=record["num"], restricted=False, project=record["project"],
            issuetype=record["type"], summary=record["summary"], status=record["status"],
            priority=PRIORITIES.index(record["priority"]) + 1, resolution=record["resolution"],
            resolutiondate=record["resolved"], creator=ADMIN, reporter=ADMIN, assignee=record["assignee"], labels=[],
            fixVersions=[version_ids[record["version"]]] if record["version"] else [], versions=[], components=[],
            customfield_10020=record["sprints"], customfield_10031=[], customfield_10038=record["customer"],
            created=record["created"], updated=updated,
            statuscategorychangedate=moved[-1] if moved else record["created"])
        for when, author, items in mine:
            store.insert("changelog", issue_id=id_, author=author, created=when, items=json.dumps(items, ensure_ascii=False))
        for when, author, text in sorted(said.get(slug, [])):
            body = {"type": "doc", "version": 1, "content": [
                {"type": "paragraph", "content": [{"type": "text", "text": text}]}]}
            store.insert("comment", issue_id=id_, author=author, body=json.dumps(body, ensure_ascii=False), created=when,
                         updated=when)
