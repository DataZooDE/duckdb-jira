#!/usr/bin/env bash
# The site and scan tests, and all SQL tests and stories against the mock, with DuckDB itself built with the same sanitizer: only
# then does AddressSanitizer see a write of DuckDB into our memory, and ThreadSanitizer not take every hand-over between DuckDB's
# tasks for a race. Any report fails the run.
# Usage: scripts/run_sanitized_tests.sh address,undefined|thread <build_dir> [cmake options for test/duckdb]
set -euo pipefail
cd "$(dirname "$0")/.."
KIND="$1" BUILD="$PWD/$2"
shift 2
export TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1:suppressions=$PWD/scripts/tsan_suppressions.txt"
export ASAN_OPTIONS="halt_on_error=1:detect_leaks=1:detect_stack_use_after_return=1"
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"
export DATAZOO_DISABLE_TELEMETRY=1
test/duckdb/run.sh "$BUILD-site" -DDUCKDB_BUILD="$BUILD" -DSANITIZE="$KIND" "$@"
for t in test/sql/mock/*.test; do
	[ "$t" = test/sql/mock/load_loadable.test ] && continue # it loads the extension a second time, into a process that has it
	scripts/run_mock_sql_tests.sh "$BUILD" "$t"
done
ONLY_LINKED=1 scripts/run_story_tests.sh "${BUILD#"$PWD"/}"
echo "$KIND: no findings"
