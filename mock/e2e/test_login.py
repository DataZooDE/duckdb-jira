"""jira_login and its renewals through stock DuckDB CLIs: what needs two processes, a kill, a signal or a port (login.md, 5T-2).

Needs CLI and EXT in the environment; `make test_e2e` sets them. No browser is opened: scripts/test_browser.sh follows the
mock's redirect.
"""

from __future__ import annotations

import base64
import io
import json
import os
import queue
import re
import signal
import socket
import subprocess
import threading
import time
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

import pytest

from test_sync import Server, wait_for

BROWSER = Path(__file__).resolve().parents[2] / "scripts" / "test_browser.sh"
TOKEN, APP_SECRET = "/oauth/token", "mock-app-secret"
ATTACH = "ATTACH '' AS j (TYPE jira, SECRET me);\n"
COUNT = "SELECT count(*) || ' ' || md5(string_agg(i::VARCHAR, ',' ORDER BY id)) FROM j.issues i"
TOKEN_LIFE = 3700  # seconds: the mock's tokens last 3600


class LoginServer(Server):
    """The mock, with a look at its requests before and its answers after they are carried out."""

    def __init__(self) -> None:
        super().__init__()
        self.ahead = 0
        self.before = lambda path, body: None
        self.after = lambda path, body: None
        self.secret: set[str] = {APP_SECRET}  # all that nobody may ever see
        self.app, self.httpd.app = self.httpd.app, self._serve

    def _serve(self, environ, start_response):
        path = environ["PATH_INFO"]
        asked = environ["wsgi.input"].read()
        environ["wsgi.input"] = io.BytesIO(asked)
        if path.startswith("/__mock"):
            return self.app(environ, start_response)
        if path == "/authorize":
            self.secret |= set(parse_qs(environ["QUERY_STRING"])["state"])
        self.before(path, asked)

        def start(status, headers, *more):
            target = dict(headers).get("Location")
            if target:
                self.secret |= set(parse_qs(urlsplit(target).query).get("code", []))
            return start_response(status, headers, *more)

        answer = list(self.app(environ, start))
        if path == TOKEN and environ["REQUEST_METHOD"] == "POST":
            tokens = json.loads(b"".join(answer))
            self.secret |= {tokens[n] for n in ("access_token", "refresh_token") if n in tokens}
        self.after(path, asked)
        return answer

    def configure(self, **settings) -> None:
        self.control.post("/__mock/config", json=settings).raise_for_status()

    def later(self, seconds: int) -> None:
        """The site's clock goes ahead. The computers here do not notice, so they find out by a 401."""
        self.ahead += seconds
        self.configure(clock_offset=self.ahead)

    def token_requests(self) -> list[dict]:
        return [r for r in self.requests() if r["path"] == TOKEN]


@pytest.fixture
def server():
    s = LoginServer()
    yield s
    s.close()


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Computer:
    """Processes that share a folder of stored secrets, and nothing else of this machine."""

    def __init__(self, url: str, home: Path, browser: Path = BROWSER) -> None:
        self.home, self.secrets, self.port = home, home / "secrets", free_port()
        self.secret = (f"CREATE PERSISTENT SECRET me (TYPE jira, PROVIDER oauth_authorization_code, SITE '{url}',\n"
                       f"  CLIENT_ID 'mock-app', CLIENT_SECRET '{APP_SECRET}', REDIRECT_URI 'http://localhost:{self.port}/',\n"
                       "  OAUTH_SCOPE 'read:jira-work read:jira-user write:jira-work');\n")
        self.start_of_all = (f"LOAD '{os.environ['EXT']}';\nSET jira_allow_insecure_loopback = true;\n"
                             f"SET secret_directory = '{self.secrets}';\n"
                             f"SET GLOBAL jira_login_browser_command = '{browser}';\n")
        self.said = ""  # by all processes

    def process(self, *more: str, **pipes) -> subprocess.Popen:
        env = {"PATH": os.environ["PATH"], "HOME": str(self.home), "TZ": "UTC", "DATAZOO_DISABLE_TELEMETRY": "1",
               "DATAZOO_NO_BANNER": "1", "DUCKDB_AGENT_MODE": "0"}
        return subprocess.Popen([os.environ["CLI"], "-init", os.devnull, "-unsigned", "-noheader", "-list", *more],
                                stdout=subprocess.PIPE, text=True, env=env, cwd=self.home, **pipes)

    def start(self, sql: str) -> subprocess.Popen:
        return self.process("-bail", "-c", self.start_of_all + sql, stderr=subprocess.PIPE)

    def run(self, sql: str) -> tuple[int, str, str]:
        p = self.start(sql)
        try:
            out, err = p.communicate(timeout=60)
        finally:
            p.kill()
        self.said += out + err
        return p.returncode, out, err

    def ok(self, sql: str) -> str:
        """The last line."""
        rc, out, err = self.run(sql)
        assert rc == 0, err
        return out.strip().split("\n")[-1]

    def error(self, sql: str) -> str:
        rc, _, err = self.run(sql)
        assert rc != 0
        return err.strip()

    def sign_in(self) -> None:
        assert self.ok(self.secret + "SELECT user_name || ' ' || stored_in FROM jira_login('me');") == "Mara Lindqvist local_file"


@pytest.fixture
def computer(server, tmp_path):
    return Computer(server.url, tmp_path)


class Session:
    """One process that is given statement after statement."""

    def __init__(self, computer: Computer) -> None:
        self.p = computer.process("-batch", stdin=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.lines: queue.Queue[str | None] = queue.Queue()
        threading.Thread(target=self._read, daemon=True).start()
        self.send(computer.start_of_all)
        assert "Error" not in self.answer()

    def _read(self) -> None:
        for line in self.p.stdout:
            self.lines.put(line)
        self.lines.put(None)

    def send(self, sql: str) -> None:
        self.p.stdin.write(sql + "\n.print =end\n")
        self.p.stdin.flush()

    def answer(self) -> str:
        out = ""
        while (line := self.lines.get(timeout=120)) != "=end\n":
            assert line is not None, f"the process ended: {out}"
            out += line
        return out.strip()

    def close(self) -> None:
        self.p.kill()
        self.p.wait()


# ---------------------------------------------------------------- one login, several processes, one after another
def test_a_second_process_needs_neither_a_login_nor_a_token_request(server, computer):
    computer.sign_in()
    server.forget_requests()
    first = computer.ok(ATTACH + COUNT + ";")
    assert not first.startswith("0 ")
    assert not [r for r in server.requests() if r["path"] in (TOKEN, "/authorize")]

    server.later(TOKEN_LIFE)
    assert computer.ok(ATTACH + COUNT + ";") == first
    assert [r["grant"] for r in server.token_requests()] == ["refresh_token"]
    # what that process got is there for the next one
    server.forget_requests()
    assert computer.ok(ATTACH + COUNT + ";") == first
    assert not server.token_requests()


def test_another_process_signed_in_again(server, computer):
    computer.sign_in()
    session = Session(computer)
    try:
        session.send("SELECT ok FROM jira_ping('me');\n" + ATTACH)
        assert session.answer() == "true"
        assert computer.ok("SELECT user_name FROM jira_login('me');") == "Mara Lindqvist"
        for sql, then in (("SELECT ok FROM jira_ping('me');", "true"), ("SELECT count(*) > 0 FROM j.issues;", "true")):
            server.later(TOKEN_LIFE)
            session.send(sql)  # its own token was good until now
            assert session.answer() == ("IO Error: jira: secret 'me' was signed in again while this statement ran. "
                                        "Run the statement again")
            session.send(sql)
            assert session.answer() == then
            computer.ok("CALL jira_login('me');")
    finally:
        session.close()


# ---------------------------------------------------------------- a kill in the worst moment
@pytest.mark.parametrize("ends_access", [False, True], ids=["old_token_lives_on", "refresh_ends_access"])
def test_killed_when_the_new_token_was_made(server, computer, ends_access):
    computer.sign_in()
    expected = computer.ok(ATTACH + COUNT + ";")
    server.configure(oauth={"refresh_ends_access": ends_access})
    server.later(TOKEN_LIFE)
    server.forget_requests()
    victims: queue.Queue[subprocess.Popen] = queue.Queue()

    def kill(path: str, _: bytes) -> None:
        if path == TOKEN:  # the refresh token is used, and nobody will ever read the new one
            p = victims.get(timeout=30)
            p.kill()
            p.wait()

    server.after = kill
    p = computer.start(ATTACH + COUNT + ";")
    victims.put(p)
    p.communicate(timeout=60)
    assert p.returncode == -signal.SIGKILL
    server.after = lambda path, body: None
    assert len(server.token_requests()) == 1

    # within the ten minutes a used refresh token still works
    assert computer.ok(ATTACH + COUNT + ";") == expected
    assert [r["reused"] for r in server.token_requests()] == [False, True]
    server.forget_requests()
    assert computer.ok(ATTACH + COUNT + ";") == expected
    assert not server.token_requests()


def test_killed_and_not_used_again_within_ten_minutes(server, computer):
    computer.sign_in()
    server.later(TOKEN_LIFE)
    # what the killed process did, as the file knows nothing of it
    victims: queue.Queue[subprocess.Popen] = queue.Queue()
    server.after = lambda path, _: victims.get(timeout=30).kill() if path == TOKEN else None
    p = computer.start(ATTACH)
    victims.put(p)
    p.communicate(timeout=60)
    assert p.returncode == -signal.SIGKILL
    server.after = lambda path, body: None
    server.later(601)
    assert computer.error(ATTACH).endswith(
        "jira: the login of secret 'me' has expired or was revoked (invalid_grant: Unknown or invalid refresh token). "
        "Sign in again: CALL jira_login('me')")
    assert computer.ok("SELECT user_name FROM jira_login('me');") == "Mara Lindqvist"
    assert computer.ok(ATTACH + COUNT + ";")


# ---------------------------------------------------------------- a login that cannot be stored
def test_nothing_is_renewed_that_cannot_be_stored(server, computer):
    computer.sign_in()
    server.later(TOKEN_LIFE)
    server.forget_requests()
    computer.secrets.chmod(0o500)
    try:
        if os.access(computer.secrets, os.W_OK):
            pytest.skip("the rights of a folder stop nobody here")
        for sql in (ATTACH, "SELECT ok FROM jira_ping('me');"):
            assert re.search(r"jira: the access token of secret 'me' has ended, and a new one could not be stored: .+\. "
                             r"Nothing was renewed, so the login is still good\. Correct it and run the statement again$",
                             computer.error(sql), re.S)
        assert not server.token_requests()
    finally:
        computer.secrets.chmod(0o700)
    assert computer.ok("SELECT ok FROM jira_ping('me');") == "true"


# ---------------------------------------------------------------- the port
def listening(port: int) -> bool:
    """Without a connection, which would keep the port busy for a while."""
    line = re.compile(rf"^\s*\d+: [0-9A-F]+:{port:04X} \S+ 0A ", re.M)
    return any(line.search(Path(f"/proc/net/{table}").read_text()) for table in ("tcp", "tcp6"))


def test_ctrl_c_while_waiting_for_the_browser_frees_the_port(server, tmp_path):
    silent = tmp_path / "silent"
    silent.symlink_to(BROWSER)  # under this name it does nothing
    computer = Computer(server.url, tmp_path, silent)
    p = computer.start(computer.secret + "CALL jira_login('me');")
    try:
        wait_for(lambda: listening(computer.port))
        assert p.poll() is None
        t0 = time.monotonic()
        p.send_signal(signal.SIGINT)
        p.communicate(timeout=40)
        assert time.monotonic() - t0 < 30  # not the 300 s that it waits for a browser
    finally:
        p.kill()
    assert p.returncode != 0
    assert not listening(computer.port)
    # the next one has the port, and nothing is left of the first
    again = Computer(server.url, tmp_path)
    again.port = computer.port
    assert again.ok("SELECT user_name FROM jira_login('me');") == "Mara Lindqvist"


@pytest.mark.parametrize("family,address", [(socket.AF_INET, "127.0.0.1"), (socket.AF_INET6, "::1")], ids=["ipv4", "ipv6"])
def test_a_port_in_use_on_either_address(server, computer, family, address):
    with socket.socket(family) as other:
        other.bind((address, computer.port))
        other.listen()
        assert computer.error(computer.secret + "CALL jira_login('me');").endswith(
            f"jira_login: cannot listen on http://localhost:{computer.port}/: the port is in use. End the program that uses it, "
            "or give your app another callback URL and set it as REDIRECT_URI")
    assert not server.requests()  # nobody was sent to a page whose answer another program would get
    assert computer.ok("SELECT user_name FROM jira_login('me');") == "Mara Lindqvist"


# ---------------------------------------------------------------- secrets
def test_no_secret_in_any_output_or_log(server, computer):
    log = "CALL enable_logging(level := 'trace', storage := 'stdout');\n"
    computer.ok(computer.secret)  # its text holds the client secret, so it is not logged here
    computer.ok(log + "SELECT * FROM jira_login('me');")
    everything = (log + "SELECT * FROM duckdb_secrets();\n" + ATTACH + COUNT + ";\nSELECT * FROM jira_ping('me');\n"
                  "SELECT * FROM jira_request('j', 'GET', '/rest/api/3/myself');\n"
                  f"ATTACH '{computer.home}/lake.duckdb' AS lake;\n"
                  "SELECT * FROM jira_sync('j', 'issues', target := 'lake.main.issues');\n"
                  "SELECT * FROM lake._jira.sync_state;\nSELECT * FROM lake._jira.sync_runs;\n")
    computer.ok(everything)
    server.later(TOKEN_LIFE)
    computer.ok(everything)
    assert "refresh_token=redacted" in computer.said
    # errors, of the site and of the login
    server.faults({"path": "/rest/api/3/myself", "status": 500, "message": "Internal", "times": 100})
    computer.error(log + "SET jira_max_retries = 0;\n" + ATTACH)
    server.later(TOKEN_LIFE)
    server.faults({"path": TOKEN, "status": 503, "times": 100})
    computer.error(log + "SET jira_max_retries = 0;\n" + ATTACH)
    server.faults()
    server.control.post("/__mock/oauth/revoke", json={"as": "admin@example.com"}).raise_for_status()
    computer.error(log + ATTACH)
    assert "/rest/api/3/myself" in computer.said and TOKEN in computer.said  # the log is there

    lake = (computer.home / "lake.duckdb").read_bytes()
    assert len(server.secret) >= 1 + 2 + 4  # the app's; code and state; two pairs of tokens
    for secret in server.secret:
        for form in (secret, base64.b64encode(secret.encode()).decode().rstrip("=")):
            assert form not in computer.said, secret[:14]
            assert form.encode() not in lake, secret[:14]
