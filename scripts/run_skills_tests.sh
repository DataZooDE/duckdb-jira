#!/usr/bin/env bash
# The Claude Code plugin's skills (plugins/jira) checked against the build, their SQL in a stock CLI against the mock,
# after the runner's own tests. Usage: scripts/run_skills_tests.sh [build_dir]
set -euo pipefail
cd "$(dirname "$0")/.."
export EXT="$PWD/${1:-build/release}/extension/jira/jira.duckdb_extension"
CLI="$(scripts/stock_duckdb.sh "$(git -C duckdb describe --tags --exact-match HEAD)")"
export CLI
python3 scripts/run_skills.py --self-test
exec scripts/with_mock.sh python3 scripts/run_skills.py
