#!/usr/bin/env bash
# The examples of the README and of the guides in a stock CLI against the mock, after the runner's own tests. Each page
# is a session of its own, with the mock as it is at the start: an example may write. Then what the guide to jira_sync
# says that a page cannot show (scripts/test_mirror_guide.py). Usage: scripts/run_readme_tests.sh [build_dir]
set -euo pipefail
cd "$(dirname "$0")/.."
export EXT="$PWD/${1:-build/release}/extension/jira/jira.duckdb_extension"
CLI="$(scripts/stock_duckdb.sh "$(git -C duckdb describe --tags --exact-match HEAD)")"
export CLI
exec scripts/with_mock.sh bash -euo pipefail -c '
python3 scripts/test_run_readme.py
for page in README.md docs/{connect,tables,filters,history,reference,errors,mirror}.md; do
	curl --noproxy "*" -sf -X POST "$JIRA_MOCK_URL/__mock/reset" >/dev/null
	python3 scripts/run_readme.py "$page"
done
curl --noproxy "*" -sf -X POST "$JIRA_MOCK_URL/__mock/reset" >/dev/null
python3 scripts/test_mirror_guide.py'
