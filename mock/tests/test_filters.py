"""What the JQL of a pushed filter needs: status categories, open sprints, the lists of names, hidden projects, and a
user whose language is not English."""

import pytest

from conftest import API

LOOSE = {"X-Mock-Strict": "false"}


def parse(client, *queries):
    r = client.post(f"{API}/jql/parse", json={"queries": list(queries)}, params={"validation": "strict"})
    assert r.status_code == 200, r.text
    return [q.get("errors", []) for q in r.json()["queries"]]


@pytest.fixture
def issues(client):
    r = client.post(f"{API}/search/jql", json={"jql": "project IS NOT EMPTY", "maxResults": 100, "fields": ["*all"]})
    return {i["key"]: i["fields"] for i in r.json()["issues"]}


@pytest.fixture
def matches(search, issues):
    def check(jql, predicate):
        expected = {k for k, f in issues.items() if predicate(f)}
        assert set(search(jql)) == expected, jql
        assert expected, f"{jql}: the seed has no example"
    return check


def category(f):
    return f["status"]["statusCategory"]["key"]


@pytest.mark.assumption("J-38")  # statusCategory in JQL: Jira's documents, not measured (M-3)
def test_status_categories_by_id_key_and_name(client, matches):
    for jql in ("statusCategory = 3", "statusCategory = done", 'statusCategory = "Done"', "statusCategory IN (3)",
                "statusCategory NOT IN (1, 2, 4)"):
        matches(jql, lambda f: category(f) == "done")
    matches("statusCategory != Done", lambda f: category(f) != "done")
    matches('statusCategory IN (2, "In Progress")', lambda f: category(f) != "done")
    matches("statusCategory != 2", lambda f: category(f) != "new")
    assert parse(client, "statusCategory IN (1, 2, 3, 4)", "statusCategory = Nope") == [
        [], ["The value 'Nope' does not exist for the field 'statusCategory'."]]
    assert "statusCategory" in [f["id"] for f in client.get(f"{API}/field").json()]


@pytest.mark.assumption("J-38")
def test_a_status_without_a_category(client, mock, search):
    mock.post("/change", json={"add_status": "Limbo", "category": "undefined", "issues": ["SUP-2"]}).raise_for_status()
    assert search("statusCategory = 1") == search('status = "Limbo"') == ["SUP-2"]
    assert "SUP-2" in search("statusCategory NOT IN (3)")
    issue = client.get(f"{API}/issue/SUP-2").json()["fields"]
    assert (issue["status"]["name"], category(issue)) == ("Limbo", "undefined")


@pytest.mark.assumption("J-39")  # openSprints() is the sprints in state active: not measured (M-16)
def test_open_sprints(client, matches):
    def states(f):
        return [s["state"] for s in f["customfield_10020"] or []]
    matches("sprint IN openSprints()", lambda f: "active" in states(f))
    matches("Sprint not in openSprints()", lambda f: states(f) and "active" not in states(f))
    matches("sprint = 1", lambda f: any(s["id"] == 1 for s in f["customfield_10020"] or []))
    assert parse(client, "sprint in openSprints()", "sprint = openSprints()") == [
        [], ["Operator '=' does not support the function 'openSprints()'."]]


@pytest.mark.assumption("J-27")
def test_jql_does_not_know_what_the_user_may_not_see(client, agent):
    queries = ["project = HR", "project = 10002", "project = Personal"]
    assert parse(client, *queries) == [[], [], []]
    assert parse(agent, *queries) == [[f"The value '{v}' does not exist for the field 'project'."]
                                      for v in ("HR", "10002", "Personal")]
    r = agent.post(f"{API}/search/jql", json={"jql": "project IN (HR, SUP)", "maxResults": 100}, headers=LOOSE)
    assert len(r.json()["issues"]) == 39  # the known one is found


@pytest.mark.assumption("J-27")
def test_the_names_of_hidden_releases_components_and_sprints_are_unknown(client, mock, agent):
    mock.post("/change", json={"add_board": "HR", "type": "scrum", "sprints": ["Secret Sprint"]}).raise_for_status()
    assert parse(client, 'sprint = "Secret Sprint"') == [[]]
    assert parse(agent, 'sprint = "Secret Sprint"') == [["The value 'Secret Sprint' does not exist for the field 'sprint'."]]


@pytest.mark.parametrize("path", ["priority", "resolution"])
def test_priorities_and_resolutions_as_pages(client, path):
    """The OpenAPI document (PageBeanPriority, PageBeanResolutionJsonBean)."""
    everything = client.get(f"{API}/{path}").json()
    r = client.get(f"{API}/{path}/search", params={"maxResults": 2}).json()
    assert (r["startAt"], r["maxResults"], r["total"], r["isLast"]) == (0, 2, len(everything), False)
    assert r["values"] == everything[:2] and r["nextPage"].endswith(f"{API}/{path}/search?startAt=2&maxResults=2")
    r = client.get(f"{API}/{path}/search", params={"maxResults": 100, "startAt": 2}).json()
    assert r["values"] == everything[2:] and r["isLast"] is True and "nextPage" not in r


@pytest.mark.assumption("J-40")  # translated names, and that JQL knows the original ones only: not measured (M-21)
def test_a_user_whose_language_is_german(client, mock, search):
    def names(path):
        r = client.get(f"{API}/{path}").json()
        return [n["name"] for n in (r["values"] if "values" in r else r)]
    english = search('status = "Done"')
    mock.post("/config", json={"locale": "de_DE"}).raise_for_status()
    assert client.get(f"{API}/myself").json()["locale"] == "de_DE"
    assert names("status") == ["Zu erledigen", "In Arbeit", "Fertig"]
    assert names("issuetype")[:2] == ["Aufgabe", "Fehler"]
    assert names("priority/search")[:2] == ["Höchste", "Hoch"] == names("priority")[:2]
    assert names("resolution/search")[:1] == ["Fertig"]
    issue = client.get(f"{API}/issue/{english[0]}").json()["fields"]
    assert (issue["status"]["name"], issue["status"]["statusCategory"]["key"]) == ("Fertig", "done")
    assert issue["status"]["statusCategory"]["name"] == "Fertig" and issue["resolution"]["name"] == "Fertig"
    assert search('status = "Done"') == english
    assert parse(client, 'status = "Fertig"') == [["The value 'Fertig' does not exist for the field 'status'."]]


@pytest.mark.assumption("J-40")
def test_a_name_that_is_one_status_s_translation_and_another_s_original(client, mock, search):
    mock.post("/config", json={"locale": "de_DE"}).raise_for_status()
    mock.post("/change", json={"add_status": "Fertig", "category": "indeterminate", "issues": ["SUP-2"]}).raise_for_status()
    statuses = client.get(f"{API}/status").json()
    both = [s["id"] for s in statuses if s["name"] == "Fertig"]
    assert len(both) == 2
    assert search('status = "Fertig"') == ["SUP-2"]  # the original name wins, although the screen shows Done the same way
    assert set(search(f"status IN ({', '.join(both)})")) > {"SUP-2"}


def test_an_unknown_locale_is_refused(mock):
    r = mock.post("/config", json={"locale": "xx"})
    assert (r.status_code, r.json()["errorMessages"]) == (400, ["the mock speaks en_US and de_DE, not 'xx'"])


@pytest.mark.assumption("J-56")  # not measured: the mock takes the reading that finds the most projects, and the fewest statuses
def test_a_name_that_is_the_id_or_key_of_another_entry(client, mock):
    mock.post("/change", json=[{"add_projects": [{"key": "ZZZ", "name": "DEV"}, {"key": "YYY", "name": "10000"}]},
                               {"move": "SUP-5", "to": "ZZZ"}, {"move": "SUP-6", "to": "YYY"},
                               {"add_status": "10012", "issues": ["SUP-3"]}]).raise_for_status()

    def projects(jql):
        found = client.post(f"{API}/search/jql", json={"jql": jql, "fields": ["project"], "maxResults": 100}).json()["issues"]
        return {i["fields"]["project"]["key"] for i in found}

    assert projects("project = DEV") == {"DEV", "ZZZ"}
    assert projects("project IN (10000)") == {"DEV", "YYY"}
    done = client.post(f"{API}/search/jql", json={"jql": "status = 10012", "fields": ["status"]}).json()["issues"]
    assert {i["fields"]["status"]["name"] for i in done} == {"10012"}
