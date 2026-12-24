#!/usr/bin/env bash
# examples/support-to-development against the mock: every step, then scripts/check_example.py.
# Usage: scripts/run_example_tests.sh [build_dir]     EXT and CLI replace the build and the downloaded DuckDB CLI
set -euo pipefail
cd "$(dirname "$0")/.."
export EXT="${EXT:-$PWD/${1:-build/release}/extension/jira/jira.duckdb_extension}"
CLI="${CLI:-$(scripts/stock_duckdb.sh "$(git -C duckdb describe --tags --exact-match HEAD)")}"
export CLI DATAZOO_DISABLE_TELEMETRY=1 DATAZOO_NO_BANNER=1
# the mock only: nothing of a reader's site, whatever the caller's environment holds
unset JIRA_SITE JIRA_EMAIL JIRA_TOKEN AS_OF LATE_RELEASE DASHBOARD_DATA

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
WORK="$work" DUCKDB="$CLI" JIRA_EXTENSION="$EXT" examples/support-to-development/run.sh >"$work/run.txt" 2>&1 ||
	{ cat "$work/run.txt"; exit 1; }
(cd mock && uv run --locked python ../scripts/check_example.py "$work" "$work/run.txt")
