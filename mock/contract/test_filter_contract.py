"""J-8, J-9, J-10, J-16: which issues a condition finds, compared with their own values."""

from __future__ import annotations

import pytest

from conftest import LABELS, STORY_POINTS


def named(field):
    return lambda f: (f[field] or {}).get("name")


@pytest.mark.assumption("J-8")
def test_names_ignore_case(same):
    for condition in ('status = "In Progress"', 'status = "in progress"', 'status IN ("IN PROGRESS", "Nope")'):
        same(condition, lambda f: named("status")(f) == "In Progress")
    same('issuetype = "STORY"', lambda f: named("issuetype")(f) == "Story")
    same('priority = "high"', lambda f: named("priority")(f) == "High")
    same('resolution = "done"', lambda f: named("resolution")(f) == "Done")


@pytest.mark.assumption("J-8")
def test_empty_values(same, issues, finds, observe):
    same("resolution IS EMPTY", lambda f: f["resolution"] is None)
    same("resolution IS NOT EMPTY", lambda f: f["resolution"] is not None)
    same("duedate IS NOT EMPTY", lambda f: f["duedate"] is not None)
    same("cf[10016] IS EMPTY", lambda f: f[STORY_POINTS] is None)
    same("cf[10016] IS NOT EMPTY", lambda f: f[STORY_POINTS] is not None)
    same('duedate != "2026-12-31"', lambda f: f["duedate"] not in (None, "2026-12-31"))
    same('NOT duedate = "2026-12-31"', lambda f: f["duedate"] not in (None, "2026-12-31"))
    same('status != "Nope"', lambda f: True)
    observe("resolution.quoted_unresolved_is_empty", finds('resolution = "Unresolved"') == finds("resolution IS EMPTY"))


@pytest.mark.assumption("J-57")
@pytest.mark.parametrize("jql, field", [
    ("resolution", "resolution"), ("duedate", "duedate"), ("cf[10016]", STORY_POINTS), ("assignee", "assignee"),
    ("reporter", "reporter"), ("priority", "priority"), ("labels", "labels"), ("parent", "parent"),
    ("description", "description"), ("status", "status"), ("issuetype", "issuetype"), ("created", "created")])
def test_empty_means_without_a_value(finds, issues, jql, field):
    """The scan sends IS [NOT] NULL as IS [NOT] EMPTY: if the two differ, rows are missing."""
    having = {i for i, f in issues.items() if f.get(field) not in (None, [])}
    assert finds(f"{jql} IS NOT EMPTY") == having
    assert finds(f"{jql} IS EMPTY") == set(issues) - having


@pytest.mark.assumption("J-58")
@pytest.mark.parametrize("count", [100, 1000, 5000, 20000])
def test_a_long_list_of_values(site, run, issues, observe, count):
    """All of it counts, or it is refused: a list that is cut off silently would lose rows."""
    wanted = sorted(issues)[:3]
    others = [str(9_000_000 + n) for n in range(count - 3)]
    answer = site.page(f"{run} AND id IN ({', '.join(others + wanted)})", maxResults=100, fields=["id"])
    observe(f"env.jql.in_{count}", answer.status_code)
    if answer.status_code == 200:
        assert {i["id"] for i in answer.json()["issues"]} == set(wanted)
    else:
        assert answer.status_code in (400, 413, 414)


@pytest.mark.assumption("J-34")
def test_the_project_alone_brings_the_key(site, run, issues):
    found = site.page(run, maxResults=100, fields=["project"]).json()["issues"]
    assert len(found) == 100 and all(i["key"] == issues[i["id"]]["key"] for i in found)


@pytest.mark.assumption("J-9")
def test_labels_with_every_escape(same):
    for label in LABELS:
        literal = label.replace("\\", "\\\\").replace('"', '\\"')
        same(f'labels = "{literal}"', lambda f, label=label: label in f["labels"])
        same(f'labels = "{literal.swapcase()}"', lambda f, label=label: label in f["labels"])
    same(r'labels = "\u006ceak"', lambda f: "leak" in f["labels"])


@pytest.mark.assumption("J-16")
def test_numbers(same):
    def points(test):
        return lambda f: f[STORY_POINTS] is not None and test(f[STORY_POINTS])
    same('cf[10016] = "2.5"', points(lambda v: v == 2.5))
    same('cf[10016] = "-3"', points(lambda v: v == -3))
    same('cf[10016] >= "2"', points(lambda v: v >= 2))
    same('cf[10016] <= "3"', points(lambda v: v <= 3))
    same('cf[10016] < "2.5"', points(lambda v: v < 2.5))
    same('cf[10016] IN ("-3", "2.5")', points(lambda v: v in (-3, 2.5)))


@pytest.mark.assumption("J-16")
def test_dates(same):
    same('duedate = "2026-12-31"', lambda f: f["duedate"] == "2026-12-31")
    same('duedate >= "2026-12-31"', lambda f: (f["duedate"] or "") >= "2026-12-31")
    same('duedate < "2026-12-31"', lambda f: f["duedate"] is not None and f["duedate"] < "2026-12-31")
    same('duedate > "2026-12-30"', lambda f: (f["duedate"] or "") > "2026-12-30")


@pytest.mark.assumption("J-10")
def test_the_text_search_is_fuzzy(same, finds, issues, observe):
    def has(*words):
        return lambda f: all(w in f["summary"].lower() for w in words)
    same('summary ~ "pump"', has("pump"))  # also "Pumps"
    same('summary ~ "leaks"', has("leak"))  # also "leaking"
    phrase = {issues[i]["summary"] for i in finds('summary ~ "\\"pump leaks\\""')}
    assert "Pump leaks" in phrase
    observe("text.phrase_finds_inflected_words", "Pumps leaking at 5°C" in phrase)
    assert finds('summary ~ "ump"') == set()


@pytest.mark.assumption("J-29")
def test_the_match_all_condition_keeps_every_issue(same):
    same("project IS NOT EMPTY", lambda f: True)
