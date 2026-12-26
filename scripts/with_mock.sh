#!/usr/bin/env bash
# Start the Jira mock on a free loopback port, run a command with JIRA_MOCK_URL set, stop it.
# Usage: scripts/with_mock.sh command args...
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# two free ports: the mock's, and one for the listener of jira_login. That one is below 32768, where Linux takes no port
# for an outgoing connection, and free on both addresses the listener binds.
read -r PORT CALLBACK_PORT <<<"$(python3 -c 'import random, socket
def free(family, address, port):
    with socket.socket(family) as s:
        try:
            s.bind((address, port))
        except OSError:
            return False
    return True
with socket.socket() as a:
    a.bind(("127.0.0.1", 0))
    for port in random.sample(range(20000, 32768), 1000):
        if port != a.getsockname()[1] and free(socket.AF_INET, "127.0.0.1", port) and (
                not socket.has_ipv6 or free(socket.AF_INET6, "::1", port)):
            break
    else:
        raise SystemExit("no free port below 32768")
    print(a.getsockname()[1], port)')"
LOG="$(mktemp)"
WORK="$(mktemp -d)" # what the stand-in browsers and their tests leave behind
(cd "$ROOT/mock" && MOCK_CALLBACK_URL="http://localhost:$CALLBACK_PORT/" exec uv run --locked python -m mock_jira --port "$PORT") >"$LOG" 2>&1 &
MOCK_PID=$!
trap 'kill "$MOCK_PID" 2>/dev/null || true; chmod -R u+w "$WORK"; rm -rf "$LOG" "$WORK"' EXIT
for _ in $(seq 1 100); do
	if curl --noproxy "*" -sf -X POST "http://127.0.0.1:$PORT/__mock/reset" >/dev/null 2>&1; then break; fi
	sleep 0.2
done
curl --noproxy "*" -sf -X POST "http://127.0.0.1:$PORT/__mock/reset" >/dev/null || { cat "$LOG"; echo "mock did not start"; exit 1; }
export JIRA_MOCK_URL="http://127.0.0.1:$PORT" JIRA_MOCK_HOST="127.0.0.1:$PORT"
# The same mock under another name. Throttling is remembered per site and process, so a test that counts streams must not
# share the URL with tests that provoke a 429.
export JIRA_MOCK_URL2="http://localhost:$PORT"
# jira_login: a program that does what a user's browser does (SET GLOBAL jira_login_browser_command), and the same under
# names that make it misbehave (scripts/test_browser.sh); a folder for secret_directory; a callback URL of its own, so
# that runs at the same time do not fight over port 65000.
mkdir "$WORK/browsers" "$WORK/secrets"
for name in silent probe save keep swap lock unlock; do ln -s "$ROOT/scripts/test_browser.sh" "$WORK/browsers/$name"; done
: >"$WORK/browsers/plain" # no program: it cannot be run
export JIRA_MOCK_BROWSER="$ROOT/scripts/test_browser.sh" JIRA_MOCK_BROWSERS="$WORK/browsers" JIRA_MOCK_WORK="$WORK"
export JIRA_MOCK_SECRETS="$WORK/secrets" JIRA_MOCK_CALLBACK="http://localhost:$CALLBACK_PORT/"
"$@"
