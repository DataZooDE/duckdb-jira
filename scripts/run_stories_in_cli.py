#!/usr/bin/env python3
"""Runs stories as a user does: in a stock DuckDB CLI that loads the shipped extension, one session per story.

DuckDB's own test runner has the extension linked in. This one reads the part of its test format that the stories use, and
stops at anything else. An error text matches if it holds the expected one, or all of it matches after <REGEX>:

    scripts/run_stories_in_cli.py <duckdb> <jira.duckdb_extension> <folder with stories>
"""

from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

MARK = "=== record "  # printed after each record, to both streams
REGEX = "<REGEX>:"
PLAN = "physical_plan\t"  # the first column of EXPLAIN
CHANGES = re.compile(r"^(?:INSERT|UPDATE|DELETE)\b", re.I)  # the CLI prints their count only when asked


@dataclass
class Record:
    kind: str  # ok, error, query
    line: int
    sql: str
    expected: list[str]


def read(text: str, env: dict[str, str]) -> list[Record]:
    records = []
    lines = text.split("\n")
    at = 0
    while at < len(lines):
        first = at
        head = lines[at].strip()
        at += 1
        if not head or head.startswith("#"):
            continue
        words = head.split()
        if words[0] == "require" and len(words) == 2:
            continue  # the CLI brings DuckDB's own extensions
        if words[0] == "require-env" and len(words) == 2:
            if words[1] not in env:
                raise ValueError(f"{first + 1}: {words[1]} is not set")
            continue
        kind = {("statement", "ok"): "ok", ("statement", "error"): "error"}.get(tuple(words))
        if words[0] == "query" and len(words) == 2:
            kind = "query"
        if not kind:
            raise ValueError(f"{first + 1}: unknown: {head}")
        block = []
        while at < len(lines) and lines[at].strip():
            block.append(lines[at])
            at += 1
        if "----" not in block and kind != "ok":
            raise ValueError(f"{first + 1}: no expected result")
        end = block.index("----") if "----" in block else len(block)
        sql = re.sub(r"\$\{(\w+)\}", lambda m: env[m[1]], "\n".join(block[:end]))
        records.append(Record(kind, first + 1, sql, block[end + 1:]))
    if not records:
        raise ValueError("no record")
    return records


def same(expected: str, actual: str) -> bool:
    if expected.startswith(REGEX):
        return re.fullmatch(expected[len(REGEX):], actual, re.S) is not None
    return expected == actual


def matches(record: Record, out: str, err: str) -> bool:
    if record.kind == "error":
        expected = "\n".join(record.expected)
        return bool(err.strip()) and (same(expected, err.strip()) if expected.startswith(REGEX) else expected in err)
    if err.strip():
        return False
    if len(record.expected) == 1 and record.expected[0].startswith(PLAN + REGEX):
        # the CLI draws a plan in boxes and breaks long lines in them, so spaces do not count
        return re.fullmatch(record.expected[0][len(PLAN + REGEX):].replace(" ", ""), re.sub(r"[\s\u2500-\u257f]", "", out)) is not None
    rows = out.splitlines()
    return record.kind == "ok" or (len(rows) == len(record.expected) and all(map(same, record.expected, rows)))


def statement(record: Record, home: Path) -> str:
    """{TEST_DIR} is what DuckDB's runner makes of it: a folder to write into."""
    return record.sql.replace("{TEST_DIR}", str(home)).rstrip().rstrip(";") + ";"


def run(cli: str, extension: str, records: list[Record]) -> list[tuple[str, str]]:
    """What each record printed: (results, errors)."""
    options = ["-batch", "-unsigned"]
    if "-no-agent" in subprocess.run([cli, "-help"], text=True, capture_output=True).stdout:
        options.append("-no-agent")  # it would print errors in another form
    with tempfile.TemporaryDirectory() as home:  # neither ~/.duckdbrc nor extensions of this machine
        script = [f"LOAD '{extension}';", ".mode list", '.separator "\\t"', ".headers off", ".nullvalue NULL"]
        for number in range(len(records) + 1):  # the first mark ends the preparation
            if number:
                record = records[number - 1]
                counted = record.kind == "query" and CHANGES.match(record.sql)
                script += [".changes on"] * bool(counted) + [statement(record, Path(home))] + [".changes off"] * bool(counted)
            script += [f".print {MARK}{number}", f".shell sh mark {number}"]
        # a file, as DuckDB 1.5 quotes every word after .shell, also a '>&2'
        Path(home, "mark").write_text(f"echo '{MARK}'$1 >&2\n")
        done = subprocess.run([cli, *options], input="\n".join(script) + "\n", text=True, capture_output=True, cwd=home,
                              env=os.environ | {"HOME": home}, timeout=600)
    parts = []
    for stream in (done.stdout, done.stderr):
        # not only at the start of a line: DuckDB 2.0 ends a warning, as of COPY ... PARTITION_BY, with a colour code and no
        # newline
        cut = re.split(rf"{MARK}\d+\n", stream)
        if len(cut) != len(records) + 2:
            raise ValueError(f"the CLI stopped early (exit code {done.returncode}): {done.stderr[-2000:]}")
        parts.append(cut)
    if parts[1][0].strip():
        raise ValueError(f"LOAD failed: {parts[1][0].strip()}")
    results = [re.sub(r"^changes: +(\d+) +total_changes: \d+$", r"\1", out, flags=re.M) for out in parts[0][1:-1]]
    return list(zip(results, parts[1][1:-1]))


def main() -> int:
    cli, extension, folder = sys.argv[1], str(Path(sys.argv[2]).resolve()), Path(sys.argv[3])
    stories = sorted(folder.glob("*.test"))
    failed = 0 if stories else 1
    for story in stories:
        try:
            records = read(story.read_text(encoding="utf-8"), dict(os.environ))
            answers = run(cli, extension, records)
        except ValueError as e:
            print(f"FAIL {story.name}:{e}")
            failed += 1
            continue
        wrong = [(r, a) for r, a in zip(records, answers) if not matches(r, *a)]
        for record, (out, err) in wrong:
            print(f"FAIL {story.name}:{record.line}\n{record.sql}\nexpected ({record.kind}):\n" + "\n".join(record.expected)
                  + f"\ngot:\n{out}{err}")
        failed += len(wrong)
        print(f"{story.name}: {len(records) - len(wrong)} of {len(records)} records as expected, in a stock CLI")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
