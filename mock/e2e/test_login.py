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
from typing import Callable, NamedTuple
from urllib.parse import parse_qs, urlsplit

import pytest

from test_sync import Server, wait_for

BROWSER = Path(__file__).resolve().parents[2] / "scripts" / "test_browser.sh"
TOKEN, APP_SECRET = "/oauth/token", "mock-app-secret"
ATTACH = "ATTACH '' AS j (TYPE jira, SECRET me);\n"
COUNT = "SELECT count(*) || ' ' || md5(string_agg(i::VARCHAR, ',' ORDER BY id)) FROM j.issues i"
TOKEN_LIFE = 3700  # seconds: the mock's tokens last 3600


class Asked(NamedTuple):
    method: str
    path: str
    body: bytes
    status: int = 0  # of the answer, for `after`


class LoginServer(Server):
    """The mock, with a look at its requests before and its answers after they are carried out."""

    def __init__(self) -> None:
        super().__init__()
        self.ahead = 0
        self.unwatched()
        self.callbacks: list[str] = []
        self.secret: set[str] = {APP_SECRET}  # all that nobody may ever see
        self.app, self.httpd.app = self.httpd.app, self._serve

    def unwatched(self) -> None:
        self.before: Callable[[Asked], None] = lambda asked: None
        self.after: Callable[[Asked], None] = lambda asked: None

    def _serve(self, environ, start_response):
        path = environ["PATH_INFO"]
        asked = Asked(environ["REQUEST_METHOD"], path, environ["wsgi.input"].read())
        environ["wsgi.input"] = io.BytesIO(asked.body)
        if path.startswith("/__mock"):
            return self.app(environ, start_response)
        if path == "/authorize":
            self.secret |= set(parse_qs(environ["QUERY_STRING"])["state"])
        self.before(asked)

        def start(status, headers, *more):
            nonlocal asked
            asked = asked._replace(status=int(status.split()[0]))
            target = dict(headers).get("Location")
            if target:
                self.secret |= set(parse_qs(urlsplit(target).query).get("code", []))
            return start_response(status, headers, *more)

        answer = list(self.app(environ, start))
        if path == TOKEN and asked.method == "POST":
            tokens = json.loads(b"".join(answer))
            self.secret |= {tokens[n] for n in ("access_token", "refresh_token") if n in tokens}
        self.after(asked)
        return answer

    def configure(self, **settings) -> None:
        self.control.post("/__mock/config", json=settings).raise_for_status()

    def register(self, port: int) -> str:
        """One more callback URL of the app."""
        self.callbacks.append(f"http://localhost:{port}/")
        self.configure(oauth={"callback_urls": self.callbacks})
        return self.callbacks[-1]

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

    def __init__(self, server: LoginServer, home: Path, browser: Path = BROWSER) -> None:
        self.home, self.secrets, self.port = home, home / "secrets", free_port()
        self.secret = (f"CREATE PERSISTENT SECRET me (TYPE jira, PROVIDER oauth_authorization_code, SITE '{server.url}',\n"
                       f"  CLIENT_ID 'mock-app', CLIENT_SECRET '{APP_SECRET}', REDIRECT_URI '{server.register(self.port)}',\n"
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
    return Computer(server, tmp_path)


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


# ---------------------------------------------------------------- two at once
class RenewalLock:
    """What Linux knows of the lock beside the secret (login.md, 6)."""

    def __init__(self, computer: Computer) -> None:
        self.path = computer.secrets / "me.duckdb_secret.lock"

    def holder(self) -> int | None:
        """The process that has it."""
        try:
            inode = str(self.path.stat().st_ino)
        except FileNotFoundError:
            return None
        for line in Path("/proc/locks").read_text().splitlines():
            words = line.split()
            if words[1] == "FLOCK" and words[5].split(":")[2] == inode:
                return int(words[4])
        return None

    def wanted_by(self, pid: int) -> bool:
        """It has the file open: it holds the lock or waits for it."""
        try:
            return any(os.path.realpath(fd) == str(self.path) for fd in Path(f"/proc/{pid}/fd").iterdir())
        except OSError:  # one was closed meanwhile
            return False


class Meeting:
    """In each round the site's clock moves when both processes are in the middle of their work: then both need a new token.

    `work`: which piece of work a request belongs to, one for each process, or None. held: the first request for a token gets
    its answer only when the other process waits for the lock; or asks for a token as well, which must not be.
    """

    def __init__(self, server: LoginServer, lock: RenewalLock, sessions: list[Session], held: bool,
                 work: Callable[[Asked], str | None]) -> None:
        self.server, self.held, self.work = server, held, work
        self.lock, self.pids = lock, [s.p.pid for s in sessions]
        self.changed = threading.Condition()
        self.begin()
        server.before = self.arrives

    def begin(self) -> None:
        with self.changed:
            self.working: set[str] = set()
            self.renewing = 0
            self.moved = self.waited = False
        self.server.forget_requests()

    def one_waits(self) -> bool:
        return self.lock.holder() in self.pids and all(self.lock.wanted_by(pid) for pid in self.pids)

    def arrives(self, asked: Asked) -> None:
        if asked.path == TOKEN:
            with self.changed:
                self.renewing += 1
            if self.held:
                wait_for(lambda: self.renewing > 1 or self.one_waits())
                self.waited = self.renewing == 1
        elif work := self.work(asked):
            with self.changed:
                self.working.add(work)
                self.changed.notify_all()
                self.changed.wait_for(lambda: len(self.working) == 2, timeout=30)
                if not self.moved:
                    self.moved = True
                    self.server.later(TOKEN_LIFE)

    def check(self, what: str) -> None:
        """They met, and only one of them has renewed."""
        assert self.moved and len(self.working) == 2, what
        assert [r["grant"] for r in self.server.token_requests()] == ["refresh_token"], what
        assert self.waited or not self.held, what


def project_searched(asked: Asked) -> str | None:
    found = re.search(rb"project IN \((\d+)\)", asked.body) if asked.path.endswith("/search/jql") else None
    return found[1].decode() if found else None


def issue_changed(asked: Asked) -> str | None:
    return asked.path if asked.method == "PUT" else None


ENDS_ACCESS = pytest.mark.parametrize("ends_access", [False, True], ids=["old_token_lives_on", "refresh_ends_access"])
HELD = pytest.mark.parametrize("held", [False, True], ids=["as_it_comes", "held"])
PROJECTS = ("DEV", "SUP")


@pytest.fixture
def two(server, computer):
    """Two processes with the same login, each with a project of its own as j."""
    computer.sign_in()
    server.configure(max_id_page=7)
    sessions = [Session(computer), Session(computer)]
    for session, project in zip(sessions, PROJECTS):
        session.send(f"ATTACH '' AS j (TYPE jira, SECRET me, READ_ONLY false, PROJECTS ['{project}']);")
        assert session.answer() == ""
    yield sessions
    for session in sessions:
        session.close()


def each_answers(sessions: list[Session], sql: list[str]) -> list[str]:
    for session, text in zip(sessions, sql):
        session.send(text)
    return [session.answer() for session in sessions]


def the_next_one_is_fine(server: LoginServer, computer: Computer) -> None:
    server.unwatched()
    server.later(TOKEN_LIFE)
    assert not computer.ok(ATTACH + COUNT + ";").startswith("0 ")


@ENDS_ACCESS
@HELD
def test_two_processes_meet_at_each_renewal(server, computer, two, held, ends_access):
    server.configure(oauth={"refresh_ends_access": ends_access})
    expected = each_answers(two, [COUNT + ";"] * 2)
    assert all(re.fullmatch(r"[1-9]\d* [0-9a-f]{32}", e) for e in expected) and expected[0] != expected[1]
    meeting = Meeting(server, RenewalLock(computer), two, held, project_searched)
    for number in range(20):
        meeting.begin()
        assert each_answers(two, [COUNT + ";"] * 2) == expected, f"round {number}"
        meeting.check(f"round {number}")
    the_next_one_is_fine(server, computer)


@ENDS_ACCESS
@HELD
def test_two_commits_meet_at_each_renewal(server, computer, two, held, ends_access):
    server.configure(oauth={"refresh_ends_access": ends_access})
    keys = each_answers(two, ["SELECT string_agg(key, ' ') FROM (SELECT key FROM j.issues WHERE status.category <> 'done' "
                              "ORDER BY id LIMIT 3);"] * 2)
    assert all(len(k.split()) == 3 for k in keys)
    meeting = Meeting(server, RenewalLock(computer), two, held, issue_changed)
    # each process stands for one piece of work, whichever of its issues comes first
    meeting.work = lambda asked: issue_changed(asked) and project_of[asked.path.rsplit("/", 1)[1]]
    ids = each_answers(two, [f"SELECT string_agg(id, ' ') FROM j.issues WHERE key IN {tuple(k.split())};" for k in keys])
    project_of = {name: project for project, k, i in zip(PROJECTS, keys, ids) for name in (k + " " + i).split()}
    for number in range(10):
        meeting.begin()
        change = [f"BEGIN; UPDATE j.issues SET summary = 'Round {number}' WHERE key IN {tuple(k.split())}; COMMIT;" for k in keys]
        assert each_answers(two, change) == ["", ""], f"round {number}"
        meeting.check(f"round {number}")
        done = [r for r in server.requests() if r["method"] == "PUT" and r["status"] < 300]
        assert len(done) == 6, f"round {number}"
        assert each_answers(two, ["SELECT string_agg(status, ' ') FROM jira_last_commit();"] * 2) == ["applied applied applied"] * 2
        assert each_answers(two, [f"SELECT count(*) FROM j.issues WHERE summary = 'Round {number}';"] * 2) == ["3", "3"]
    the_next_one_is_fine(server, computer)


@ENDS_ACCESS
@HELD
def test_two_mirror_runs_meet_at_each_renewal(server, computer, two, held, ends_access):
    server.configure(oauth={"refresh_ends_access": ends_access})
    each_answers(two, [f"ATTACH '{computer.home}/{project}.duckdb' AS lake;" for project in PROJECTS])
    expected = each_answers(two, ["SELECT count(*) || ' ' || count(*) FROM j.issues;"] * 2)
    meeting = Meeting(server, RenewalLock(computer), two, held, project_searched)
    for number in range(10):
        meeting.begin()
        run = f"SELECT rows_read || ' ' || inserted FROM jira_sync('j', 'issues', target := 'lake.main.issues{number}');"
        assert each_answers(two, [run] * 2) == expected, f"round {number}"
        meeting.check(f"round {number}")
    the_next_one_is_fine(server, computer)


def one_renews_and_one_waits(server: LoginServer, computer: Computer, then: Callable[[list[subprocess.Popen]], None]):
    """The first process sends its request for a token, the second one waits for the lock: `then` is called before the answer.
    Yields both, and last who held the lock at each request for a token."""
    lock = RenewalLock(computer)
    processes: list[subprocess.Popen] = []
    holders: list[int | None] = []
    all_there = threading.Event()

    def arrives(asked: Asked) -> None:
        if asked.path != TOKEN:
            return
        holders.append(lock.holder())
        if len(processes) == 1:
            processes.append(computer.start(ATTACH + COUNT + ";"))
            wait_for(lambda: lock.wanted_by(processes[1].pid))
            then(processes)
            all_there.set()

    server.before = arrives
    processes.append(computer.start(ATTACH + COUNT + ";"))
    try:
        assert all_there.wait(60)
        yield from ((p, *p.communicate(timeout=60)) for p in processes)
        yield holders
    finally:
        for p in processes:
            p.kill()


@ENDS_ACCESS
def test_killed_while_the_other_one_waits(server, computer, ends_access):
    computer.sign_in()
    expected = computer.ok(ATTACH + COUNT + ";")
    server.configure(oauth={"refresh_ends_access": ends_access})
    server.later(TOKEN_LIFE)
    server.forget_requests()

    def kill(processes: list[subprocess.Popen]) -> None:
        processes[0].kill()
        processes[0].wait()

    (first, _, _), (second, out, err), holders = one_renews_and_one_waits(server, computer, kill)
    assert first.returncode == -signal.SIGKILL
    assert (second.returncode, out.strip()) == (0, expected), err
    assert holders == [first.pid, second.pid]  # it got the lock, and did not go on without after its longest wait


def test_ctrl_c_while_the_other_one_renews(server, computer):
    computer.sign_in()
    expected = computer.ok(ATTACH + COUNT + ";")
    server.later(TOKEN_LIFE)
    server.forget_requests()

    def interrupt(processes: list[subprocess.Popen]) -> None:
        processes[1].send_signal(signal.SIGINT)
        processes[1].wait(30)  # the first one has no answer yet

    (first, out, err), (second, _, _), holders = one_renews_and_one_waits(server, computer, interrupt)
    assert (first.returncode, out.strip()) == (0, expected), err
    assert second.returncode != 0
    assert holders == [first.pid]


def test_a_login_is_renewed_where_no_lock_can_be_had(server, computer):
    computer.sign_in()
    lock = RenewalLock(computer).path
    lock.unlink(missing_ok=True)
    lock.mkdir()
    expected = computer.ok(ATTACH + COUNT + ";")
    server.later(TOKEN_LIFE)
    server.forget_requests()
    assert computer.run(ATTACH + COUNT + ";") == (0, expected + "\n", "")
    assert len(server.token_requests()) == 1


# ---------------------------------------------------------------- a kill in the worst moment
@pytest.mark.parametrize("ends_access", [False, True], ids=["old_token_lives_on", "refresh_ends_access"])
def test_killed_when_the_new_token_was_made(server, computer, ends_access):
    computer.sign_in()
    expected = computer.ok(ATTACH + COUNT + ";")
    server.configure(oauth={"refresh_ends_access": ends_access})
    server.later(TOKEN_LIFE)
    server.forget_requests()
    victims: queue.Queue[subprocess.Popen] = queue.Queue()

    def kill(asked: Asked) -> None:
        if asked.path == TOKEN:  # the refresh token is used, and nobody will ever read the new one
            p = victims.get(timeout=30)
            p.kill()
            p.wait()

    server.after = kill
    p = computer.start(ATTACH + COUNT + ";")
    victims.put(p)
    p.communicate(timeout=60)
    assert p.returncode == -signal.SIGKILL
    server.unwatched()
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
    server.after = lambda asked: victims.get(timeout=30).kill() if asked.path == TOKEN else None
    p = computer.start(ATTACH)
    victims.put(p)
    p.communicate(timeout=60)
    assert p.returncode == -signal.SIGKILL
    server.unwatched()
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
    computer = Computer(server, tmp_path, silent)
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
    again = Computer(server, tmp_path)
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
