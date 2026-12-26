"""Who is asking: Basic with an API token, Bearer, or nobody. A wrong API token is nobody too, as on a real site.
The gateway takes only the tokens of oauth.py."""

from __future__ import annotations

import base64
import binascii
from dataclasses import dataclass, field

from .oauth import Access, OAuth, bearer


@dataclass(frozen=True)
class User:
    name: str  # login, empty for the anonymous user
    account_id: str = ""
    time_zone: str = "UTC"
    hidden_projects: frozenset[str] = frozenset({"DEV", "SUP", "HR", "OLD"})
    sees_restricted: bool = False
    may_delete: bool = False
    administers: bool = False  # Jira, and with it every project
    hidden_issues: frozenset[int] = frozenset()  # that a test hid (changes.py)


ANONYMOUS = User("")
ADMIN = User("admin@example.com", "712020:a0000001", "Europe/Berlin", frozenset(), True, True, True)
AGENT = User("agent@example.com", "712020:a0000002", "America/New_York", frozenset({"HR", "OLD"}))
# The account of the service account (J-187), for Bearer requests only. It sees and may do what the admin may.
SERVICE = User("robot@serviceaccount.example.com", "712020:b0000001", "Europe/Berlin", frozenset(), True, True, True)
SERVICE_NAME = "Nightly Robot"


class BadBearer(Exception):
    pass


@dataclass
class Logins:
    tokens: dict[str, str] = field(default_factory=lambda: {ADMIN.name: "mock-token", AGENT.name: "agent-token"})
    bearer: dict[str, User] = field(default_factory=lambda: {"mock-oauth-token": ADMIN})

    oauth: OAuth = field(default_factory=OAuth)

    def revoke(self, name: str) -> None:
        """Every credential of this user stops working."""
        self.tokens.pop(name, None)
        self.bearer = {token: u for token, u in self.bearer.items() if u.name != name}
        self.oauth.revoke(name)

    def through_gateway(self, header: str | None) -> tuple[User, Access] | None:
        """The user of an access token, or None: the gateway has no anonymous answers."""
        access = self.oauth.access(bearer(header))
        return access and (next(u for u in (ADMIN, AGENT, SERVICE) if u.name == access.user), access)

    def user(self, header: str | None) -> tuple[User, bool]:
        """The user, and whether a login was tried and failed."""
        scheme, _, credential = (header or "").partition(" ")
        if scheme.lower() == "bearer":
            if credential not in self.bearer:
                raise BadBearer
            return self.bearer[credential], False
        if scheme.lower() != "basic":
            return ANONYMOUS, False
        try:
            name, _, token = base64.b64decode(credential, validate=True).decode().partition(":")
        except (binascii.Error, UnicodeDecodeError):
            return ANONYMOUS, True
        if self.tokens.get(name) != token:
            return ANONYMOUS, True
        return next(u for u in (ADMIN, AGENT) if u.name == name), False
