#!/usr/bin/env bash
# The stories of the slices in test/sql/SLICE (docs/design/duckdb-layer.md, 14): first in DuckDB's test runner, then with the
# shipped extension in a stock DuckDB CLI. A skipped story is a failure.
# Usage: scripts/run_story_tests.sh [build_dir]              against a fresh mock
#        scripts/run_story_tests.sh --any-site [build_dir]   against the site of JIRA_STORY_*, as mock/contract/proxy.py sets
#                                                            them; without the stories that need the mock's own data
# ONLY_LINKED=1: without the CLI, which cannot load the extension of a sanitizer build.
set -euo pipefail
cd "$(dirname "$0")/.."
export DATAZOO_DISABLE_TELEMETRY=1
ANY_SITE=()
[ "${1:-}" = --any-site ] && { ANY_SITE=(--any-site); shift; }
BUILD="${1:-build/release}"
STORIES="$BUILD-stories" # one per build, as runs can overlap, and outside of test/: DuckDB's runner looks for tests below test/
scripts/story_slice.py "${ANY_SITE[@]}" --out "$STORIES/test/stories"
CLI="$(scripts/stock_duckdb.sh "$(git -C duckdb describe --tags --exact-match HEAD)")"
export STORIES BUILD CLI
run='TEST_DIR="$PWD/$STORIES" scripts/unittest_no_skips.sh "$BUILD" "test/stories/*"
	[ -n "${ONLY_LINKED:-}" ] || scripts/run_stories_in_cli.py "$CLI" "$BUILD/extension/jira/jira.duckdb_extension" "$STORIES/test/stories"'
if [ ${#ANY_SITE[@]} -gt 0 ]; then
	bash -euo pipefail -c "$run"
else
	scripts/with_mock.sh bash -euo pipefail -c '
	export JIRA_STORY_MOCK=1 JIRA_STORY_URL="$JIRA_MOCK_URL" JIRA_STORY_HOST="$JIRA_MOCK_HOST" JIRA_STORY_PROJECT=SUP
	export JIRA_STORY_EMAIL=admin@example.com JIRA_STORY_API_TOKEN=mock-token JIRA_STORY_LABEL=duckdb-jira-run-mock
	export JIRA_STORY_AGENT_EMAIL=agent@example.com JIRA_STORY_AGENT_API_TOKEN=agent-token
	export JIRA_STORY_SPRINT_PROJECT=DEV JIRA_STORY_POINTS_FIELD=customfield_10016
	'"$run"
fi
