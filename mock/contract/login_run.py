"""The extension with a real sign-in for longer than an access token lives (login.md, 12: M-14l and what M-14 left open).

    cd mock && CLI=<stock duckdb> EXT=<jira.duckdb_extension> uv run --locked python contract/proxy.py --no-seed --max-issues 20 \
        -- python contract/login_run.py

One consent in the browser, then about 75 minutes alone. It works through the contract proxy only, so it never sees a real
token, and prints numbers, yes and no.
"""

from __future__ import annotations

import argparse
import os
import queue
import re
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

import httpx

sys.path.insert(0, str(Path(__file__).resolve().parent))
from proxy import API  # noqa: E402  first: it makes mock_jira known
from guard import APP, APP_SECRET, MADE_UP  # noqa: E402
from oauth_probe import Probe  # noqa: E402

CONTEXT = "login-run"
SCOPES = ("read:jira-work read:jira-user write:jira-work read:board-scope:jira-software read:sprint:jira-software "
          "read:project:jira")


class Failed(Exception):
    pass


class Session:
    """One DuckDB process that is given statement after statement."""

    def __init__(self, home: Path, start: str) -> None:
        env = {k: v for k, v in os.environ.items() if not k.startswith("JIRA_")}  # the desktop's, for the browser
        env |= {"TZ": "UTC", "DATAZOO_DISABLE_TELEMETRY": "1", "DATAZOO_NO_BANNER": "1", "DUCKDB_AGENT_MODE": "0"}
        self.p = subprocess.Popen([os.environ["CLI"], "-init", os.devnull, "-unsigned", "-noheader", "-list", "-batch"],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                  env=env, cwd=home)
        self.lines: queue.Queue[str | None] = queue.Queue()
        threading.Thread(target=self._read, daemon=True).start()
        self.ask(start)

    def _read(self) -> None:
        for line in self.p.stdout:
            self.lines.put(line)
        self.lines.put(None)

    def send(self, sql: str) -> None:
        self.p.stdin.write(sql + "\n.print =end\n")
        self.p.stdin.flush()

    def answer(self, timeout: float = 600) -> str:
        out = ""
        while (line := self.lines.get(timeout=timeout)) != "=end\n":
            if line is None:
                raise Failed(f"DuckDB ended: {out}")
            out += line
        if "Error" in out:
            raise Failed(out.strip())
        return out.strip()

    def ask(self, sql: str) -> str:
        self.send(sql)
        return self.answer()

    def close(self) -> None:
        self.p.kill()
        self.p.wait()


class Run:
    def __init__(self, home: Path, args: argparse.Namespace) -> None:
        env = os.environ
        self.args, self.secrets, self.failed = args, home / "secrets", 0
        self.url, self.project, self.label = env["JIRA_STORY_URL"], env["JIRA_STORY_PROJECT"], env["JIRA_STORY_LABEL"]
        browser = f"SET GLOBAL jira_login_browser_command = '{args.browser}';\n" if args.browser else ""
        self.start = (f"LOAD '{env['EXT']}';\nSET jira_allow_insecure_loopback = true;\n"
                      f"SET secret_directory = '{self.secrets}';\nSET GLOBAL jira_login_timeout = 600;\n{browser}")
        self.attach = (f"ATTACH '' AS j (TYPE jira, SECRET me, READ_ONLY false, ALLOW_DELETE true, "
                       f"PROJECTS ['{self.project}']);\n"
                       f"CREATE MACRO mine(labels) AS '{self.label}' IN labels AND '{CONTEXT}' IN labels;\n")
        self.home = home
        self.http = httpx.Client(base_url=self.url, timeout=210.0, trust_env=False)

    def say(self, line: str) -> None:
        print(time.strftime("%H:%M:%S ") + line, flush=True)

    def check(self, what: str, got: str, wanted: str) -> None:
        good = got == wanted
        self.failed += not good
        self.say(f"{'ok  ' if good else 'FAIL'} {what}" + ("" if good else f": {got[:600]!r}, not {wanted!r}"))

    def step(self, what: str, session: Session, sql: str, wanted: str) -> None:
        try:
            got = session.ask(sql)
        except Failed as e:
            got = str(e)
        self.check(what, got, wanted)

    def newest(self, kind: str) -> str:
        """The proxy's placeholder in the stored login, which is no token."""
        found = [m for f in self.secrets.iterdir() if f.is_file()
                 for m in re.findall(rb"story-" + kind.encode() + rb"-(\d+)", f.read_bytes())]
        if not found:
            raise Failed(f"no {kind} token is stored")
        return f"story-{kind}-{max(map(int, found))}"

    def refresh(self, token: str, secret: str = APP_SECRET) -> httpx.Response:
        return self.http.post("/oauth/token", json={"client_id": APP, "client_secret": secret, "grant_type": "refresh_token",
                                                    "refresh_token": token})

    def myself(self, access: str) -> httpx.Response:
        cloud = self.http.get("/_edge/tenant_info").json()["cloudId"]
        return self.http.get(f"/ex/jira/{cloud}{API}/myself", headers={"Authorization": f"Bearer {access}"})

    def issues(self, *titles: str) -> str:
        values = ", ".join(f"('{t}')" for t in titles)
        return (f"INSERT INTO j.issues (project, issue_type, summary, labels) SELECT {{'key': '{self.project}'}}, "
                f"{{'name': 'Task'}}, title, ['duckdb-jira-test', '{self.label}', '{CONTEXT}'] FROM (VALUES {values}) t(title);")

    def mirror(self) -> str:
        return (f"SELECT mode, inserted, updated, deleted FROM jira_sync('j', 'issues', target := 'lake.main.issues', "
                f"query := 'labels = \"{self.label}\" AND labels = \"{CONTEXT}\"', fields := ['summary', 'status', 'labels']);")

    def all(self) -> int:
        main = Session(self.home, self.start)
        others: list[Session] = []
        try:
            self.say("One consent in the browser, as the test user")
            main.ask(f"CREATE PERSISTENT SECRET me (TYPE jira, PROVIDER oauth_authorization_code, SITE '{self.url}', "
                     f"CLIENT_ID '{APP}', CLIENT_SECRET '{APP_SECRET}', REDIRECT_URI 'http://localhost:{self.args.port}/', "
                     f"OAUTH_SCOPE '{SCOPES}');")
            self.check("jira_login, the login is stored", main.ask("SELECT stored_in FROM jira_login('me');"), "local_file")
            signed_in, first_access, first_refresh = time.time(), self.newest("access"), self.newest("refresh")
            main.ask(self.attach + "ATTACH ':memory:' AS lake;")
            self.step("three new issues", main, self.issues("Seal", "Sensor", "Manual")
                      + " SELECT count(*) FROM j.issues WHERE mine(labels);", "3")
            self.step("a filter on the name of a priority", main,
                      "SET VARIABLE p = (SELECT any_value(priority.name) FROM j.issues WHERE mine(labels));\n"
                      "SELECT getvariable('p') IS NOT NULL, (SELECT count(*) FROM j.issues WHERE priority.name = getvariable('p') "
                      "AND mine(labels)) FROM range(1);", "true|3")
            self.step("boards can be read", main, "SELECT count(*) >= 0 FROM j.boards;", "true")
            self.step("the first mirror", main, self.mirror(), "full|3|0|0")
            self.step("a transaction stays open", main, "BEGIN;\n" + self.issues("Gasket")
                      + "\nUPDATE j.issues SET summary = 'Seal, second edition' WHERE mine(labels) AND summary = 'Seal';", "")
            others += [Session(self.home, self.start + self.attach) for _ in range(2)]

            until = signed_in + self.args.life + 30
            self.say(f"Waiting until {time.strftime('%H:%M', time.localtime(until))}, when the access token has ended")
            while time.time() < until:  # the clock of the day goes on while the computer sleeps
                time.sleep(1)

            self.say(f"M-14f a token that has ended: {Probe.told(self.myself(first_access))}")
            for s in others:  # at once: only one of them may renew
                s.send("SELECT count(*) FROM j.issues WHERE mine(labels);")
            for n, s in enumerate(others, 1):
                self.check(f"process {n} of two that both need a new token", s.answer(), "3")
            renewed = time.time()
            self.check("they renewed the login", str(self.newest("refresh") != first_refresh), "True")
            self.step("M-14l the COMMIT of the transaction from before", main,
                      "COMMIT;\nSELECT count(*), count(*) FILTER (summary = 'Seal, second edition') FROM j.issues WHERE mine(labels);",
                      "4|1")
            self.step("the mirror goes on", main, self.mirror(), "incremental|1|1|0")

            token, gate, both = self.newest("refresh"), threading.Barrier(2), []

            def at_once() -> None:
                gate.wait()
                both.append(self.refresh(token))
            threads = [threading.Thread(target=at_once) for _ in range(2)]
            for t in threads:
                t.start()
            for t in threads:
                t.join()
            self.say(f"M-14d two refreshes at the same moment: {' and '.join(Probe.told(r) for r in both)}")
            good = [r.json()["refresh_token"] for r in both if r.status_code == 200]
            after = [self.refresh(t) for t in good]
            self.say(f"M-14d their new tokens: {', '.join(str(r.status_code) for r in after)}")
            self.say(f"J-189 a wrong client secret with a good token: {Probe.told(self.refresh(token, MADE_UP))}")
            self.step("the extension still works, and removes its issues", main,
                      "DELETE FROM j.issues WHERE mine(labels);\nSELECT count(*) FROM j.issues WHERE mine(labels);", "0")

            newest = after[-1].json()["refresh_token"] if after and after[-1].status_code == 200 else None
            until = renewed + self.args.leeway + 60
            self.say(f"Waiting until {time.strftime('%H:%M', time.localtime(until))}, when the first refresh token was used "
                     "longer ago than allowed")
            while time.time() < until:
                time.sleep(1)
            self.say(f"J-174 the first refresh token now: {Probe.told(self.refresh(first_refresh))}")
            if newest:
                self.say(f"J-174 the newest one after that: {Probe.told(self.refresh(newest))}")
            self.say(f"{self.failed} step(s) failed")
        except (Failed, queue.Empty, httpx.HTTPError) as e:
            self.say(f"stopped: {type(e).__name__} {str(e)[:600] if isinstance(e, Failed) else ''}")
            self.failed += 1
        finally:
            for s in [main, *others]:
                s.close()
        return 1 if self.failed else 0


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(description="the extension with a real sign-in for longer than a token lives")
    p.add_argument("--life", type=int, default=3600, help="seconds that an access token lives")
    p.add_argument("--leeway", type=int, default=600, help="seconds that a used refresh token still works")
    p.add_argument("--port", type=int, default=65000, help="of the app's callback URL")
    p.add_argument("--browser", help="a program that is given the address instead of the browser")
    with tempfile.TemporaryDirectory(prefix="jira-login-run-") as home:
        return Run(Path(home), p.parse_args(argv)).all()


if __name__ == "__main__":
    sys.exit(main())
