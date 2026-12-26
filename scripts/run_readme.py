#!/usr/bin/env python3
"""Run the examples of a page (the README, or a guide in docs/) in a stock DuckDB CLI against the mock, and compare what it shows with what comes out.

A ```sql block is an example. It needs one of these, or the page fails:
  a ```text block right after it   its result, compared line by line (box mode); "Binder Error: ..." for an error
  <!-- runs -->                    it must run; nothing is shown (LOAD, secrets, ATTACH, SET VARIABLE)
  <!-- not run: why -->            counted, not run (an INSTALL from a repository, a real host)
  <!-- plan --> and a ```text      an EXPLAIN; each "Name: value" line must be in its plan
A table is checked if a <!-- check: ... --> mark stands before it; see CHECKS below.

The examples run top to bottom in one session, as a reader follows the page; an example that ends in an error runs in
its own session, after the <!-- runs --> blocks before it. The page is written for a reader's site
(acme.atlassian.net, you@example.com, the token in JIRA_TOKEN): here the build under test is loaded and the mock is the
site: the page's LOAD line loads the build under test. Usage: CLI=<duckdb> EXT=<jira.duckdb_extension> scripts/with_mock.sh python3 scripts/run_readme.py [page]
"""

import csv
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
#: as the page writes it for a reader who built the extension
LOAD = "LOAD 'build/release/extension/jira/jira.duckdb_extension';"
ERROR = re.compile(r"^[A-Z][A-Za-z ]* Error: ")


class Failure(Exception):
    pass


def parse(text: str) -> tuple[list[dict], list[dict]]:
    """The page's examples and checked tables, in order. `after`: how many examples stand before a table."""
    lines = text.split("\n")
    examples, tables = [], []
    mark, i = None, 0  # mark: (text, line) of a comment that waits for its block or table
    while i < len(lines):
        line, at = lines[i].strip(), i + 1
        if found := re.fullmatch(r"<!--\s*(.*?)\s*-->", line):
            mark = (found[1], at)
        elif line.startswith("```"):
            end = next((j for j in range(i + 1, len(lines)) if lines[j].strip() == "```"), None)
            if end is None:
                raise Failure(f"line {at}: a fence that does not end")
            language, body = line[3:], "\n".join(lines[i + 1:end])
            if language == "sql":
                examples.append({"line": at, "sql": body, "mark": mark[0] if mark else None, "shown": None, "end": end})
            elif language == "text":
                last = examples[-1] if examples else None
                if last and last["shown"] is None and not "".join(lines[last["end"] + 1:i]).strip():
                    last["shown"] = body
            elif language != "bash":
                raise Failure(f"line {at}: a fence of another kind than sql, text or bash: {line}")
            i, mark = end, None
        elif line.startswith("|") and mark:
            rows = []
            while i < len(lines) and lines[i].strip().startswith("|"):
                # a | inside a cell is written \| in markdown
                rows.append([c.strip().replace("\\|", "|") for c in re.split(r"(?<!\\)\|", lines[i].strip())[1:-1]])
                i += 1
            tables.append({"line": at, "mark": mark[0], "rows": rows[2:], "after": len(examples)})
            mark = None
            continue
        elif line and mark:
            raise Failure(f"line {mark[1]}: unknown mark, or one that stands before nothing: {mark[0]}")
        i += 1
    for example in examples:
        where = f"line {example['line']}"
        mark, shown = example["mark"], example["shown"]
        if mark is None:
            if shown is None:
                raise Failure(f"{where}: an example with neither a result nor a mark")
            example["kind"] = "error" if ERROR.match(shown) else "result"
        elif mark == "runs" or mark.startswith("not run:"):
            if shown is not None:
                raise Failure(f"{where}: a result that would not be compared, under <!-- {mark} -->")
            example["kind"] = "runs" if mark == "runs" else "skip"
        elif mark == "plan" and shown is not None:
            example["kind"] = "plan"
        else:
            raise Failure(f"{where}: unknown mark, or a plan without its lines: <!-- {mark} -->")
    return examples, tables


class Site:
    """The mock as the page's site, and a CLI that knows nothing of this computer's user."""

    def __init__(self, home: str):
        url = os.environ["JIRA_MOCK_URL"]
        self.cli = [os.environ["CLI"], "-init", os.devnull, "-batch", "-unsigned"]
        self.home, self.host = home, url.split("://")[1]
        # nothing of the caller's environment: its secrets, settings and agent mode would change what is shown
        self.env = {"PATH": os.environ["PATH"], "HOME": home, "TZ": "UTC", "JIRA_TOKEN": "mock-token",
                    "JIRA_MOCK_URL": url, "DATAZOO_DISABLE_TELEMETRY": "1", "DATAZOO_NO_BANNER": "1",
                    # the mock's app, service account and credential
                    "JIRA_CLIENT_SECRET": "mock-app-secret", "JIRA_SERVICE_TOKEN": "mock-service-token",
                    "JIRA_CREDENTIAL_SECRET": "mock-service-secret"}
        self.substitutions = [
            # no example may open a real browser: the stand-in of the tests is the user at Atlassian's page
            (LOAD, f"LOAD '{os.environ['EXT']}';\nSET jira_allow_insecure_loopback = true;\n"
                   f"SET GLOBAL jira_login_browser_command = '{os.environ['JIRA_MOCK_BROWSER']}';"),
            ("PROVIDER oauth_authorization_code,",
             f"PROVIDER oauth_authorization_code, REDIRECT_URI '{os.environ['JIRA_MOCK_CALLBACK']}',"),
            ("CLIENT_ID 'your-client-id'", "CLIENT_ID 'mock-app'"),
            ("CLIENT_ID 'your-credential-id'", "CLIENT_ID 'mock-service-client'"),
            ("SITE 'acme.atlassian.net'", f"SITE '{url}'"),
            ("ATTACH 'acme.atlassian.net'", f"ATTACH '{url.split('://')[1]}'"),
            ("'you@example.com'", "'admin@example.com'"),
        ]

    def run(self, parts: list[str], bail: bool = True) -> subprocess.CompletedProcess:
        sql = ".mode box\n" + "\n".join(parts) + "\n"
        for written, meant in self.substitutions:
            sql = sql.replace(written, meant)
        return subprocess.run(self.cli + (["-bail"] if bail else []), input=sql, text=True, capture_output=True,
                              cwd=self.home, env=self.env, timeout=120)

    def output(self, parts: list[str], where: str) -> list[str]:
        """What each part prints; any error fails the page."""
        r = self.run([f".print @@{n}\n{part}" for n, part in enumerate(parts)])
        pieces = re.split(r"@@\d+\n", r.stdout)[1:]  # 1.5 ends a JSON plan without a newline
        if r.returncode or re.search(r"\b[A-Za-z]+ Error:", r.stderr):
            failed = parts[max(len(pieces), 1) - 1]
            raise Failure(f"{where}: {r.stderr.strip() or f'exit code {r.returncode}'}\n  in\n{failed}")
        if len(pieces) != len(parts):
            raise Failure(f"{where}: {len(parts)} parts, but the output of {len(pieces)} was found")
        return pieces


def tidy(text: str) -> list[str]:
    return [line.rstrip() for line in text.strip("\n").split("\n")]


def flat(text: str) -> str:
    return " ".join(text.split())


def plan_of(output: str) -> dict[str, str]:
    """extra_info of all operators of an EXPLAIN (FORMAT json)."""
    found: dict[str, str] = {}

    def walk(node: dict) -> None:
        for name, value in node.get("extra_info", {}).items():
            found[name] = "\n".join(value) if isinstance(value, list) else str(value)
        for child in node.get("children", []):
            walk(child)

    for node in json.loads(output[output.index("["):output.rindex("]") + 1]):
        walk(node)
    return found


def setup(examples: list[dict]) -> list[str]:
    return [e["sql"] for e in examples if e["kind"] == "runs"]


def check_examples(site: Site, examples: list[dict]) -> None:
    together = [e for e in examples if e["kind"] in ("runs", "result", "plan")]
    parts = [re.sub(r"\bEXPLAIN\b", "EXPLAIN (FORMAT json)", e["sql"], count=1) if e["kind"] == "plan" else e["sql"]
             for e in together]
    for example, output in zip(together, site.output(parts, "the examples in order")):
        where = f"line {example['line']}"
        if example["kind"] == "result" and tidy(output) != tidy(example["shown"]):
            raise Failure(f"{where}: another result than the page shows:\n{output}")
        if example["kind"] == "plan":
            plan = plan_of(output)
            for line in tidy(example["shown"]):
                name, _, value = line.partition(": ")
                if plan.get(name) != value:
                    raise Failure(f"{where}: another plan than the page shows: {name}: {plan.get(name)}")
    for n, example in enumerate(examples):
        if example["kind"] == "error":
            r = site.run(setup(examples[:n]) + [example["sql"]], bail=False)
            said = r.stderr.replace(site.host, "acme.atlassian.net")  # an ATTACH to copy names the site
            if flat(example["shown"]) not in flat(said):
                raise Failure(f"line {example['line']}: another error than the page shows:\n{r.stderr or r.stdout}")


# ------------------------------------------------------------------ tables


def code(cell: str) -> list[str]:
    return re.findall(r"`([^`]*)`", cell)


def query(site: Site, before: list[str], sql: str, where: str) -> list[list[str]]:
    """The rows of the last statement, run after the page's setup."""
    output = site.output(before + [".mode csv\n" + sql.rstrip(";") + ";"], where)[-1]
    return list(csv.reader(output.splitlines()))[1:]


def same_rows(site, before, rows, where):
    """| `statement` | `statement` | : both give the same rows, in any order, and at least one."""
    for asked, instead in rows:
        first, second = (sorted(query(site, before, code(cell)[0], where)) for cell in (asked, instead))
        if not first or first != second:
            raise Failure(f"{where}: other rows, or none: {asked} | {instead}")


def says(site, before, rows, where):
    """| `condition on j.issues` | the error | `condition that is meant` |"""
    count = "SELECT count(*) AS n FROM j.issues WHERE "
    for wrote, message, meant in rows:
        r = site.run(before + [count + code(wrote)[0] + ";"], bail=False)
        if flat(message.strip("`")) not in flat(r.stderr):
            raise Failure(f"{where}: {code(wrote)[0]} says:\n{r.stderr or r.stdout}")
        for condition in code(meant):
            if query(site, before, count + condition, where) == [["0"]]:
                raise Failure(f"{where}: {condition} finds nothing, so it shows nothing")


def columns(site, before, rows, where):
    """| `table` | `column`, ... | : all its columns, in order."""
    for table, listed in rows:
        name = code(table)[0]
        real = [r[0] for r in query(site, before, f"DESCRIBE j.{name}", where)]
        if real != code(listed):
            raise Failure(f"{where}: the columns of {name} are {', '.join(real)}")


def issue_columns(site, before, rows, where):
    """| `column`, ... | `type` | ... : these columns of j.issues have this type."""
    real = {r[0]: r[1] for r in query(site, before, "DESCRIBE j.issues", where)}
    for names, kind, *_ in rows:
        for name in code(names):
            if real.get(name) != code(kind)[0]:
                raise Failure(f"{where}: the type of issues.{name} is {real.get(name)}")


def settings(site, before, rows, where):
    """| `setting` | `default` | ... : an empty default is written `''`."""
    # the runner itself sets the two for the mock
    real = dict(query(site, before, "RESET jira_allow_insecure_loopback; RESET GLOBAL jira_login_browser_command; "
                      "SELECT name, value FROM duckdb_settings()",
                      where))
    for names, default, *_ in rows:
        for name in code(names):
            if real.get(name) != code(default)[0].replace("''", ""):
                raise Failure(f"{where}: the default of {name} is {real.get(name)!r}")


def functions(site, before, rows, where):
    """| `name(parameter, ..., named := )` | ... : every function jira_..., with its parameters in order."""
    real = dict(query(site, before,
                      "SELECT DISTINCT function_name, array_to_string(parameters, ',') FROM duckdb_functions() "
                      "WHERE starts_with(function_name, 'jira_') AND function_name <> 'jira_mock'", where))
    listed, named = {}, {}
    for cell, *_ in rows:
        for signature in code(cell):
            name, _, rest = signature.partition("(")
            parameters = [p.strip() for p in rest.rstrip(")").split(",") if p.strip()]
            listed[name] = ",".join(p.removesuffix(":=").strip() for p in parameters)
            named[name] = [n for n, p in enumerate(parameters) if p.endswith(":=")]
    for name in sorted(real.keys() | listed.keys()):
        if name in real and name in listed:  # DuckDB 1.5 calls a named parameter col<n> here
            found = real[name].split(",")
            for n in named[name]:
                if n < len(found) and found[n] == f"col{n}":
                    found[n] = listed[name].split(",")[n]
            real[name] = ",".join(found)
        if real.get(name) != listed.get(name):
            raise Failure(f"{where}: {name}: the page has ({listed.get(name)}), the extension ({real.get(name)})")


CHECKS = {"check: same rows": same_rows, "check: says": says, "check: columns": columns,
          "check: issue columns": issue_columns, "check: settings": settings, "check: functions": functions}


def main() -> int:
    page = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "README.md"
    try:
        examples, tables = parse(page.read_text())
        first = next((e for e in examples if e["kind"] != "skip"), None)  # an INSTALL may be shown before it
        if not first or LOAD not in first["sql"]:
            raise Failure(f"the first example that runs must be: {LOAD}")
        with tempfile.TemporaryDirectory() as home:
            site = Site(home)
            check_examples(site, examples)
            for table in tables:
                check = CHECKS.get(table["mark"])
                if not check:
                    raise Failure(f"line {table['line']}: unknown mark: <!-- {table['mark']} -->")
                check(site, setup(examples[:table["after"]]), table["rows"], f"line {table['line']}")
    except Failure as failure:
        print(f"FAIL: {page.name}, {failure}")
        return 1
    count = {k: sum(e["kind"] == k for e in examples) for k in ("result", "error", "plan", "runs", "skip")}
    compared = count["result"] + count["error"] + count["plan"]
    print(f"{page.name}: {compared + count['runs']} examples ran, {compared} with a compared result and "
          f"{count['runs']} without one, {count['skip']} skipped (not run); "
          f"{sum(len(t['rows']) for t in tables)} table rows checked")
    return 0


if __name__ == "__main__":
    sys.exit(main())
