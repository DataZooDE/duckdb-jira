#!/usr/bin/env bash
# Run the example: all steps, or the ones named (examples/support-to-development/run.sh 02 03).
#
# Without JIRA_SITE it starts the mock of this repository with the example's invented data and uses that.
# With your own site, from the environment only, never on the command line or in a file:
#   JIRA_SITE, JIRA_EMAIL, JIRA_TOKEN   your site (name, host or https address), login and API token
#   LATE_RELEASE                        the release that step 04 assumes to be late
# Also:
#   DUCKDB            DuckDB CLI of the version the extension was built for (duckdb)
#   JIRA_EXTENSION    the extension file (this repository's release build; if there is none, the installed "jira")
#   WORK              where support.duckdb and out/ go (this directory)
#   DASHBOARD_DATA    where step 07 writes the dashboard's Parquet files (WORK/out/dashboard)
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
DUCKDB="${DUCKDB:-duckdb}"
built="$root/build/release/extension/jira/jira.duckdb_extension"
extension="${JIRA_EXTENSION:-$([ -f "$built" ] && echo "$built" || echo jira)}"
WORK="$(mkdir -p "${WORK:-$here}" && cd "${WORK:-$here}" && pwd)"
export DASHBOARD_DATA="${DASHBOARD_DATA:-$WORK/out/dashboard}"
export DUCKDB_AGENT_MODE=0

steps=("$@")
[ ${#steps[@]} -gt 0 ] || steps=(01 02 03 04 05 06 07)

connect=()
for s in "${steps[@]}"; do
	[ "$s" = 01 ] && connect=(yes)
done

mock_pid=""
trap '[ -z "$mock_pid" ] || kill "$mock_pid" 2>/dev/null || true' EXIT
insecure=""
if [ ${#connect[@]} -gt 0 ]; then
	if [ -z "${JIRA_SITE:-}" ]; then
		port="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')"
		(cd "$root/mock" && exec uv run --locked python -m mock_jira --data support --port "$port" >"$WORK/mock.log" 2>&1) &
		mock_pid=$!
		for _ in $(seq 1 150); do
			curl --noproxy "*" -sf -X POST "http://127.0.0.1:$port/__mock/reset" >/dev/null 2>&1 && break
			sleep 0.2
		done
		curl --noproxy "*" -sf -X POST "http://127.0.0.1:$port/__mock/reset" >/dev/null || { cat "$WORK/mock.log"; exit 1; }
		export JIRA_SITE="http://127.0.0.1:$port" JIRA_EMAIL=admin@example.com JIRA_TOKEN=mock-token
		export NO_PROXY="127.0.0.1,${NO_PROXY:-}" no_proxy="127.0.0.1,${no_proxy:-}"
		export AS_OF="${AS_OF:-2026-06-30T12:00:00Z}"
		insecure="SET jira_allow_insecure_loopback = true;"   # the mock speaks plain HTTP on this machine
	else
		: "${JIRA_EMAIL:?set JIRA_EMAIL in the environment}" "${JIRA_TOKEN:?set JIRA_TOKEN in the environment}"
	fi
fi
mkdir -p "$WORK/out" "$DASHBOARD_DATA"
cd "$WORK"
# Steps run on their own keep the "now" of the copy they read: the mock's data ends on 30 June 2026, a site's is today.
if [ ${#connect[@]} -gt 0 ]; then
	rm -f out/as_of
	[ -z "$mock_pid" ] || echo "$AS_OF" >out/as_of
elif [ -z "${AS_OF:-}" ] && [ -f out/as_of ]; then
	export AS_OF="$(cat out/as_of)"
fi
for s in "${steps[@]}"; do
	file="$(ls "$here/${s}"_*.sql 2>/dev/null | head -1)"
	[ -n "$file" ] || { echo "no step $s" >&2; exit 1; }
	echo "== $(basename "$file")"
	load=()
	if [ "$s" = 01 ]; then
		load=(-c "LOAD '$extension';" -c "$insecure" -c ".read $here/settings.sql" -c ".read $here/00_connect.sql")
	else
		load=(-c ".read $here/settings.sql")
	fi
	"$DUCKDB" -unsigned -init /dev/null -bail support.duckdb "${load[@]}" -c ".read $file"
done
