"""scripts/run_stories_in_cli.py reads what the stories use of DuckDB's test format, and compares as strictly."""

import importlib.util
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("stories_in_cli", ROOT / "scripts" / "run_stories_in_cli.py")
cli = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = cli  # dataclasses look there
spec.loader.exec_module(cli)

STORY = """# name: a
require jira

require-env SITE

# why
statement ok
SET x = '${SITE}';

query II
SELECT 1,
       2;
----
1\t2
3\tNULL

statement error
SELECT oops;
----
Did you mean "x"?
"""


def test_records():
    ok, query, error = cli.read(STORY, {"SITE": "acme"})
    assert (ok.kind, ok.line, ok.sql, ok.expected) == ("ok", 7, "SET x = 'acme';", [])
    assert (query.kind, query.sql, query.expected) == ("query", "SELECT 1,\n       2;", ["1\t2", "3\tNULL"])
    assert (error.kind, error.expected) == ("error", ['Did you mean "x"?'])


@pytest.mark.parametrize("text,complaint", [
    ("require-env NOPE\n", "1: NOPE is not set"),
    ("query I\nSELECT 1;\n----\n1\n\nmode skip\n", "6: unknown"),
    ("statement maybe\nSELECT 1;\n", "1: unknown"),
    ("query I\nSELECT 1;\n", "1: no expected result"),
    ("# only a comment\n", "no record"),
])
def test_what_it_does_not_know_is_an_error(text, complaint):
    with pytest.raises(ValueError, match=complaint):
        cli.read(text, {})


@pytest.mark.parametrize("kind,expected,out,err,fine", [
    ("ok", [], "", "", True),
    ("ok", [], "", "Binder Error: x", False),
    ("query", ["1", "2"], "1\n2\n", "", True),
    ("query", ["1", "2"], "1\n", "", False),
    ("query", ["1"], "1\n", "IO Error: later", False),
    ("query", [], "1\n", "", False),
    ("query", ["<REGEX>:a.*c"], "abc\n", "", True),
    ("query", ["<REGEX>:a.*c"], "abcd\n", "", False),
    ("query", ["physical_plan\t<REGEX>:.*id IN \\([0-9]+.*"], "╭─ Scan ─╮\n│ JQL: id │\n│ IN (12) │\n╰────────╯\n", "", True),
    ("query", ["physical_plan\t<REGEX>:.*id IN \\([0-9]+.*"], "╭─ Scan ─╮\n│ JQL: none │\n╰────────╯\n", "", False),
    ("error", ["needs a site"], "", "Binder Error: ATTACH needs a site or", True),
    ("error", ["needs a site"], "", "Binder Error: other", False),
    ("error", ["needs a site"], "", "", False),
    ("error", ["<REGEX>:.*a+b.*"], "", "Error:\nxaabx", True),
    ("error", ["<REGEX>:a+b"], "", "Error: aab", False),
])
def test_what_counts_as_right(kind, expected, out, err, fine):
    assert cli.matches(cli.Record(kind, 1, "", expected), out, err) == fine


def test_test_dir_is_a_folder_of_the_session():
    """As in DuckDB's runner: a story can write a file and read it back."""
    record = cli.Record("query", 1, "SELECT '{TEST_DIR}/x.parquet';", [])
    home = Path("/tmp/session")
    assert cli.statement(record, home) == "SELECT '/tmp/session/x.parquet';"
