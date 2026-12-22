#!/usr/bin/env bash
# Self-test of check_no_credentials.sh: it must reject each planted problem and accept a clean tree.
set -euo pipefail
CHECK="$(cd "$(dirname "$0")" && pwd)/check_no_credentials.sh"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP" "$TMP.out"' EXIT
git -C "$TMP" init -q
run() { (cd "$TMP" && git add -fA . && "$CHECK" "$TMP") >"$TMP.out" 2>&1; }
expect() { # expect <pass|fail> <name>
	local got=pass
	run || got=fail
	if [ "$got" != "$1" ]; then
		echo "FAIL: $2: expected $1, got $got"; cat "$TMP.out"; exit 1
	fi
	echo "ok: $2"
}
planted() { # planted <name> <content>: must be found, and the report must not repeat it
	printf '%s\n' "$2" >"$TMP/a.txt"
	expect fail "$1"
	if grep -qF "$2" "$TMP.out"; then echo "FAIL: $1: the report shows the secret"; exit 1; fi
	rm "$TMP/a.txt"
}
printf 'JIRA_TEST_URL=\nJIRA_TEST_API_TOKEN=\n' >"$TMP/.env.example"
expect pass "empty example file"
echo 'JIRA_TEST_API_TOKEN=x' >"$TMP/.env"; expect fail ".env is tracked"; rm "$TMP/.env"
echo 'JIRA_TEST_API_TOKEN=x' >"$TMP/.env.example"; expect fail "example file has a value"
printf 'JIRA_TEST_API_TOKEN=\n' >"$TMP/.env.example"
# The planted secrets are put together here, so this file holds none.
body="$(printf 'abcDEF0123%.0s' 1 2 3 4 5 6)"
planted "an API token (ATATT) is tracked" "ATATT""3x$body"
planted "an OAuth client secret (ATOA) is tracked" "ATOA""$body"
planted "an organization API key (ATCTT) is tracked" "ATCTT""3x$body"
planted "a Basic header is tracked" "Authorization: Basic $(printf 'svc@example.com:%s' longpassword | base64)"
planted "a JWT is tracked" "ey""J$body.payload"
planted "a site host is tracked" "https://some-company"".atlassian.net/browse/X-1"
for host in your-domain acme; do
	echo "https://$host"".atlassian.net" >"$TMP/a.txt"; expect pass "the placeholder host $host is allowed"; rm "$TMP/a.txt"
done
expect pass "clean again"
