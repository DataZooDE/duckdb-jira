#!/usr/bin/env python3
"""What jira_login shows somebody at a terminal (docs/design/login.md, 1): the address, printed in one piece, and the
time-out that points at it. A CLI behind a pipe prints none of this for a browser command of one's own, so the CLI runs
here in a pseudo-terminal. Skipped where the system has none.

Usage: CLI=<duckdb> EXT=<jira.duckdb_extension> scripts/with_mock.sh python3 scripts/test_login_terminal.py
"""

import os
import re
import sys
import tempfile
import time

try:
    import pty
    import select
except ImportError:
    print("test_login_terminal: skipped, this system has no pseudo-terminal")
    sys.exit(0)

#: as a terminal shows it: the address on a line of its own, whole
ADDRESS = r"\n {2}(http://127\.0\.0\.1:\d+/authorize\?\S+&prompt=consent)\r?\n"


def session(statements: list[str]) -> str:
    """Everything that a CLI in a terminal writes for these statements."""
    env = {"PATH": os.environ["PATH"], "DATAZOO_DISABLE_TELEMETRY": "1", "DATAZOO_NO_BANNER": "1", "TERM": "dumb"}
    with tempfile.TemporaryDirectory() as home:
        env["HOME"] = home
        setup = [f"LOAD '{os.environ['EXT']}';", "SET GLOBAL jira_allow_insecure_loopback = true;",
                 f"SET GLOBAL jira_login_browser_command = '{os.environ['JIRA_MOCK_BROWSERS']}/silent';",
                 f"CREATE SECRET me (TYPE jira, PROVIDER oauth_authorization_code, SITE '{os.environ['JIRA_MOCK_URL']}', "
                 f"CLIENT_ID 'mock-app', CLIENT_SECRET 'mock-app-secret', "
                 f"REDIRECT_URI '{os.environ['JIRA_MOCK_CALLBACK']}');"]
        script = os.path.join(home, "session.sql")
        with open(script, "w") as out:
            out.write("\n".join(setup + statements) + "\n")
        cli = os.environ["CLI"]
        pid, terminal = pty.fork()
        if pid == 0:
            os.execve(cli, [cli, "-init", os.devnull, "-batch", "-unsigned", "-f", script], env)
        said, end = b"", time.monotonic() + 60
        while time.monotonic() < end:
            if not select.select([terminal], [], [], 1)[0]:
                continue
            try:
                piece = os.read(terminal, 4096)
            except OSError:  # Linux: the program has ended
                break
            if not piece:
                break
            said += piece
        else:
            os.kill(pid, 9)
        os.waitpid(pid, 0)
        # without the colours, which the CLI puts into an error also here
        return re.sub(r"\x1b\[[0-9;]*m", "", said.decode(errors="replace")).replace("\r\n", "\n")


def expect(failures: list[str], what: str, pattern: str, text: str) -> None:
    if not re.search(pattern, text):
        failures.append(f"{what}: not found: {pattern}\n{text}")


def main() -> int:
    failures: list[str] = []
    said = session(["SET jira_login_timeout = 1;", "CALL jira_login('me');"])
    expect(failures, "the line before the address",
           r"jira_login: if no browser opens, open this address in a browser on this computer and sign in\. Is your "
           r"browser on another computer\? Press Ctrl-C, then use jira_login\('me', open_browser := false\):" + ADDRESS,
           said)
    expect(failures, "L9 at a terminal",
           r"within 1 seconds\. Open the address printed above in a browser on this computer, or use "
           r"jira_login\('me', open_browser := false\)\. If Atlassian showed an error page", said)
    said = session(["CALL jira_login('me', open_browser := false);"])
    expect(failures, "open_browser := false prints the address too",
           r"jira_login: open this address in a browser and sign in, then give the address that the browser ends on to "
           r"jira_login\('me', redirect_url := '\.\.\.'\):" + ADDRESS, said)
    for failure in failures:
        print("FAIL:", failure)
    print(f"test_login_terminal: {3 - len(failures)} of 3 checks")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
