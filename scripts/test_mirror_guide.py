#!/usr/bin/env python3
"""What docs/mirror.md says that a page of examples cannot show, against the mock and in a stock CLI:

  the messages (<!-- message: name -->) and the calls that agree to them (<!-- consent: name -->), after what has to
  happen in Jira for them; then the nightly script (<!-- nightly -->), twice, each in a process of its own.

Usage: CLI=<duckdb> EXT=<jira.duckdb_extension> scripts/with_mock.sh python3 scripts/test_mirror_guide.py
"""

import json
import os
import re
import sys
import tempfile
import urllib.request
from contextlib import contextmanager
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_readme import LOAD, ROOT, Site, flat  # noqa: E402

PAGE = (ROOT / "docs" / "mirror.md").read_text()
SESSION = [LOAD,
           "CREATE SECRET acme (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', "
           "API_TOKEN getenv('JIRA_TOKEN'));",
           "ATTACH 'jira.duckdb' AS lake;"]
TWO = "ATTACH 'acme.atlassian.net' AS j (TYPE jira, PROJECTS ['DEV', 'SUP']);"
DEV = "ATTACH 'acme.atlassian.net' AS dev (TYPE jira, PROJECTS ['DEV']);"
EVERY = "ATTACH 'acme.atlassian.net' AS j (TYPE jira);"
SYNC = "CALL jira_sync('j', 'issues', target := 'lake.main.issues');"


def block(mark: str) -> str:
    """The first fenced block after the comment."""
    found = re.search(rf"<!-- {re.escape(mark)} -->\n(?:<!--[^\n]*-->\n)*```\w+\n(.*?)\n```", PAGE, re.S)
    assert found, f"docs/mirror.md has no block after <!-- {mark} -->"
    return found[1]


def mock(path: str, body: object = None) -> None:
    request = urllib.request.Request(os.environ["JIRA_MOCK_URL"] + path, data=json.dumps(body).encode(),
                                     headers={"Content-Type": "application/json"}, method="POST")
    urllib.request.build_opener(urllib.request.ProxyHandler({})).open(request, timeout=30).read()


@contextmanager
def reader():
    """A reader with an empty folder, and a site as the seed has it."""
    mock("/__mock/reset")
    with tempfile.TemporaryDirectory() as home:
        yield Site(home)


def succeeds(site: Site, *sql: str) -> str:
    r = site.run(SESSION + list(sql))
    assert r.returncode == 0 and "Error:" not in r.stderr, r.stderr or r.stdout
    return r.stdout


def says(site: Site, message: str, *sql: str) -> None:
    r = site.run(SESSION + list(sql))
    assert r.returncode != 0 and flat(block(f"message: {message}")) in flat(r.stderr), (
        f"the page's message '{message}' is not what comes:\n{r.stderr or r.stdout}")


def counted(site: Site, query: str) -> int:
    return int(succeeds(site, ".mode csv", query).split()[-1])


def guard() -> None:
    with reader() as site:
        succeeds(site, TWO, SYNC)
        mock("/__mock/change", [{"delete": f"SUP-{n}"} for n in range(1, 22)])
        says(site, "guard", TWO, SYNC)
        assert counted(site, "SELECT count(*) FROM lake.main.issues;") == 79
        succeeds(site, TWO, block("consent: guard"))
        assert counted(site, "SELECT count(*) FROM lake.main.issues;") == 58


def projects() -> None:
    with reader() as site:  # out of PROJECTS; the message is the page's own example
        succeeds(site, TWO, SYNC)
        succeeds(site, DEV, block("consent: project"))
        assert counted(site, "SELECT count(*) FROM lake.main.issues;") == 39
    with reader() as site:  # all projects, one of which is hidden
        succeeds(site, EVERY, SYNC)
        visible = counted(site, "SELECT count(*) FROM lake.main.issues;")
        mock("/__mock/change", {"hide_projects": ["SUP"]})
        says(site, "project", EVERY, SYNC)
        succeeds(site, EVERY, SYNC[:-2] + ", accept_missing_projects := ['SUP']);")
        assert counted(site, "SELECT count(*) FROM lake.main.issues;") == visible - 40


def deleted_project() -> None:
    """Deleted between two nights: each step is a process of its own."""
    with reader() as site:
        succeeds(site, TWO, SYNC)
        # with its issues, as Jira does; the mock's delete_project alone keeps them and cannot show them
        mock("/__mock/change", [{"delete": f"SUP-{n}"} for n in range(1, 41)] + [{"delete_project": "SUP"}])
        says(site, "attach", TWO, SYNC)
        r = site.run(SESSION + [DEV, SYNC.replace("'j'", "'dev'")])
        assert "also mirrors project SUP" in r.stderr and "accept_missing_projects := ['SUP']" in r.stderr, r.stderr
        assert counted(site, "SELECT count(*) FROM lake.main.issues;") == 79
        succeeds(site, DEV, block("consent: project"))
        assert counted(site, "SELECT count(*) FROM lake.main.issues;") == 39


def claim() -> None:
    with reader() as site:
        succeeds(site, TWO, SYNC)
        succeeds(site, "UPDATE lake._jira.sync_state SET running_since = TIMESTAMPTZ '2027-01-05 02:00:00+00', "
                       "alive_at = now(), run_id = '5f0c1e2a9b7d4c11';")
        says(site, "claim", TWO, SYNC)
        line = block("message: claim").partition("or now: ")[2]
        succeeds(site, line + ";")
        succeeds(site, TWO, SYNC)


def nightly() -> None:
    script = block("nightly")
    calls = re.findall(r"jira_sync\('j', '(\w+)', target := '([\w.]+)'\)", script)
    assert [table for table, _ in calls] == ["issues", "comments", "worklogs", "changelog", "links"]
    # the script has a database of its own
    own = ["DETACH lake;", re.search(r"ATTACH '\w+\.duckdb' AS lake;", script)[0]]
    with reader() as site:
        for night in (1, 2):
            r = site.run([script])
            assert r.returncode == 0, f"night {night}:\n{r.stderr}"
        for table, target in calls:
            same = succeeds(site, *own, TWO, ".mode csv",
                            f"SELECT (SELECT count(*) FROM {target}) = (SELECT count(*) FROM j.{table}) "
                            f"AND (SELECT count(*) FROM {target}) > 0;").split()[-1]
            assert same == "true", f"{target} does not have the rows of {table}"
        modes = succeeds(site, *own, ".mode list", ".headers off",
                         "SELECT \"table\" || ' ' || string_agg(mode || ' ' || committed, ', ' ORDER BY started) "
                         "FROM lake._jira.sync_runs JOIN lake._jira.sync_state USING (target) GROUP BY \"table\";")
        for table, _ in calls:
            assert f"{table} full true, incremental true" in modes, modes


def main() -> int:
    failed = 0
    for check in (guard, projects, deleted_project, claim, nightly):
        try:
            check()
            print(f"docs/mirror.md: {check.__name__} ok")
        except AssertionError as e:
            failed += 1
            print(f"FAIL: docs/mirror.md: {check.__name__}: {e}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
