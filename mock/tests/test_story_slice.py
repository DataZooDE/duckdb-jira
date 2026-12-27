"""scripts/story_slice.py leaves out of the stories what needs a slice that test/sql/SLICE does not name."""

import importlib.util
import re
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("story_slice", ROOT / "scripts" / "story_slice.py")
story_slice = importlib.util.module_from_spec(spec)
spec.loader.exec_module(story_slice)
cut, main = story_slice.cut, story_slice.main

STORY = """statement ok
always

#= only slice 1-2
early
#= end
#= only slice 3
third
#= end
#= from slice 4
late
#= end
#= needs slices 4 6
both
#= end
last
"""


@pytest.mark.parametrize("slices,parts", [
    ({0}, []), ({1}, ["early"]), ({1, 2}, ["early"]), ({1, 2, 3}, ["third"]), ({1, 2, 3, 4}, ["late"]),
    ({1, 2, 3, 6}, ["third"]), ({1, 2, 3, 4, 6}, ["late", "both"]), ({1, 2, 3, 4, 7}, ["late"]),
])
def test_the_finished_slices_have_their_parts(slices, parts):
    out = cut(STORY, slices)
    assert [p for p in ("early", "third", "late", "both") if p in out] == parts
    assert "always" in out and "last" in out and "#=" not in out


@pytest.mark.parametrize("slices,kept", [({1, 2, 3, 4}, True), ({1, 2, 3, 4, 7}, True), ({1, 2, 3, 4, 6}, False), ({6}, False)])
def test_a_part_goes_when_the_slice_that_replaces_it_comes(slices, kept):
    """What holds until the writes are there (6) holds with the mirror (7) too."""
    assert ("read-only" in cut("#= only slice 1-5\nread-only\n#= end\n", slices)) == kept


def test_lines_keep_their_numbers():
    """A failing line of the copy is the same line of the story; a blank line ends a record."""
    out = cut(STORY, {1, 2, 3}).split("\n")
    assert len(out) == len(STORY.split("\n")) and out[7] == "third" and out[3:6] == ["", "", ""]


@pytest.mark.parametrize("text,complaint", [
    ("#= from slice 2\nx\n", "story:1: this part has no '#= end'"),
    ("x\n#= end\n", "story:2: '#= end' without a part"),
    ("#= from slice 2\n#= from slice 3\n#= end\n#= end\n", "story:2: a part inside a part"),
    ("#= since slice 2\nx\n#= end\n", "story:1: unknown mark"),
    ("#= only slice 3-1\nx\n#= end\n", "story:1: unknown mark"),
    ("  #= from slice 2\nx\n#= end\n", "story:1: unknown mark"),
    ("#=from slice 2\nx\n#= end\n", "story:1: unknown mark"),
    ("#= needs slices 6\nx\n#= end\n", "story:1: unknown mark"),
    ("#= needs slices 6,7\nx\n#= end\n", "story:1: unknown mark"),
])
def test_a_wrong_mark_is_an_error(text, complaint):
    with pytest.raises(ValueError, match=complaint):
        cut(text, {1})


def tree(tmp_path, **stories):
    (tmp_path / "src").mkdir()
    for name, text in stories.items():
        (tmp_path / "src" / f"{name}.test").write_text(text)
    (tmp_path / "SLICE").write_text("1 2 3\n")
    return ["--src", str(tmp_path / "src"), "--out", str(tmp_path / "out"), "--slice-file", str(tmp_path / "SLICE")]


def test_the_stories_are_copied_for_the_slice_in_the_file(tmp_path):
    args = tree(tmp_path, a=STORY, b="statement ok\nx\n")
    (tmp_path / "out").mkdir()
    (tmp_path / "out" / "removed_story.test").write_text("old")
    (tmp_path / "out" / "notes.txt").write_text("keep")
    assert main(args) == 0
    assert sorted(p.name for p in (tmp_path / "out").iterdir()) == ["a.test", "b.test", "notes.txt"]
    assert "third" in (tmp_path / "out" / "a.test").read_text() and "early" not in (tmp_path / "out" / "a.test").read_text()
    assert main(args + ["--slices", "1"]) == 0
    assert "early" in (tmp_path / "out" / "a.test").read_text()


@pytest.mark.parametrize("content", ["", "three", "-1", "1,2", "1 2 2", "2 1", "1-4"])
def test_a_slice_file_that_is_no_rising_list_is_an_error(tmp_path, capsys, content):
    args = tree(tmp_path, a=STORY)
    (tmp_path / "SLICE").write_text(content)
    assert main(args) == 1 and "SLICE" in capsys.readouterr().err


def test_a_wrong_story_leaves_no_half_copy(tmp_path, capsys):
    args = tree(tmp_path, a="x\n", b="#= from slice 2\n")
    assert main(args) == 1 and "b.test:1" in capsys.readouterr().err
    assert not (tmp_path / "out").exists()


def test_the_stories_are_never_overwritten(tmp_path):
    args = tree(tmp_path, a=STORY)
    args[3] = args[1]
    assert main(args) == 1 and (tmp_path / "src" / "a.test").read_text() == STORY


@pytest.mark.parametrize("last", range(10))
def test_every_story_of_the_repository_can_be_cut(last):
    stories = list((ROOT / "test" / "sql" / "stories").glob("*.test"))
    assert stories
    for story in stories:
        out = cut(story.read_text(), set(range(last + 1)), story.name)
        assert not [line for line in out.split("\n") if line.startswith("#=")]


def test_a_story_without_a_statement_in_this_slice_is_not_copied(tmp_path, capsys):
    later = "# a comment\n\n#= from slice 4\nrequire jira\n\nquery I\nSELECT 1\n----\n1\n\n#= end\n"
    args = tree(tmp_path, a=STORY, b=later, c="# a comment\n\nrequire jira\n")
    assert main(args) == 0
    assert [p.name for p in (tmp_path / "out").iterdir()] == ["a.test"]
    assert "1 stories for slices 1 2 3" in capsys.readouterr().out
    assert main(args + ["--slices", "1", "2", "3", "4"]) == 0
    assert (tmp_path / "out" / "b.test").exists()
    assert main(args + ["--slices", "1", "2", "3"]) == 0  # a copy of another slice does not stay
    assert not (tmp_path / "out" / "b.test").exists()


def test_a_slice_without_any_story_is_an_error(tmp_path, capsys):
    args = tree(tmp_path, a="#= from slice 4\nstatement ok\nx\n\n#= end\n")
    assert main(args) == 1 and "no story for slices 1 2 3" in capsys.readouterr().err


FIRST = {
    1: {"first_five_minutes", "quality_engineer"},
    2: {"support_lead"},
    3: {"scrum_master", "limited_user"},
    4: {"flow_analyst", "blocked_work", "files_analyst"},
    5: {"my_own_login", "service_job"},
    6: {"team_writes", "workflow_rules", "bulk_import", "bulk_update", "files_billing", "files_rerun",
        "files_service_desk"},
    7: {"mirror_a_project"},
}
READING = {1, 2, 3, 4}


def stories(tmp_path, slices):
    assert main(["--slices", *map(str, sorted(slices)), "--out", str(tmp_path)]) == 0
    return {p.stem: p.read_text() for p in tmp_path.glob("*.test")}


@pytest.mark.parametrize("slices", [{1}, {1, 2}, {1, 2, 3}, READING, READING | {5}, READING | {6}, READING | {7}, READING | {6, 7},
                                    READING | {5, 6, 7}])
def test_the_stories_of_the_finished_slices(tmp_path, slices):
    expected = set().union(*(FIRST[s] for s in slices))
    if {6, 7} <= slices:
        expected.add("nightly_mirror")  # changes issues between two runs of the mirror
    assert set(stories(tmp_path, slices)) == expected


def test_the_mirror_does_not_bring_the_writes(tmp_path):
    before, after = stories(tmp_path, READING), stories(tmp_path, READING | {7})
    assert after.pop("mirror_a_project")
    assert after == before


def test_on_any_site_run_only_stories_without_the_data_of_the_mock(tmp_path):
    args = ["--slices", "1", "--out", str(tmp_path), "--any-site"]
    assert main(args) == 0
    assert [p.stem for p in tmp_path.glob("*.test")] == ["first_five_minutes"]


def test_the_repository_names_its_slices():
    assert re.fullmatch(r"[0-9]( [0-9])*\n", (ROOT / "test" / "sql" / "SLICE").read_text())
