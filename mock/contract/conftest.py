"""One target (mock or cloud), issues made for the run and deleted after it, and recorded observations."""

from __future__ import annotations

import json
import re
import socket
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pytest

from jira_site import API, MAX_REQUESTS, REDACT, STABLE, CannotCleanUp, Site, credentials, settle

OBSERVED = Path(__file__).parent / "observed"
STORY_POINTS = "customfield_10016"  # exists on every new site with Jira Software, and in the mock
LABELS = ["leak", "KühlUng😀", 'q"uote', "back\\slash", "it's", "paren(1)", "per%cent"]


def pytest_addoption(parser):
    parser.addoption("--target", choices=["mock", "cloud"], default="mock")


def pytest_configure(config):
    config._observed = {}


def pytest_collection_modifyitems(config, items):
    if config.getoption("--target") == "cloud":
        for item in items:
            if item.get_closest_marker("mock_only"):
                item.add_marker(pytest.mark.skip(reason="must not be tried on a real site"))


@pytest.hookimpl(hookwrapper=True)
def pytest_runtest_makereport(item, call):
    """No host, login or name in a failure text."""
    report = (yield).get_result()
    if report.failed:
        report.longrepr = REDACT(str(report.longrepr))
        report.sections = [(title, REDACT(text)) for title, text in report.sections]


def pytest_sessionfinish(session, exitstatus):
    seen, target = session.config._observed, session.config.getoption("--target")
    if seen and exitstatus == 0:
        file = OBSERVED / f"{target}.json"
        known = json.loads(file.read_text()) if file.exists() else {}
        file.parent.mkdir(exist_ok=True)
        file.write_text(json.dumps(known | seen, indent=2, sort_keys=True) + "\n")


@pytest.fixture(scope="session")
def target(pytestconfig) -> str:
    return pytestconfig.getoption("--target")


@pytest.fixture(scope="session")
def site(target):
    if target == "cloud":
        c = credentials()
        s = Site(c["URL"], c["EMAIL"], c["API_TOKEN"], c["PROJECT"])
    else:
        from mock_jira.app import create_app
        from mock_jira.server import serve

        with socket.socket() as free:
            free.bind(("127.0.0.1", 0))
            port = free.getsockname()[1]
        server = serve(create_app(), "127.0.0.1", port)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        s = Site(f"http://127.0.0.1:{port}", "admin@example.com", "mock-token", "SUP")
    me = s.get(f"{API}/myself")
    if me.status_code != 200:
        pytest.exit(f"the login is refused (HTTP {me.status_code})", 3)
    REDACT.hide(me.json()["accountId"], "<account>")
    REDACT.hide(me.json()["displayName"], "<name>")
    s.time_zone = me.json()["timeZone"]
    s.is_mock = target == "mock"
    yield s


@pytest.fixture(scope="session")
def writable(site):
    """The site, once it is proved that what a test creates there can be deleted again."""
    try:
        site.prove_delete()
    except CannotCleanUp as e:
        pytest.exit(str(e), 4)
    try:
        yield site
    finally:
        left = site.cleanup()
        if left:
            print(f"\n{left} test issue(s) could not be deleted; they carry the label {site.run_label}")


@pytest.fixture(scope="session")
def issues(writable):
    """id -> fields of 102 issues; the first ones differ from each other, the rest fill more than one page."""
    s = writable
    special = [
        s.fields("Pumps leaking at 5°C", labels=tuple(LABELS), duedate="2026-12-31", priority={"name": "High"}),
        s.fields("Pump leaks", issuetype="Story", labels=("leak",), duedate="2026-12-30", **{STORY_POINTS: 2.5}),
        s.fields("Second story", issuetype="Story", **{STORY_POINTS: -3}),
        s.fields("Will be done"),
        s.fields("Will be in progress", issuetype="Bug"),
    ]
    rest = [s.fields(f"filler {n}") for n in range(102 - len(special))]
    updates = special + rest
    with ThreadPoolExecutor(MAX_REQUESTS) as pool:
        answers = list(pool.map(s.create_many, (updates[:34], updates[34:68], updates[68:])))
    assert [r.status_code for r in answers] == [201] * 3
    made = [i["id"] for r in answers for i in r.json()["issues"]]
    assert len(made) == len(updates)
    for number, transition in ((3, "Done"), (4, "In Progress")):
        url = f"{API}/issue/{made[number]}/transitions"
        offered = s.get(url).json()["transitions"]
        s.post(url, {"transition": {"id": next(t["id"] for t in offered if t["to"]["name"] == transition)}})
    names = ["summary", "labels", "duedate", "status", "issuetype", "priority", "resolution", "assignee", "reporter", "created", "updated",
             "description", "parent", STORY_POINTS]
    deadline = time.monotonic() + 60

    def filters_agree() -> bool:
        """The filters may lag behind the values that a search returns."""
        run = s_run(s)
        return (len(s.ids(run)) == len(made) and s.ids(f'{run} AND status = "In Progress"') == [made[4]]
                and s.ids(f"{run} AND resolution IS NOT EMPTY") == [made[3]])
    settle(filters_agree, 1.0 if s.is_mock else STABLE)
    while True:
        found, token = {}, None
        while True:
            r = s.page(s_run(s), maxResults=100, fields=names, **({"nextPageToken": token} if token else {})).json()
            found |= {i["id"]: i["fields"] | {"key": i["key"]} for i in r["issues"]}
            token = r.get("nextPageToken")
            if not token:
                break
        ready = set(found) == set(made) and found[made[3]]["resolution"] and found[made[4]]["status"]["name"] == "In Progress"
        if ready or time.monotonic() > deadline:
            assert ready, f"search shows {len(found)} of {len(made)} issues after a minute"
            return found
        time.sleep(1)


def s_run(site) -> str:
    return f'labels = "{site.run_label}"'


@pytest.fixture
def run(site) -> str:
    """The condition that limits a query to the issues of this run."""
    return s_run(site)


@pytest.fixture
def finds(site, run, issues):
    """finds(condition): the ids among this run's issues that the site returns for it."""
    return lambda condition: set(site.ids(f"{run} AND ({condition})"))


@pytest.fixture
def same(finds, issues):
    """same(condition, predicate): the site finds exactly the issues whose fields satisfy the predicate, and some of them."""
    def check(condition, predicate):
        expected = {i for i, f in issues.items() if predicate(f)}
        assert expected, f"{condition}: no example"
        assert finds(condition) == expected, condition
    return check


@pytest.fixture
def observe(pytestconfig, target):
    """Records how the target behaves: only booleans, numbers and formats. The mock must agree with the last cloud run."""
    reference = OBSERVED / "cloud.json"
    expected = json.loads(reference.read_text()) if target == "mock" and reference.exists() else {}

    def record(key: str, value: bool | int | float | list) -> None:
        assert not re.search(r"[@/]|\.net", json.dumps(value)), "observations hold no content of the site"
        pytestconfig._observed[key] = value
        if key in expected and not key.startswith("env."):  # env.*: a property of the site, such as a duration
            assert value == expected[key], f"the mock differs from the site in {key}"
    return record
