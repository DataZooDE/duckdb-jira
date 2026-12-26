#!/usr/bin/env bash
# jira_sync into a DuckLake, in a stock DuckDB CLI with the loadable extension, against the mock. Not a sqllogictest:
# DuckDB's test runner is its own build of DuckDB, and the officially built ducklake is made for the stock one.
#
# The extensions ducklake and sqlite_scanner are copied from JIRA_TEST_EXTENSIONS, by default the ones that this user's
# DuckDB has installed; only one that is not there is downloaded. Usage: scripts/stock_ducklake.sh [build_dir]
set -euo pipefail
cd "$(dirname "$0")/.."
[ -n "${JIRA_MOCK_URL:-}" ] || DATAZOO_DISABLE_TELEMETRY=1 exec scripts/with_mock.sh "$0" "$@"
EXT="$PWD/${1:-build/release}/extension/jira/jira.duckdb_extension"
VERSION="$(git -C duckdb describe --tags --exact-match HEAD)"
CLI="$(scripts/stock_duckdb.sh "$VERSION")"
EXTENSIONS="${JIRA_TEST_EXTENSIONS:-$HOME/.duckdb/extensions/$VERSION/linux_amd64}"
DIR="$(mktemp -d)"
trap 'rm -rf "$DIR"' EXIT
OWN="$DIR/home/.duckdb/extensions/$VERSION/linux_amd64"
mkdir -p "$OWN"
INSTALL=""
for name in ducklake sqlite_scanner; do
	if [ -f "$EXTENSIONS/$name.duckdb_extension" ]; then
		cp "$EXTENSIONS/$name.duckdb_extension"* "$OWN/"
	else
		INSTALL+="INSTALL $name; "
	fi
done
U="$JIRA_MOCK_URL"
PRE="LOAD '$EXT'; ${INSTALL}LOAD ducklake; SET autoinstall_known_extensions = false; SET jira_allow_insecure_loopback = true;
CREATE SECRET j (TYPE jira, SITE '$U', EMAIL 'admin@example.com', API_TOKEN 'mock-token');
ATTACH '' AS j (TYPE jira, SECRET j);
CREATE MACRO expect(ok, what) AS CASE WHEN ok THEN 'ok' ELSE error('ducklake: ' || what) END;"
sql() { HOME="$DIR/home" timeout 120 "$CLI" -init /dev/null -unsigned -noheader -list -bail -c "$PRE $1" 2>&1; }
fail() { echo "FAIL: ducklake: $1"; echo "${2:-}"; exit 1; }
reset() { curl --noproxy "*" -sf -X POST "$U/__mock/reset" >/dev/null; }

# ------------------------------------------------------------------ one mirror: what a run leaves in the lake
ONE="ATTACH 'ducklake:$DIR/one.ducklake' AS lake (DATA_PATH '$DIR/one');
CREATE MACRO run() AS TABLE SELECT * FROM jira_sync('j', 'issues', target := 'lake.main.issues', fields := ['summary', 'status']);
CREATE MACRO snapshots() AS (SELECT max(snapshot_id) FROM ducklake_snapshots('lake'));"
SAME="(SELECT count(*) FROM (
  (SELECT id, key, summary, updated FROM j.issues EXCEPT ALL SELECT id, key, summary, updated FROM lake.main.issues)
  UNION ALL
  (SELECT id, key, summary, updated FROM lake.main.issues EXCEPT ALL SELECT id, key, summary, updated FROM j.issues)))"
reset
out="$(sql "$ONE
SELECT expect(mode = 'full' AND inserted = 81, 'first run loads 81') FROM run();
SELECT expect($SAME = 0, 'mirror equals Jira after the first run');
SET VARIABLE changed = jira_mock('POST', '/__mock/change', '[{\"edit\": \"SUP-1\", \"fields\": {\"summary\": \"changed\"}}, {\"delete\": \"SUP-2\"}]');
SET VARIABLE before = snapshots();
SELECT expect(mode = 'incremental' AND updated = 1 AND deleted = 1, 'second run: 1 updated, 1 deleted') FROM run();
SELECT expect(snapshots() - getvariable('before') = 2, 'a run is two snapshots: the claim, then all its changes');
SELECT expect($SAME = 0, 'mirror equals Jira after the second run');
SELECT expect((SELECT count(*) FROM lake._jira.sync_state WHERE running_since IS NULL) = 1, 'the state lives in the lake');
SET VARIABLE faults = jira_mock('POST', '/__mock/faults', '[{\"path\": \"/rest/api/3/issue/bulkfetch\", \"status\": 500, \"times\": 50}]');")" ||
	fail "runs of one mirror" "$out"
if out="$(sql "$ONE SET jira_max_retries = 0; SELECT * FROM run();")"; then fail "the failed run did not fail" "$out"; fi
grep -q 'Jira 500 on POST /rest/api/3/issue/bulkfetch' <<<"$out" || fail "the failed run's error" "$out"
out="$(sql "$ONE SET VARIABLE faults = jira_mock('POST', '/__mock/faults', '[]');
SELECT expect($SAME = 0 AND (SELECT count(*) FROM lake.main.issues) = 80, 'a failed run leaves the mirror unchanged');
SELECT expect(updated = 0, 'the run after it') FROM run();")" || fail "after the failed run" "$out"

# ------------------------------------------------------------------ the other tables, in the same lake
for table in comments worklogs changelog links; do
	out="$(sql "$ONE
CREATE MACRO other() AS TABLE SELECT * FROM jira_sync('j', '$table', target := 'lake.main.$table');
SELECT expect(mode = 'full' AND inserted > 0, 'first run of $table') FROM other();
SET VARIABLE before = snapshots();
SELECT expect(mode = 'incremental' AND inserted + updated + deleted = 0, 'second run of $table') FROM other();
SELECT expect(snapshots() - getvariable('before') = 2, 'two snapshots for a run of $table');
SELECT expect((SELECT count(*) FROM lake.main.$table) = (SELECT count(*) FROM j.$table), 'rows of $table');")" ||
		fail "the table $table" "$out"
done

# ------------------------------------------------------------------ two mirrors at once in one lake, ten times
# Two processes need a catalog that both can open: SQLite here. Their two commits change the same state table, which a
# DuckLake refuses for one of them; that run repeats its changes.
both() { # <round>: the issues of DEV and the comments of SUP
	local lake="ATTACH 'ducklake:sqlite:$DIR/two$1.sqlite' AS lake (DATA_PATH '$DIR/two$1');" project table pids=() n=0
	for project in DEV SUP; do
		table=issues
		[ "$project" = DEV ] || table=comments
		sql "$lake SELECT mode || ' ' || rows_read FROM jira_sync('j', '$table', target := 'lake.main.${project,,}',
			query := 'project = $project');" >"$DIR/$project.out" &
		pids+=($!)
	done
	for project in DEV SUP; do
		wait "${pids[n]}" || fail "round $1, the mirror of $project" "$(cat "$DIR/$project.out")"
		n=$((n + 1))
	done
}
reset
# each answer takes a while: on a slow machine one process would else be done before the other has started
curl --noproxy "*" -sf -X POST "$U/__mock/faults" -H 'Content-Type: application/json' \
	-d '[{"path": "/rest/", "delay_ms": 200, "times": 100000}]' >/dev/null || fail "the delay"
overlapping=0
for round in $(seq 1 10); do
	# the lake itself is made first: two processes that make one at once get "database is locked" from SQLite
	out="$(sql "ATTACH 'ducklake:sqlite:$DIR/two$round.sqlite' AS lake (DATA_PATH '$DIR/two$round');")" || fail "round $round, a new lake" "$out"
	both "$round" # the first runs: they also make the state tables
	grep -qx 'full 39' "$DIR/DEV.out" && grep -qx 'full [1-9][0-9]*' "$DIR/SUP.out" ||
		fail "round $round, first runs" "$(cat "$DIR/DEV.out" "$DIR/SUP.out")"
	both "$round"
	out="$(sql "ATTACH 'ducklake:sqlite:$DIR/two$round.sqlite' AS lake (DATA_PATH '$DIR/two$round');
SELECT expect((SELECT count(*) FROM lake.main.dev) = 39 AND (SELECT count(*) FROM lake.main.sup)
  = (SELECT count(*) FROM jira_query('j', 'project = SUP') i JOIN j.comments c ON c.issue_id = i.id), 'rows of both');
SELECT expect((SELECT count(*) FROM lake._jira.sync_state) = 2, 'one state row for each target');
SELECT expect((SELECT count(*) FROM lake._jira.sync_state WHERE running_since IS NOT NULL) = 0, 'no claim is left');
SELECT expect((SELECT count(*) FROM lake._jira.sync_runs WHERE committed) = 4, 'four committed runs');
SELECT count(*) FROM lake._jira.sync_runs a JOIN lake._jira.sync_runs b
  ON a.target < b.target AND a.mode = b.mode AND a.started < b.finished AND b.started < a.finished;")" ||
		fail "round $round" "$out"
	overlapping=$((overlapping + $(tail -1 <<<"$out")))
done
# or the rounds would show nothing about mirrors at once
[ "$overlapping" -ge 10 ] || fail "only $overlapping of 20 pairs of runs were running at the same time"
echo "ok: mirror into DuckLake; two at once, ten times ($overlapping of 20 pairs of runs overlapped)"
