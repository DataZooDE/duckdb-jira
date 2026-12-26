"""jira_sync through a stock DuckDB CLI: what SQL tests cannot express (a signal, a sandbox).

Needs CLI and EXT in the environment; `make test_e2e` sets them.
"""

from __future__ import annotations

import os
import signal
import socket
import subprocess
import threading
import time

import httpx
import pytest

SEARCH = "/rest/api/3/search/jql"
FETCH = "/rest/api/3/issue/bulkfetch"
CALL = "CALL jira_sync('j', 'issues', target := 'lake.main.issues'{});"
MIRROR = "SELECT count(*) || ' ' || md5(string_agg(i::VARCHAR, ',' ORDER BY id)) FROM lake.main.issues i;"
CLAIMS = "SELECT count(*) FROM lake._jira.sync_state WHERE running_since IS NOT NULL;"


class Server:
    def __init__(self) -> None:
        from mock_jira.app import create_app
        from mock_jira.server import serve

        with socket.socket() as free:
            free.bind(("127.0.0.1", 0))
            port = free.getsockname()[1]
        self.url = f"http://127.0.0.1:{port}"
        self.httpd = serve(create_app(), "127.0.0.1", port)
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()
        self.control = httpx.Client(base_url=self.url, trust_env=False, timeout=30)

    def requests(self) -> list[dict]:
        return self.control.get("/__mock/requests").json()

    def forget_requests(self) -> None:
        self.control.delete("/__mock/requests")

    def faults(self, *faults: dict) -> None:
        self.control.post("/__mock/faults", json=list(faults)).raise_for_status()

    def close(self) -> None:
        self.control.close()
        self.httpd.shutdown()


@pytest.fixture
def server():
    s = Server()
    yield s
    s.close()


class Cli:
    """One process per call, with a HOME of its own."""

    def __init__(self, url: str, home) -> None:
        self.url, self.home = url, str(home)
        self.lake = str(home / "lake.duckdb")

    def start(self, sql: str) -> subprocess.Popen:
        session = (f"LOAD '{os.environ['EXT']}';\nSET jira_allow_insecure_loopback = true;\n"
                   f"CREATE SECRET j (TYPE jira, SITE '{self.url}', EMAIL 'admin@example.com', API_TOKEN 'mock-token');\n"
                   f"ATTACH '{self.lake}' AS lake;\n{sql}\n")
        env = {"PATH": os.environ["PATH"], "HOME": self.home, "TZ": "UTC", "DATAZOO_DISABLE_TELEMETRY": "1",
               "DATAZOO_NO_BANNER": "1"}
        return subprocess.Popen([os.environ["CLI"], "-init", os.devnull, "-unsigned", "-noheader", "-list", "-bail", "-c",
                                 session], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env,
                                cwd=self.home)

    def run(self, sql: str) -> tuple[int, str, str]:
        p = self.start(sql)
        try:
            out, err = p.communicate(timeout=60)
        finally:
            p.kill()
        return p.returncode, out, err

    def ok(self, sql: str) -> str:
        """The last line: the row of the last statement. CREATE SECRET prints one too."""
        rc, out, err = self.run(sql)
        assert rc == 0, err
        return out.strip().split("\n")[-1]


@pytest.fixture
def cli(server, tmp_path):
    return Cli(server.url, tmp_path)


def wait_for(condition, seconds: float = 20.0) -> None:
    end = time.monotonic() + seconds
    while not condition():
        assert time.monotonic() < end, "timed out"
        time.sleep(0.05)


ATTACH = "ATTACH '' AS j (TYPE jira, SECRET j);\n"

#: what a load can hang in: a pause that the site asks for, and an answer that does not come
STUCK = {"pause": {"path": FETCH, "status": 429, "headers": {"Retry-After": "30"}, "times": 1000},
         "stalled": {"path": FETCH, "delay_ms": 20000, "times": 1000}}


def interrupt_in_the_load(server, cli, call: str, fault: dict) -> None:
    where = fault["path"]
    server.faults(fault)
    server.forget_requests()
    p = cli.start(ATTACH + call)
    try:
        wait_for(lambda: any(r["path"] == where for r in server.requests()))
        time.sleep(0.3)  # until it waits
        assert p.poll() is None
        t0 = time.monotonic()
        p.send_signal(signal.SIGINT)
        p.communicate(timeout=40)
        took = time.monotonic() - t0
    finally:
        p.kill()
    server.faults()
    assert took < 3.0
    assert p.returncode != 0


@pytest.mark.parametrize("fault", STUCK)
def test_ctrl_c_in_a_load_leaves_the_mirror_as_it_was_and_the_claim_free(server, cli, fault):
    cli.ok(ATTACH + CALL.format(""))
    before = cli.ok(MIRROR)
    interrupt_in_the_load(server, cli, CALL.format(", full := true"), STUCK[fault])
    assert cli.ok(MIRROR) == before
    assert cli.ok(CLAIMS) == "0"
    assert cli.ok("SELECT committed FROM lake._jira.sync_runs ORDER BY started DESC LIMIT 1;") == "false"
    assert cli.ok(ATTACH + "SELECT mode FROM jira_sync('j', 'issues', target := 'lake.main.issues');") == "incremental"


#: where the rows of the other tables come from
ROWS_OF = {"comments": FETCH, "changelog": "/rest/api/3/changelog/bulkfetch", "links": FETCH}


@pytest.mark.parametrize("table", ROWS_OF)
def test_ctrl_c_while_the_rows_of_another_table_are_read(server, cli, table):
    call = f"CALL jira_sync('j', '{table}', target := 'lake.main.t'{{}});"
    mirror = "SELECT count(*) || ' ' || md5(string_agg(t::VARCHAR, ',' ORDER BY t::VARCHAR)) FROM lake.main.t;"
    cli.ok(ATTACH + call.format(""))
    before = cli.ok(mirror)
    assert not before.startswith("0 ")
    interrupt_in_the_load(server, cli, call.format(", full := true"),
                          {"path": ROWS_OF[table], "status": 429, "headers": {"Retry-After": "30"}, "times": 1000})
    assert cli.ok(mirror) == before
    assert cli.ok(CLAIMS) == "0"
    assert cli.ok(ATTACH + f"SELECT mode FROM jira_sync('j', '{table}', target := 'lake.main.t');") == "incremental"


def test_ctrl_c_in_the_first_load_makes_no_target_and_leaves_the_claim_free(server, cli):
    interrupt_in_the_load(server, cli, CALL.format(""), STUCK["pause"])
    assert cli.ok("SELECT count(*) FROM duckdb_tables() WHERE database_name = 'lake' AND table_name = 'issues';") == "0"
    assert cli.ok(CLAIMS) == "0"
    assert cli.ok(ATTACH + "SELECT mode FROM jira_sync('j', 'issues', target := 'lake.main.issues');") == "full"


def test_external_access_off_means_no_request_and_no_schema(server, cli):
    cli.ok(ATTACH)
    of_attach = len(server.requests())
    assert of_attach > 0
    server.forget_requests()
    rc, _, err = cli.run(ATTACH + "SET enable_external_access = false;\n" + CALL.format(""))
    assert rc != 0 and "enable_external_access is false" in err, err
    assert len(server.requests()) == of_attach
    jira = "SELECT count(*) FROM duckdb_schemas() WHERE database_name = 'lake' AND schema_name = '_jira';"
    assert cli.ok(jira) == "0"
    # or neither of the two would say anything
    server.forget_requests()
    cli.ok(ATTACH + CALL.format(""))
    assert len(server.requests()) > of_attach
    assert cli.ok(jira) == "1"
