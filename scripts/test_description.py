#!/usr/bin/env python3
"""The community descriptor says nothing that the code, the README and the guides do not say.

The README's runner (scripts/run_readme.py) proves the pages against the extension; this ties the descriptor to them (the
statements to the README, the lists of tables and functions to the guides) and to the version in the source. No build needed. Usage: python3 scripts/test_description.py
"""

import re
import sys
from pathlib import Path

from run_readme import code, parse

ROOT = Path(__file__).resolve().parent.parent


def read(path: str) -> str:
    return (ROOT / path).read_text()


def block(text: str, key: str) -> str:
    """A `key: |` block, without its indentation. Empty if there is none."""
    found = re.search(rf"^( +){key}: \|\n((?:\1 .*\n|\s*\n)*)", text, re.M)
    if not found:
        return ""
    indent = len(found[1]) + 2
    return "\n".join(line[indent:] for line in found[2].split("\n")).strip()


def value(text: str, key: str) -> str:
    found = re.search(rf'^ +{key}: *"?([^"\n]*)"?$', text, re.M)
    return found[1] if found else ""


def statements(sql: str) -> list[str]:
    lines = [line for line in sql.split("\n") if not line.lstrip().startswith("--")]
    return [" ".join(s.split()) for s in "\n".join(lines).split(";") if s.strip()]


def main() -> int:
    description = read("docs/community/description.yml")
    examples, _ = parse(read("README.md"))
    listed = {t["mark"]: t["rows"] for page in ("docs/tables.md", "docs/reference.md") for t in parse(read(page))[1]}
    failures = []

    def expect(what: str, is_: object, should: object) -> None:
        if is_ != should:
            failures.append(f"{what}: {is_!r}, not {should!r}")

    version = re.search(r'JIRA_VERSION = "([^"]+)"', read("src/ext/jira_extension.cpp"))[1]
    expect("extension.version", value(description, "version"), version)

    short = value(description, "description")
    expect("extension.description says read-only without 'by default'", "read-only" in short and "read-only by default" not in short, False)

    # The guides show these tables and functions; both lists are checked against the extension by the README's runner.
    text = block(description, "extended_description")
    names = {"Tables": ["issues"] + [code(row[0])[0] for row in listed["check: columns"]],
             "Functions": [signature.partition("(")[0] for row in listed["check: functions"]
                           for signature in code(row[0])]}
    for heading, should in names.items():
        line = re.search(rf"^{heading}: (.*(?:\n.+)*)", text, re.M)
        expect(f"the {heading.lower()} of extended_description", sorted(code(line[1])) if line else [], sorted(should))

    # hello_world: nothing but statements of README examples, which run.
    hello = statements(block(description, "hello_world"))
    shown = {s for example in examples if example["kind"] in ("runs", "result") for s in statements(example["sql"])}
    expect("statements of hello_world that the README does not run", [s for s in hello if s not in shown], [])
    expect("hello_world has a query", any(s.startswith("SELECT") for s in hello), True)

    # the two DuckDB lines, and the platforms that the pipeline does not build
    for line in (re.search(r'DUCKDB_TAG="v([^"]+)"', read("scripts/duckdb_version.env"))[1],
                 re.search(r"^DUCKDB=v(\S+)", read("scripts/test_on_1.5.6.sh"), re.M)[1]):
        expect(f"extended_description names DuckDB {line}", line in text, True)
    excluded = value(description, "excluded_platforms")
    for built in re.findall(r"exclude_archs: '([^']+)'", read(".github/workflows/MainDistributionPipeline.yml")):
        expect("excluded_platforms as the pipeline", excluded, built)

    for failure in failures:
        print(f"FAIL: description.yml, {failure}")
    if not failures:
        print("test_description: description.yml agrees with the code, the README and the guides")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
