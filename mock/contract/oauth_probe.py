"""What a real sign-in at Atlassian shows (docs/design/login.md, 12). By hand, as a person has to agree in the browser:

    cd mock && uv run python contract/oauth_probe.py [--print] [--long]

It needs JIRA_TEST_CLIENT_ID and JIRA_TEST_CLIENT_SECRET in .env, of an app with the callback http://localhost:65000/.
Every request goes through the proxy, so the limits of the test project hold, and this program knows placeholders only. It
prints status numbers, names of members and yes or no, never a value of the site. The issues that it makes are removed.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import re
import secrets
import sys
import threading
import time
import webbrowser
from http.server import BaseHTTPRequestHandler, HTTPServer
from typing import Any, Callable
from urllib.parse import parse_qs, urlencode, urlsplit

import httpx

from proxy import Proxy  # first: it makes mock_jira importable, which guard needs

from guard import AGILE, API, APP, APP_SECRET, LABEL, MADE_UP
from jira_site import credentials as site_credentials

CLASSIC = "read:jira-work read:jira-user write:jira-work"
GRANULAR = "read:board-scope:jira-software read:sprint:jira-software read:project:jira"
WAIT = 600  # seconds for a person to agree
KNOWN_WORDS = ("Unauthorized; scope does not match", "Unauthorized", "Client must be authenticated to access this resource.")
MEMBER = re.compile(r"[A-Za-z_]{1,40}")


class NoAnswer(Exception):
    """Fixed texts only: they are printed."""


class Probe:
    def __init__(self, proxy: Proxy, say: Callable[[str], None], browse: Callable[[str], Any], port: int = 65000,
                 sleep: Callable[[float], None] = time.sleep) -> None:
        self.proxy, self.say, self.browse, self.port, self.sleep = proxy, say, browse, port, sleep
        self.callback = f"http://localhost:{port}/"
        self.http = httpx.Client(base_url=proxy.url, timeout=210.0, follow_redirects=False)
        self.gateway = proxy.guard.gateway
        self.started = 0.0

    # ---------------------------------------------------------------- requests
    def sign_in(self, scope: str, pkce: bool = False, verifier: str | None = None) -> httpx.Response:
        """One consent in the browser, then the exchange of the code."""
        state, right = secrets.token_urlsafe(24), secrets.token_urlsafe(48)
        asked = {"audience": "api.atlassian.com", "client_id": APP, "scope": f"{scope} offline_access",
                 "redirect_uri": self.callback, "state": state, "response_type": "code", "prompt": "consent"}
        if pkce:
            digest = hashlib.sha256(right.encode()).digest()
            asked |= {"code_challenge": base64.urlsafe_b64encode(digest).decode().rstrip("="), "code_challenge_method": "S256"}
        back = self._wait_for_the_browser(f"{self.proxy.url}/authorize?{urlencode(asked)}")
        if back.get("state") != state:
            raise NoAnswer("the browser came back with another state")
        if "code" not in back:
            raise NoAnswer("the browser came back without a code")
        sent = {"grant_type": "authorization_code", "code": back["code"], "redirect_uri": self.callback}
        return self.token(**sent, **({"code_verifier": verifier or right} if pkce else {}))

    def _wait_for_the_browser(self, address: str) -> dict[str, str]:
        found: dict[str, str] = {}

        class Handler(BaseHTTPRequestHandler):
            def do_GET(self) -> None:
                query = {k: v[0] for k, v in parse_qs(urlsplit(self.path).query).items()}
                if urlsplit(self.path).path == "/" and "state" in query:
                    found.update(query)
                self.send_response(200 if found else 404)
                self.end_headers()
                self.wfile.write(b"Done. You can close this tab and go back to the terminal.")

            def log_message(self, *args: Any) -> None:
                pass  # it would log the code

        server = HTTPServer(("127.0.0.1", self.port), Handler)
        server.timeout = 0.5
        try:
            browser = threading.Thread(target=self.browse, args=(address,), daemon=True)
            browser.start()
            end = time.monotonic() + WAIT
            while not found:
                if time.monotonic() > end:
                    raise NoAnswer("nobody came back from the browser within ten minutes")
                server.handle_request()
            browser.join(timeout=5)
        finally:
            server.server_close()
        return found

    def token(self, **members: str) -> httpx.Response:
        return self.http.post("/oauth/token", json={"client_id": APP, "client_secret": APP_SECRET} | members)

    def refresh(self, token: str) -> httpx.Response:
        return self.token(grant_type="refresh_token", refresh_token=token)

    def ask(self, access: str, method: str, path: str, body: Any = None, **params: str) -> httpx.Response:
        return self.http.request(method, self.gateway + path, params=params, headers={"Authorization": f"Bearer {access}"},
                                 **({"json": body} if body is not None else {}))

    def search(self, access: str, **more: Any) -> httpx.Response:
        mine = f'project = {self.proxy.project} AND labels = "{self.proxy.run_label}" ORDER BY key'
        return self.ask(access, "POST", f"{API}/search/jql", {"jql": mine, "fields": ["summary"], **more})

    def fields(self, summary: str) -> dict[str, Any]:
        return {"fields": {"project": {"key": self.proxy.project}, "issuetype": {"name": "Task"}, "summary": summary,
                           "labels": [LABEL, self.proxy.run_label]}}

    # ---------------------------------------------------------------- what may be printed
    @staticmethod
    def good(r: httpx.Response, what: str) -> Any:
        if r.status_code != 200:
            raise NoAnswer(f"{what}: {Probe.told(r)}")
        return r.json()

    @staticmethod
    def told(r: httpx.Response) -> str:
        """Status, the names of the answer's members, a text only if it is a known one, and two headers."""
        text = f"{r.status_code}"
        if r.status_code >= 400:
            try:
                data = r.json()
            except ValueError:
                data = None
            words = r.text if data is None else str(data.get("message") or "") if isinstance(data, dict) else ""
            if isinstance(data, dict):
                text += f", JSON with {', '.join(sorted(k for k in data if MEMBER.fullmatch(k)))}"
                if re.fullmatch(r"[a-z_]{1,40}", str(data.get("error", ""))):
                    text += f", error {data['error']}"
            known = next((w for w in KNOWN_WORDS if words.strip() == w), None)
            text += f", text '{known}'" if known else ", another text" if words else ""
        reason = r.headers.get("x-seraph-loginreason", "")
        text += f", X-AACCOUNTID {'yes' if r.headers.get('x-aaccountid') else 'no'}"
        return text + (f", X-Seraph-LoginReason {reason}" if re.fullmatch(r"[A-Z_, ]{1,60}", reason) else "")

    @staticmethod
    def scopes(text: str) -> str:
        known = {*CLASSIC.split(), *GRANULAR.split(), "offline_access"}
        others = len(set(text.split()) - known)
        return " ".join(sorted(set(text.split()) & known)) + (f" and {others} other(s)" if others else "")

    def listed(self, access: str) -> list[dict[str, Any]]:
        return self.good(self.http.get("/oauth/token/accessible-resources", headers={"Authorization": f"Bearer {access}"}),
                         "accessible-resources")

    # ---------------------------------------------------------------- the questions
    def run(self, long: bool = False) -> None:
        self.say("Sign-in 1 of 4: the classic scopes, with PKCE")
        try:
            r = self.sign_in(CLASSIC, pkce=True)
            self.say("M-14a the callback on localhost is accepted: yes")
            self.say(f"M-14c a sign-in with PKCE: {self.told(r) if r.status_code != 200 else 200}")
            first = self.good(r, "the token request")
        except NoAnswer as e:
            self.say(f"M-14c with PKCE: not answered: {e}")
            self.say("Sign-in 1 again, without PKCE")
            first = self.good(self.sign_in(CLASSIC), "the token request")
            self.say("M-14a the callback on localhost is accepted: yes")
        self.started = time.monotonic()
        latest = dict(first)
        self._each(lambda: self._shape(first), lambda: self._refused(first), lambda: self._paging(first, latest),
                   lambda: self._refreshes(latest))
        classic = self._requests(latest["access_token"])

        self.say("Sign-in 2 of 4: PKCE with a wrong verifier")
        self._each(lambda: self.say(f"M-14c PKCE with a wrong verifier: "
                                    f"{self.told(self.sign_in(CLASSIC, pkce=True, verifier=secrets.token_urlsafe(48)))}"))

        self.say("Sign-in 3 of 4: the classic and the granular scopes")
        self._each(lambda: self._wider(latest, classic))
        self.say("Sign-in 4 of 4: without read:jira-user")
        self._each(lambda: self._narrower(latest))
        if long:
            self._each(lambda: self._after_an_hour(first, latest))

    def _each(self, *questions: Callable[[], None]) -> None:
        for question in questions:
            try:
                question()
            except NoAnswer as e:
                self.say(f"not answered: {e}")
            except (httpx.HTTPError, KeyError, TypeError, ValueError, OSError) as e:  # its text may hold a value
                self.say(f"not answered: {type(e).__name__}")

    def _shape(self, tokens: dict[str, Any]) -> None:
        self.say(f"M-14b members of the token answer: {', '.join(sorted(k for k in tokens if MEMBER.fullmatch(k)))}; "
                 f"expires_in {int(tokens['expires_in'])}; scope: {self.scopes(str(tokens.get('scope', '')))}")
        sites = self.listed(tokens["access_token"])
        self.say(f"M-14b scopes in accessible-resources: {self.scopes(' '.join(sites[0]['scopes'])) if sites else 'no site'}")
        self.say(f"M-14j the site is listed: {'yes' if sites else 'no'}; its url is the site's address: "
                 f"{'yes' if sites and sites[0]['url'] == self.proxy.url else 'no'}")

    def _refused(self, tokens: dict[str, Any]) -> None:
        good = tokens["access_token"]
        self.say(f"M-14f a good token, 200: {self.told(self.ask(good, 'GET', f'{API}/myself'))}")
        self.say(f"M-14f a made-up token: {self.told(self.ask(MADE_UP, 'GET', f'{API}/myself'))}")
        self.say(f"M-14f a made-up refresh token: {self.told(self.refresh(MADE_UP))}")
        wrong = self.token(grant_type="refresh_token", refresh_token=MADE_UP, client_secret=MADE_UP)
        self.say(f"M-14f a wrong client secret: {self.told(wrong)}")
        self.say(f"M-14f a missing scope: {self.told(self.ask(good, 'GET', f'{AGILE}/board', projectKeyOrId=self.proxy.project))}")

    def _paging(self, first: dict[str, Any], latest: dict[str, Any]) -> None:
        """A page token, then a new access token, then the next page."""
        for number in range(3):
            r = self.ask(first["access_token"], "POST", f"{API}/issue", self.fields(f"Probe: page {number}"))
            if r.status_code != 201:
                raise NoAnswer(f"M-14g, an issue for the pages: {self.told(r)}")
        for _ in range(60):  # a search shows a new issue only after a while
            page = self.good(self.search(first["access_token"], maxResults=1), "M-14g, the first page")
            if page.get("nextPageToken"):
                break
            self.sleep(1)
        else:
            raise NoAnswer("M-14g, the search does not show the new issues")
        latest.update(self.good(self.refresh(first["refresh_token"]), "M-14g, the refresh"))
        old = self.ask(first["access_token"], "GET", f"{API}/myself")
        self.say(f"M-14e the older access token after a refresh: {old.status_code}")
        going_on = self.search(latest["access_token"], maxResults=1, nextPageToken=page["nextPageToken"])
        more = going_on.status_code == 200 and going_on.json()["issues"][0]["id"] != page["issues"][0]["id"]
        self.say(f"M-14g a page token with a new access token: {going_on.status_code}, the next page: {'yes' if more else 'no'}")

    def _refreshes(self, latest: dict[str, Any]) -> None:
        both = [self.refresh(latest["refresh_token"]) for _ in range(2)]
        good = [r.json() for r in both if r.status_code == 200]
        after = [self.refresh(t["refresh_token"]) for t in good]
        self.say(f"M-14d both refreshes with one token: {', '.join(str(r.status_code) for r in both)}; both new refresh tokens "
                 f"work: {', '.join('yes' if r.status_code == 200 else 'no' for r in after)}")
        usable = [r.json() for r in after if r.status_code == 200]
        if not usable:
            raise NoAnswer("no refresh token is left")
        latest.update(usable[-1])

    def _requests(self, access: str) -> dict[str, int]:
        """The requests of the extension, by what they are: status numbers only."""
        key, out = self.proxy.project, {}

        def do(method: str, path: str, body: Any = None, name: str | None = None, **params: str) -> httpx.Response:
            r = self.ask(access, method, path, body, **params)
            out[f"{method} {name or path}"] = r.status_code
            return r

        def one_issue() -> None:
            made = do("POST", f"{API}/issue", self.fields("Probe: scopes"))
            if made.status_code != 201:
                return
            issue, text = made.json()["id"], {"type": "doc", "version": 1, "content": [
                {"type": "paragraph", "content": [{"type": "text", "text": "Probe"}]}]}
            at, name = f"{API}/issue/{issue}", f"{API}/issue/_"
            do("GET", at, name=name)
            do("PUT", at, {"fields": {"summary": "Probe: changed"}}, name=name, notifyUsers="false")
            for sub in ("comment", "worklog", "changelog"):
                do("GET", f"{at}/{sub}", name=f"{name}/{sub}")
            do("POST", f"{at}/comment", {"body": text}, name=f"{name}/comment")
            do("POST", f"{at}/worklog", {"timeSpentSeconds": 60}, name=f"{name}/worklog", notifyUsers="false")
            offered = do("GET", f"{at}/transitions", name=f"{name}/transitions")
            to = offered.json().get("transitions") if offered.status_code == 200 else None
            if to:
                do("POST", f"{at}/transitions", {"transition": {"id": to[0]["id"]}}, name=f"{name}/transitions")
            for fetch in ("issue/bulkfetch", "changelog/bulkfetch"):
                do("POST", f"{API}/{fetch}", {"issueIdsOrKeys": [issue]})
            do("DELETE", at, name=name)

        def lists() -> None:
            for path in ("myself", "serverInfo", "field", "status", "priority/search", "resolution/search", "project/search",
                         "users/search"):
                do("GET", f"{API}/{path}")
            for sub in ("", "/version", "/component", "/statuses"):
                do("GET", f"{API}/project/{key}{sub}", name=f"{API}/project/_{sub}")
            do("GET", f"{API}/mypermissions", permissions="BROWSE_PROJECTS", projectKey=key)
            jql = f"project = {key}"
            do("POST", f"{API}/search/jql", {"jql": jql, "maxResults": 1})
            do("POST", f"{API}/search/approximate-count", {"jql": jql})
            do("POST", f"{API}/jql/parse", {"queries": [jql]}, validation="strict")

        def boards() -> None:
            shown = do("GET", f"{AGILE}/board", projectKeyOrId=key)
            for board in (shown.json().get("values") or [])[:1] if shown.status_code == 200 else []:
                do("GET", f"{AGILE}/board/{board['id']}/sprint", name=f"{AGILE}/board/_/sprint")

        def bulk() -> None:
            do("POST", f"{API}/issue/bulk", {"issueUpdates": [self.fields("Probe: bulk")]})

        self._each(lists, one_issue, bulk, boards)
        return out

    def _wider(self, latest: dict[str, Any], classic: dict[str, int]) -> None:
        wide = self.good(self.sign_in(f"{CLASSIC} {GRANULAR}"), "M-14h, the token request")
        for name, status in self._requests(wide["access_token"]).items():
            self.say(f"M-14h {name}: {classic.get(name, 'not asked')} with the classic scopes, {status} with the granular ones")
        self._disturbed("more", latest)

    def _narrower(self, latest: dict[str, Any]) -> None:
        narrow = self.good(self.sign_in("read:jira-work"), "M-14i, the token request")
        access = narrow["access_token"]
        self.say(f"M-14i without read:jira-user, /myself: {self.told(self.ask(access, 'GET', f'{API}/myself'))}")
        found = self.search(access, maxResults=1, fields=["summary", "reporter", "assignee", "creator"])
        issues = found.json()["issues"] if found.status_code == 200 else []
        self.say(f"M-14i without read:jira-user, a search: {self.told(found)}; the issue names its reporter: "
                 f"{'yes' if issues and issues[0]['fields'].get('reporter') else 'no'}")
        sites = self.listed(access)
        self.say(f"M-14m after a sign-in for read:jira-work alone, the token's scope: {self.scopes(str(narrow.get('scope', '')))}; "
                 f"listed: {self.scopes(' '.join(sites[0]['scopes'])) if sites else 'no site'}")
        made = self.ask(access, "POST", f"{API}/issue", self.fields("Probe: may the narrow login write?"))
        self.say(f"M-14m the narrow login makes an issue: {self.told(made)}")
        self._disturbed("fewer", latest)

    def _disturbed(self, how: str, latest: dict[str, Any]) -> None:
        """What a second consent of the same person does to the first login."""
        old = self.ask(latest["access_token"], "GET", f"{API}/myself").status_code
        r = self.refresh(latest["refresh_token"])
        self.say(f"M-14m the first login after a second one with {how} scopes: its access token {old}, its refresh "
                 f"{r.status_code if r.status_code == 200 else self.told(r)}")
        if r.status_code == 200:
            latest.update(r.json())

    def _after_an_hour(self, first: dict[str, Any], latest: dict[str, Any]) -> None:
        self.say("Waiting until the first access token has ended, a little more than an hour")
        self.sleep(max(0.0, self.started + int(first["expires_in"]) + 60 - time.monotonic()))
        self.say(f"M-14f a token that has ended: {self.told(self.ask(first['access_token'], 'GET', f'{API}/myself'))}")
        self.say(f"J-174 a refresh token used an hour ago: {self.told(self.refresh(first['refresh_token']))}")
        self.say(f"J-174 the newest refresh token after that: {self.told(self.refresh(latest['refresh_token']))}")


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(description="measures what a real sign-in at Atlassian shows")
    p.add_argument("--print", action="store_true", help="print the addresses instead of opening the browser")
    p.add_argument("--long", action="store_true", help="also wait until an access token ends, a little more than an hour")
    args = p.parse_args(argv)
    c = site_credentials()
    missing = [f"JIRA_TEST_{n}" for n in ("CLIENT_ID", "CLIENT_SECRET") if not c[n]]
    if missing:
        raise SystemExit("not set: " + ", ".join(missing))

    def say(line: str) -> None:
        print(line, flush=True)

    def browse(address: str) -> None:
        if args.print or not webbrowser.open(address):
            say(f"Open this address on this computer, sign in as the test user and agree: {address}")

    proxy = Proxy(c["URL"], c["EMAIL"], c["API_TOKEN"], c["PROJECT"], app=(c["CLIENT_ID"], c["CLIENT_SECRET"]),
                  log=lambda _: None)
    left = 0
    try:
        proxy.start()
        try:
            Probe(proxy, say, browse).run(long=args.long)
        except NoAnswer as e:
            say(f"stopped: {e}")
            left = 1
        finally:
            left += proxy.cleanup()
            say("Every issue of this run is deleted" if not left and proxy.complete else "Look for issues that were left")
    except httpx.HTTPError as e:  # its text holds the address of the site
        say(f"the site cannot be reached ({type(e).__name__})")
        left = 1
    finally:
        proxy.close()
    return 1 if left else 0


if __name__ == "__main__":
    sys.exit(main())
