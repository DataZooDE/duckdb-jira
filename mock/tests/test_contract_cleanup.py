"""The contract suite leaves nothing behind on a real site, and stops at once if it cannot clean up."""

import pytest

from conftest import ADMIN, AGENT, API
from jira_site import CannotCleanUp, Site


def test_a_user_who_may_not_delete_leaves_one_issue(base_url, search):
    site = Site(base_url, *AGENT, "SUP")
    with pytest.raises(CannotCleanUp, match="HTTP 403"):
        site.prove_delete()
    assert len(search("labels = duckdb-jira-test")) == 1


def test_cleanup_finds_an_issue_whose_answer_was_lost(base_url, mock, search):
    site = Site(base_url, *ADMIN, "SUP")
    site.prove_delete()
    site.create("known")
    mock.post("/faults", json=[{"path": f"{API}/issue", "method": "POST", "drop": "after"}])
    with pytest.raises(Exception, match="(?i)peer|closed|incomplete"):
        site.create("lost")
    assert len(search("labels = duckdb-jira-test")) == 2
    assert site.cleanup() == 0
    assert search("labels = duckdb-jira-test") == []


def test_a_failing_search_does_not_stop_the_cleanup(base_url, mock, search):
    site = Site(base_url, *ADMIN, "SUP")
    site.create("known")
    mock.post("/faults", json=[{"path": f"{API}/search/jql", "status": 503}])
    with pytest.raises(AssertionError, match="HTTP 503"):
        site.cleanup()
    assert search("labels = duckdb-jira-test") == []


def test_a_refused_request_prints_the_status_and_nothing_of_the_answer(base_url, mock):
    """A real site's error texts and the project key can be site content: a failure shows neither."""
    site = Site(base_url, *ADMIN, "SUP")
    issue = site.create("known")
    refused = [(f"{API}/issue", "POST", lambda: site.create("refused")),
               (f"{API}/issue/{issue['id']}", "PUT", lambda: site.edit(issue["id"], summary="x")),
               (f"{API}/search/jql", "POST", lambda: site.ids('labels = "private"'))]
    for path, method, request in refused:
        mock.post("/faults", json=[{"path": path, "method": method, "status": 403, "message": "words of the site"}])
        with pytest.raises(AssertionError) as failure:
            request()
        said = str(failure.value)
        assert "HTTP 403" in said and "words of the site" not in said and "private" not in said
    assert site.cleanup() == 0
