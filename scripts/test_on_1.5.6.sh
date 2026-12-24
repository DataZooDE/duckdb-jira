#!/usr/bin/env bash
# Build the current commit against DuckDB 1.5.6 in a second checkout and run every offline suite there.
# Usage: scripts/test_on_1.5.6.sh [checkout_dir]   (default: ../build-1.5.6/jira)
# TEST_TARGETS: the make targets to run there (default: test).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DIR="${1:-$ROOT/../build-1.5.6/jira}"
DUCKDB=v1.5.6
CITOOLS=origin/v1.5-variegata
git -C "$ROOT" diff --quiet HEAD || echo "note: uncommitted changes are NOT tested" >&2
[ -e "$DIR/.git" ] || git clone -q "$ROOT" "$DIR"
git -C "$DIR" fetch -q origin
git -C "$DIR" checkout -q --detach "$(git -C "$ROOT" rev-parse HEAD)"
cd "$DIR"
for m in $(git config -f "$ROOT/.gitmodules" --get-regexp '\.path$' | awk '{print $2}'); do
	git config "submodule.$m.url" "$(git -C "$ROOT" config -f .gitmodules "submodule.$m.url")"
	[ -e "$m/.git" ] && continue
	if [ "$(git -C "$ROOT/$m" rev-parse --is-shallow-repository)" = false ]; then
		git submodule update -q --init --reference "$(git -C "$ROOT/$m" rev-parse --absolute-git-dir)" --dissociate "$m"
	else # CI: a shallow checkout cannot serve as a reference
		git submodule update -q --init --depth 1 "$m"
	fi
done
git submodule update -q --init datazoo-banner datazoo-http duckdb-compat posthog-telemetry
git -C duckdb rev-parse -q --verify "$DUCKDB^{commit}" >/dev/null || git -C duckdb fetch -q --depth 1 origin tag "$DUCKDB"
git -C duckdb checkout -q "$DUCKDB"
git -C extension-ci-tools fetch -q origin v1.5-variegata:refs/remotes/origin/v1.5-variegata
git -C extension-ci-tools checkout -q "$CITOOLS"
unset DUCKDB_VERSION
[ -z "${SETUP_ONLY:-}" ] || { git submodule status; exit 0; }
GEN=ninja make release # first: the unit tests find Catch2 in what its vcpkg installed
# shellcheck disable=SC2086
GEN=ninja make ${TEST_TARGETS:-test}
echo "DuckDB $DUCKDB: all suites passed at $(git rev-parse --short HEAD)"
