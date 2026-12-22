"""Serve the mock over real HTTP on a free loopback port, as the extension sees it."""

import socket
import threading

import httpx
import pytest

ADMIN = ("admin@example.com", "mock-token")
AGENT = ("agent@example.com", "agent-token")  # may not see project HR and the restricted issue
API = "/rest/api/3"


@pytest.fixture(scope="session")
def base_url():
    from mock_jira.app import create_app
    from mock_jira.server import serve

    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    server = serve(create_app(), "127.0.0.1", port)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    yield f"http://127.0.0.1:{port}"
    server.shutdown()


@pytest.fixture
def client(base_url):
    with httpx.Client(base_url=base_url, auth=ADMIN, timeout=30.0) as c:
        yield c


@pytest.fixture
def agent(base_url):
    with httpx.Client(base_url=base_url, auth=AGENT, timeout=30.0) as c:
        yield c


@pytest.fixture
def mock(base_url):
    """The control endpoints."""
    with httpx.Client(base_url=base_url + "/__mock", timeout=30.0) as c:
        yield c


@pytest.fixture(autouse=True)
def _reset(request):
    if "base_url" in request.fixturenames:
        url = request.getfixturevalue("base_url")
        httpx.post(f"{url}/__mock/reset", timeout=30.0).raise_for_status()


@pytest.fixture
def search(client):
    """search(jql, fields=...) -> the keys of all pages; asserts success."""
    def run(jql, by=client, **more):
        keys, token = [], None
        while True:
            r = by.post(f"{API}/search/jql", json={"jql": jql, "fields": ["summary"], **more,
                                                   **({"nextPageToken": token} if token else {})})
            assert r.status_code == 200, f"{jql}: {r.status_code} {r.text}"
            keys += [i["key"] for i in r.json()["issues"]]
            token = r.json().get("nextPageToken")
            if not token:
                return keys
    return run
