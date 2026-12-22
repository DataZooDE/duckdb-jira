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
