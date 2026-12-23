"""What each JQL condition matches, compared with the issues' own values."""

import datetime as dt

import pytest

from conftest import API


@pytest.fixture
def issues(client):
    r = client.post(f"{API}/search/jql", json={"jql": "project IS NOT EMPTY", "maxResults": 100, "fields": ["*all"]})
    return {i["key"]: i["fields"] | {"id": i["id"], "key": i["key"]} for i in r.json()["issues"]}


@pytest.fixture
def matches(search, issues):
    """matches(jql, predicate): the query finds exactly the issues whose fields satisfy the predicate, and some of them."""
    def check(jql, predicate, some=True):
        expected = {k for k, f in issues.items() if predicate(f)}
        assert set(search(jql)) == expected, jql
        assert bool(expected) == some, f"{jql}: the seed has no example"
    return check


def name(field):
    return lambda f: (f[field] or {}).get("name")


@pytest.mark.assumption("J-8")
def test_names_ignore_case_and_unknown_ones_match_nothing(matches):
    for jql in ('status = "Done"', "status = done", 'status IN ("DONE", "Nope")', "status = 10012", 'status = "10012"'):
        matches(jql, lambda f: name("status")(f) == "Done")
    matches('status = "Nope"', lambda f: False, some=False)
    matches('status != "Nope"', lambda f: True)
    matches('issuetype NOT IN (Bug, "task")', lambda f: name("issuetype")(f) not in ("Bug", "Task"))
    matches('project = "sup"', lambda f: f["project"]["key"] == "SUP")
    matches('project = "pump controller"', lambda f: f["project"]["key"] == "DEV")


@pytest.mark.assumption("J-8")
def test_empty_values_match_only_is_empty(matches):
    matches("resolution IS EMPTY", lambda f: f["resolution"] is None)
    matches("resolution = Unresolved", lambda f: f["resolution"] is None)
    matches('resolution = "unresolved"', lambda f: f["resolution"] is None)
    matches("assignee is not null", lambda f: f["assignee"] is not None)
    matches("assignee = EMPTY", lambda f: f["assignee"] is None)
    matches("resolution != Duplicate", lambda f: f["resolution"] is not None)
    matches("NOT resolution = Duplicate", lambda f: f["resolution"] is not None)
    matches("labels IS EMPTY", lambda f: not f["labels"])
    matches("cf[10016] IS NOT EMPTY", lambda f: f["customfield_10016"] is not None)
    matches("description IS EMPTY", lambda f: f["description"] is None)


def test_people(matches):
    jurgen = "712020:a0000003"
    matches(f'assignee = "{jurgen}"', lambda f: (f["assignee"] or {}).get("accountId") == jurgen)
    matches(f'assignee IN ("{jurgen}", EMPTY)', lambda f: (f["assignee"] or {}).get("accountId") in (jurgen, None))
    matches("reporter = currentUser()", lambda f: False, some=False)
    matches('assignee = "nobody"', lambda f: False, some=False)


@pytest.mark.assumption("J-9")
def test_labels_with_every_escape(matches):
    for literal, label in (('"leak"', "leak"), ('"KÜHLUNG"', "kühlung"), ('"regression"', "Regression"),
                           (r'"back\\slash"', "back\\slash"), (r'"q\"uote"', 'q"uote'), ("'q\"uote'", 'q"uote'),
                           ('"it\'s"', "it's"), (r"'it\'s'", "it's"), (r'"\u006ceak"', "leak")):
        matches(f"labels = {literal}", lambda f, label=label: label in f["labels"])
    matches('labels != "leak"', lambda f: f["labels"] and "leak" not in f["labels"])


def test_versions_components_and_options(matches):
    def names(field):
        return lambda f: [v["name"] for v in f[field]]
    matches('fixVersion = "2.0"', lambda f: "2.0" in names("fixVersions")(f))
    matches('affectedVersion = "2.0"', lambda f: "2.0" in names("versions")(f))
    matches('component IN ("api", "Firmware")', lambda f: {"API", "Firmware"} & set(names("components")(f)))
    matches('cf[10030] = "gold"', lambda f: (f["customfield_10030"] or {}).get("value") == "Gold")
    matches('"Customer Tier" = Gold', lambda f: (f["customfield_10030"] or {}).get("value") == "Gold")
    matches('cf[10031] = "EMEA"', lambda f: "EMEA" in [o["value"] for o in f["customfield_10031"] or []])
    matches('Sprint = "DEV Sprint 1"', lambda f: 1 in [s["id"] for s in f["customfield_10020"] or []])


@pytest.mark.assumption("J-16")
def test_numbers(matches):
    def points(test):
        return lambda f: f["customfield_10016"] is not None and test(f["customfield_10016"])
    matches('cf[10016] = "0.5"', points(lambda v: v == 0.5))
    matches('cf[10016] >= "2" AND cf[10016] < 5', points(lambda v: 2 <= v < 5))
    matches('cf[10016] IN ("1", 2.0)', points(lambda v: v in (1, 2)))
    matches('cf[10016] != 1', points(lambda v: v != 1))
    matches('cf[10036] = "-1"', lambda f: f["customfield_10036"] == -1)


@pytest.mark.assumption("J-16")
def test_dates(matches):
    matches('duedate >= "2026-02-10" AND due <= "2026/02/20"', lambda f: "2026-02-10" <= (f["duedate"] or "") <= "2026-02-20")
    matches('duedate = "2026-02-10"', lambda f: f["duedate"] == "2026-02-10")
    matches('duedate > "2026-02-10"', lambda f: (f["duedate"] or "") > "2026-02-10")
    matches('cf[10033] <= "2026-06-06"', lambda f: "" < (f["customfield_10033"] or "") <= "2026-06-06")


@pytest.mark.assumption("J-5")
def test_times_are_wall_clock_minutes_of_the_user(matches, issues, search, agent):
    def at(field, text, zone="+01:00"):
        bound = dt.datetime.fromisoformat(f"{text}:00{zone}")
        return lambda f: bool(f[field]) and dt.datetime.fromisoformat(f[field]) >= bound
    some = issues["DEV-10"]["created"]
    minute = some[:16].replace("T", " ")
    matches(f'created >= "{minute}"', at("created", minute))
    matches(f'created < "{minute}"', lambda f: not at("created", minute)(f))
    matches(f'created = "{minute}"', lambda f: False, some=False)  # the exact instant, not the minute
    matches('resolved >= "2026-01-20"', at("resolutiondate", "2026-01-20 00:00"))
    matches('cf[10034] >= "2026-01-20 12:00"', at("customfield_10034", "2026-01-20 12:00"))
    matches('created >= "2026-07-01 00:00" OR created >= "0001-01-01"', lambda f: True)
    # the same literal is another instant for a user in New York
    seen = search(f'created >= "{minute}"', by=agent)
    visible = search("project IS NOT EMPTY", by=agent)
    assert set(seen) == {k for k in visible if at("created", minute, "-05:00")(issues[k])}


@pytest.mark.assumption("J-4")
def test_id_ranges_follow_the_number_in_the_key(matches, issues, search):
    """Two issues created at the same time can have ids and keys in opposite order; SUP-20 and SUP-21 do."""
    assert int(issues["SUP-20"]["id"]) > int(issues["SUP-21"]["id"])

    def sup(test):
        return lambda f: f["project"]["key"] == "SUP" and test(int(f["key"][4:]))
    low, high = issues["SUP-10"]["id"], issues["SUP-21"]["id"]
    matches(f"project = SUP AND id >= {low} AND id < {high}", sup(lambda n: 10 <= n < 21))
    matches(f"project = SUP AND id >= {high}", sup(lambda n: n >= 21))
    matches('project = SUP AND key < "SUP-21"', sup(lambda n: n < 21))
    keys = search("project = SUP ORDER BY id")
    assert keys == search("project = SUP ORDER BY key") == sorted(keys, key=lambda k: int(k[4:]))
    assert search("project = SUP") == keys[::-1]
    matches(f'issuekey IN ({low}, "sup-20", 99999999)', lambda f: f["key"] in ("SUP-10", "SUP-20"))
    matches(f"id = {low} OR key = SUP-20", lambda f: f["key"] in ("SUP-10", "SUP-20"))
    matches("parent = DEV-1", lambda f: f.get("parent", {}).get("id") == issues["DEV-1"]["id"])


@pytest.mark.assumption("J-32")
def test_times_sort_newest_first_unless_asc_is_written(search, issues):
    def created(jql):
        return [issues[k]["created"] for k in search(f"project = SUP {jql}")]
    down = sorted(created(""), reverse=True)
    assert created("ORDER BY created") == created("ORDER BY created DESC") == down
    assert created("ORDER BY created ASC") == down[::-1]


@pytest.mark.assumption("J-10")
def test_the_text_search_is_fuzzy(matches):
    def has(*words):
        return lambda f: all(w in f["summary"].lower() for w in words)
    matches('summary ~ "pump"', has("pump"))  # also "pumps"
    matches('summary ~ "PUMPS"', has("pump"))
    matches('summary ~ "pump restarts"', has("pump", "restarts"))
    matches('summary ~ "\\"seal leaks\\""', has("seal leaks"))
    matches('summary ~ "\\"seals leak\\""', lambda f: False, some=False)  # a phrase finds no other forms of its words
    matches('summary ~ "dicht*"', has("dichtung"))
    matches('summary ~ "ump"', lambda f: False, some=False)  # words, not substrings
    matches('summary !~ "pump"', lambda f: not has("pump")(f))
    matches('text ~ "seeded"', lambda f: f["description"] is not None)


def test_precedence_and_order(matches, search, issues):
    matches("project = DEV OR project = SUP AND issuetype = Bug",
            lambda f: f["project"]["key"] == "DEV" or (f["project"]["key"] == "SUP" and f["issuetype"]["name"] == "Bug"))
    matches("NOT (project = DEV OR issuetype = Bug)",
            lambda f: f["project"]["key"] != "DEV" and f["issuetype"]["name"] != "Bug")
    keys = search("project = DEV ORDER BY created DESC, key ASC")
    assert [issues[k]["created"] for k in keys] == sorted((issues[k]["created"] for k in keys), reverse=True)
    numbers = [int(k[4:]) for k in search("project = DEV ORDER BY key")]
    assert numbers == sorted(numbers)
