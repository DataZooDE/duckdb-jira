#!/usr/bin/env bash
# A stand-in browser for the tests of jira_login (SET GLOBAL jira_login_browser_command): it opens the address of the
# mock's authorization page and follows the redirect to the extension's listener, as a browser does after the user
# consented. Under another name (the links that scripts/with_mock.sh makes) it does something else first, or instead.
# What it cannot tell anybody, it shows by not answering: jira_login then ends with its time-out.
set -euo pipefail
url="$1"
exec >/dev/null 2>&1 # the output of DuckDB is read by tests

location() { curl --noproxy '*' -s -o /dev/null -w '%{redirect_url}' "$1"; }
follow() { curl --noproxy '*' -s -o /dev/null "$1" || true; }

# Asks the listener for $1; true if the status is $2 and the page repeats nothing of what was sent.
answers() {
	local out
	out="$(curl --noproxy '*' -s -w '\n%{http_code}' "$1")"
	[ "${out##*$'\n'}" = "$2" ] || return 1
	case "$out" in *MARKER* | *"$code"* | *"$state"*) return 1 ;; esac
}

case "$(basename "$0")" in
silent) # nobody sits at the browser
	;;
save) # keeps the address that the browser would end on, then says no, so that jira_login ends once the file is there
	target="$(location "$url")"
	echo "$target" >"$JIRA_MOCK_WORK/address.tmp"
	mv "$JIRA_MOCK_WORK/address.tmp" "$JIRA_MOCK_WORK/address"
	follow "${target%%\?*}?error=access_denied&state=$(echo "$target" | sed -E 's/.*[?&]state=([^&]*).*/\1/')"
	;;
probe) # other pages and programs come first: without state, with a wrong one, with it twice
	target="$(location "$url")"
	base="${target%%\?*}"
	code="$(echo "$target" | sed -E 's/.*[?&]code=([^&]*).*/\1/')"
	state="$(echo "$target" | sed -E 's/.*[?&]state=([^&]*).*/\1/')"
	answers "$base?code=$code&state=MARKER" 400
	answers "$base?code=$code" 400
	answers "$base?code=$code&state=" 400
	answers "$base?code=$code&state=$state&state=$state" 400
	answers "$base?code=$code&state=MARKER&state=$state" 400
	answers "$base?code=%3Cscript%3EMARKER%3C/script%3E&state=nope" 400
	answers "$base?error=access_denied&error_description=MARKER" 400
	answers "${base}MARKER?code=$code&state=$state" 404
	answers "$target" 200
	;;
keep) # keeps a copy of the secret "swapped" as it is now
	cp -p "$JIRA_MOCK_SECRETS/swapped.duckdb_secret" "$JIRA_MOCK_WORK/swapped.kept"
	follow "$(location "$url")"
	;;
swap) # somebody else puts that copy back while the user is at the browser
	mv "$JIRA_MOCK_WORK/swapped.kept" "$JIRA_MOCK_SECRETS/swapped.duckdb_secret"
	follow "$(location "$url")"
	;;
lock) # the folder of the stored secrets cannot be written any more when the user is done
	chmod u-w "$JIRA_MOCK_SECRETS"
	follow "$(location "$url")"
	;;
unlock)
	chmod u+w "$JIRA_MOCK_SECRETS"
	follow "$(location "$url")"
	;;
*)
	follow "$(location "$url")"
	;;
esac
