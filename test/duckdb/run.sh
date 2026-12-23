#!/usr/bin/env bash
# Builds test/duckdb against a DuckDB that is built already (`make release`), and runs it against the mock:
#   test/duckdb/run.sh <build dir> [cmake options, e.g. -DSANITIZE=thread]
# TESTS: arguments for the test program.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
build="$1"; shift
cmake -G Ninja -S "$here" -B "$build" -DCMAKE_BUILD_TYPE=RelWithDebInfo "$@" >/dev/null
cmake --build "$build" -j "${JOBS:-4}"
# DuckDB is not instrumented: its containers look wrong to AddressSanitizer
export ASAN_OPTIONS="detect_container_overflow=0:${ASAN_OPTIONS:-}"
# shellcheck disable=SC2086
"$here/../../scripts/with_mock.sh" "$build/jira_duckdb_tests" ${TESTS:-}
