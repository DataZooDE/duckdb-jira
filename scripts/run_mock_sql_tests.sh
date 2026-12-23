#!/usr/bin/env bash
# Run the SQL tests against a fresh mock; a skipped test is a failure.
# Usage: scripts/run_mock_sql_tests.sh [build_dir] [test_glob]
set -euo pipefail
cd "$(dirname "$0")/.."
export DATAZOO_DISABLE_TELEMETRY=1
exec scripts/with_mock.sh scripts/unittest_no_skips.sh "${1:-build/release}" "${2:-test/sql/mock/*}"
