#!/usr/bin/env python3
"""The README runner must notice what is wrong: each case is a small page, run like the real one.

Usage: see run_readme_tests.sh (needs CLI, EXT and the mock).
"""

import subprocess
import sys
import tempfile
from pathlib import Path

RUNNER = Path(__file__).resolve().parent / "run_readme.py"

SETUP = """<!-- runs -->
```sql
LOAD 'build/release/extension/jira/jira.duckdb_extension';
CREATE SECRET j (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', API_TOKEN getenv('JIRA_TOKEN'));
ATTACH 'acme.atlassian.net' AS j (TYPE jira, PROJECTS ['DEV']);
```
"""


def result(sql: str, shown: str, mark: str = "") -> str:
    return f"{mark}\n```sql\n{sql}\n```\n\n```text\n{shown}\n```\n"


def one(value: str) -> str:
    return f"┌───┐\n│ a │\n├───┤\n│ {value} │\n└───┘"


GOOD = result("SELECT 1 AS a;", one("1"))
SAYS = "<!-- check: says -->\n| You wrote | DuckDB says | Write |\n|---|---|---|\n"
SAME = "<!-- check: same rows -->\n| Instead of | Write |\n|---|---|\n"
NEVER_NULL = "issues.labels is never NULL; write len(labels) = 0"
COLUMNS = "<!-- check: columns -->\n| Table | Columns |\n|---|---|\n"
SETTINGS = "<!-- check: settings -->\n| Setting | Default | |\n|---|---|---|\n"
TYPES = "<!-- check: issue columns -->\n| Columns | Type |\n|---|---|\n"
FUNCTIONS = "<!-- check: functions -->\n| Function | |\n|---|---|\n"

#: name, page after the setup, words the output must have, whether it passes
CASES = [
    ("a right result", GOOD, "1 with a compared result", True),
    ("an example that is not run is counted", GOOD + "<!-- not run: needs a repository -->\n```sql\nINSTALL nothing;\n```\n",
     "1 skipped", True),
    ("an error as the result", result("SELECT key FROM j.issues WHERE labels IS NULL;", "Binder Error: " + NEVER_NULL),
     "1 with a compared result", True),
    ("a plan", result("EXPLAIN SELECT key FROM j.issues WHERE 'leak' IN labels;",
                      'JQL: labels = "leak" AND project IN (10000)', "<!-- plan -->"), "1 with a compared result", True),
    # 1.5 ends a JSON plan without a newline: what follows must still be compared
    ("a wrong result after a plan", result("EXPLAIN SELECT key FROM j.issues WHERE 'leak' IN labels;",
                                           'JQL: labels = "leak" AND project IN (10000)', "<!-- plan -->")
     + result("SELECT 1 AS a;", one("2")), "another result", False),
    ("a wrong result", result("SELECT 1 AS a;", one("2")), "another result", False),
    # a sign-in in a browser: the stand-in of scripts/test_browser.sh is the browser, the mock is Atlassian
    ("a sign-in in a browser", "<!-- runs -->\n```sql\nCREATE SECRET me (TYPE jira, PROVIDER oauth_authorization_code, "
     "SITE 'acme.atlassian.net', CLIENT_ID 'your-client-id', CLIENT_SECRET getenv('JIRA_CLIENT_SECRET'));\n"
     "SET jira_login_timeout = 5;\n```\n" + result("SELECT user_name FROM jira_login('me');",
     "┌────────────────┐\n│   user_name    │\n├────────────────┤\n│ Mara Lindqvist │\n└────────────────┘"),
     "1 with a compared result", True),
    ("an error that names the site", result("DELETE FROM j.issues WHERE key = 'DEV-1';", "Binder Error: 'j' does not allow "
     "deletes. To delete issues, attach the site once more: ATTACH 'acme.atlassian.net' AS j_delete"), "", True),
    ("a wrong error", result("SELECT key FROM j.issues WHERE labels IS NULL;", "Binder Error: something else"),
     "another error", False),
    ("an error that does not come", result("SELECT 1 AS a;", "Binder Error: " + NEVER_NULL), "another error", False),
    ("a wrong plan", result("EXPLAIN SELECT key FROM j.issues;", "JQL: none (no issue can match)", "<!-- plan -->"),
     "another plan", False),
    ("an unmarked example", GOOD + "```sql\nSELECT 2;\n```\n", "neither a result nor a mark", False),
    ("a broken statement", "<!-- runs -->\n```sql\nSELEKT 1;\n```\n", "Parser Error", False),
    ("a broken statement with a result", result("SELEKT 1;", one("1")), "Parser Error", False),
    ("an example in a fence the runner does not know", "```SQL\nSELECT 1;\n```\n", "fence", False),
    ("an unknown mark", "<!-- run -->\n```sql\nSELECT 1;\n```\n", "unknown mark", False),
    ("a mistake and its remedy", SAYS + f"| `labels IS NULL` | {NEVER_NULL} | `len(labels) = 0` |\n", "1 table rows", True),
    ("a message written as code", SAYS + f"| `labels IS NULL` | `{NEVER_NULL}` | `len(labels) = 0` |\n", "1 table rows", True),
    ("a mistake that says something else", SAYS + "| `labels IS NULL` | nonsense | `len(labels) = 0` |\n", "labels IS NULL",
     False),
    ("a remedy that finds nothing", SAYS + f"| `labels IS NULL` | {NEVER_NULL} | `len(labels) = 99` |\n", "finds nothing",
     False),
    ("two statements with the same rows",
     SAME + "| `SELECT key FROM j.issues WHERE key = 'DEV-1'` | `SELECT 'DEV-1' AS key` |\n", "1 table rows", True),
    ("two statements with other rows",
     SAME + "| `SELECT key FROM j.issues WHERE key = 'DEV-1'` | `SELECT 'DEV-2' AS key` |\n", "other rows", False),
    ("the columns of a table", COLUMNS + "| `boards` | `id`, `name`, `type`, `project_key` |\n", "1 table rows", True),
    ("a column too few", COLUMNS + "| `boards` | `id`, `name`, `type` |\n", "boards", False),
    ("a type of issues", TYPES + "| `labels` | `VARCHAR[]` |\n", "1 table rows", True),
    ("a wrong type of issues", TYPES + "| `labels` | `VARCHAR` |\n", "labels", False),
    ("a setting", SETTINGS + "| `jira_max_streams` | `4` | |\n", "1 table rows", True),
    ("a wrong default", SETTINGS + "| `jira_max_streams` | `5` | |\n", "jira_max_streams", False),
    ("a function that is not listed", FUNCTIONS + "| `jira_ping(secret)` | |\n", "jira_adf_text", False),
    ("an unknown check", "<!-- check: nothing -->\n| a |\n|---|\n| b |\n", "unknown mark", False),
]


INSTALL = "<!-- not run: needs a repository -->\n```sql\nINSTALL jira FROM community;\nLOAD jira;\n```\n"

#: name, the whole page, words the output must have, whether it passes
PAGES = [
    # the released README shows how to install before the line that loads a build
    ("an install that is not run, before the LOAD", INSTALL + SETUP + GOOD, "1 with a compared result", True),
    ("an example that runs before the LOAD", "<!-- runs -->\n```sql\nSELECT 1;\n```\n" + SETUP + GOOD,
     "the first example that runs", False),
]


def main() -> int:
    failed = 0
    with tempfile.TemporaryDirectory() as tmp:
        page = Path(tmp) / "page.md"
        for name, text, words, passes in [(n, SETUP + b, w, p) for n, b, w, p in CASES] + PAGES:
            page.write_text(text)
            r = subprocess.run([sys.executable, str(RUNNER), str(page)], text=True, capture_output=True, timeout=120)
            out = r.stdout + r.stderr
            if (r.returncode == 0) != passes or words not in out:
                failed += 1
                print(f"FAIL: {name}: expected {'success' if passes else 'failure'} with {words!r}, got {r.returncode}\n{out}")
    print(f"test_run_readme: {len(CASES) + len(PAGES) - failed} of {len(CASES) + len(PAGES)} cases")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
