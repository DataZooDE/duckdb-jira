"""Comments, worklogs and changelogs, in the development project too and more of them than an issue brings."""

import pytest

from conftest import API


def dev_issues(client, *fields):
    r = client.post(f"{API}/search/jql", json={"jql": "project = DEV ORDER BY created ASC, key ASC", "maxResults": 100,
                                              "fields": list(fields)})
    return r.json()["issues"]


def test_the_development_project_has_comments_and_worklogs(client):
    """So that a story over one project does not compare empty tables."""
    issues = dev_issues(client, "comment", "worklog")
    first = issues[:20]
    assert sum(i["fields"]["comment"]["total"] for i in first) >= 5
    assert sum(i["fields"]["worklog"]["total"] for i in first) >= 3
    ids = [c["id"] for i in issues for c in i["fields"]["comment"]["comments"]]
    assert len(ids) == len(set(ids))
