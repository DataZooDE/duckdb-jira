#!/usr/bin/env bash
# The README's examples in a stock CLI against the mock, after the runner's own tests. Usage: scripts/run_readme_tests.sh [build_dir]
set -euo pipefail
cd "$(dirname "$0")/.."
export EXT="$PWD/${1:-build/release}/extension/jira/jira.duckdb_extension"
CLI="$(scripts/stock_duckdb.sh "$(git -C duckdb describe --tags --exact-match HEAD)")"
export CLI
exec scripts/with_mock.sh bash -euo pipefail -c 'python3 scripts/test_run_readme.py; python3 scripts/run_readme.py'
