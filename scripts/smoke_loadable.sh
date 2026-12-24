#!/usr/bin/env bash
# What a user does: load the shipped .duckdb_extension into a stock DuckDB CLI of the same version. Everything else tests a
# binary with the extension linked in or built from the same tree, which proves neither the version stamp nor the symbol
# resolution at LOAD time.
# Usage: scripts/smoke_loadable.sh [build_dir]
set -euo pipefail
cd "$(dirname "$0")/.."
BUILD="${1:-build/release}"
EXT="$PWD/$BUILD/extension/jira/jira.duckdb_extension"
VERSION="$(git -C duckdb describe --tags --exact-match HEAD)"
[ -f "$EXT" ] || { echo "FAIL: $EXT is not built"; exit 1; }
CLI="$(scripts/stock_duckdb.sh "$VERSION")"
export DATAZOO_DISABLE_TELEMETRY=1
# the second word is what the file's footer says its version is
out="$("$CLI" -unsigned -noheader -list -bail -c "LOAD '$EXT'; SELECT version() || ' ' || jira_version() || ' ' || extension_version
	FROM duckdb_extensions() WHERE extension_name = 'jira';" 2>&1)" ||
	{ echo "FAIL: LOAD in DuckDB $VERSION"; echo "$out"; exit 1; }
got="$(echo "$out" | tail -1)"
[[ "$got" =~ ^"$VERSION "([0-9]{4}\.[0-9]{2}\.[0-9]{2})" "([^ ]+)$ ]] || { echo "FAIL: expected \"$VERSION <version> <version>\", got:"; echo "$out"; exit 1; }
[ "${BASH_REMATCH[1]}" = "${BASH_REMATCH[2]}" ] ||
	{ echo "FAIL: jira_version() says ${BASH_REMATCH[1]}, the file's metadata say ${BASH_REMATCH[2]}"; exit 1; }
echo "smoke_loadable: DuckDB $got ok"
