"""Faults that a test orders: {"path": prefix, "method", "times": 1, "skip": 0, "exact": false} and one of

do (changes made before the request is carried out, see changes.py), revoke (the asker's login stops working, from this
request on), issue_errors (ids or keys that an issue/bulkfetch cannot deliver; only a request that asks for one of them counts; with
message), omit (ids or keys that an issue/bulkfetch or changelog/bulkfetch leaves out without saying so; only a request
that asks for one of them counts), status (with headers, message), html, drop ("before" or "after" the request is carried out), cut (bytes of the body that
arrive; with "drop": "after": the answer promises the whole body and the connection closes behind them), set (members of the JSON answer to replace; null removes one), delay_ms.

status and html answer instead of the request; with "after": true it is carried out first, and they replace its answer.

headers without status: they replace those of the answer, which stays as it is (X-AACCOUNTID of another user, or "" for
nobody).

no_date: the answer has no Date header.

Of a create of many: elements (positions that are reported as failed, with element_status, 500 if not given, and message; with
"after": true their issues are made all the same) and reorder (the created issues come in the opposite order). Of an edit:
ignore (it is answered as done and changes nothing).

An issue in a path can be named by key or id, whatever the request uses. "exact": the path alone, not all that begin with it.
"""

from __future__ import annotations

import datetime as dt
import json
import threading
import time
from typing import Any, Callable

from flask import Response

from .changes import check
from .errors import ApiError, error

MEMBERS = {"path", "method", "times", "skip", "status", "headers", "message", "html", "drop", "cut", "set", "delay_ms", "issue_errors", "do", "revoke", "exact", "after", "elements",
           "element_status", "reorder", "ignore", "omit", "no_date", "json"}


class Fault:
    def __init__(self, spec: dict[str, Any]) -> None:
        self.spec = spec

    def instead(self) -> Response | None:
        """The answer if the request is not to be carried out."""
        time.sleep(self.spec.get("delay_ms", 0) / 1000)
        if self.spec.get("drop") == "before":
            return _dropped()
        return None if self.spec.get("after") else self.answer()

    def answer(self) -> Response | None:
        """The status or page that the fault orders."""
        if "html" in self.spec:
            return Response(self.spec["html"], self.spec.get("status", 200), mimetype="text/html")
        if "status" not in self.spec:
            return None
        response = error(self.spec["status"], self.spec.get("message", "Mock fault"))
        if self.spec["status"] == 429:
            reset = dt.datetime.now(dt.timezone.utc) + dt.timedelta(seconds=1)
            response.headers.update({"Retry-After": "1", "RateLimit-Reason": "jira-burst-based", "X-RateLimit-Limit": "25",
                                     "X-RateLimit-Remaining": "0", "X-RateLimit-Reset": reset.strftime("%Y-%m-%dT%H:%M:%SZ")})
        response.headers.update(self.spec.get("headers", {}))
        return response

    def change(self, response: Response) -> Response:
        if self.spec.get("drop") == "after":
            return _cut_off(response, self.spec["cut"]) if "cut" in self.spec else _dropped()
        if self.spec.get("after") and (instead := self.answer()) is not None:
            for name, value in response.headers.items():
                if name.startswith("X-") and name not in instead.headers:
                    instead.headers[name] = value
            return instead
        if "cut" in self.spec:
            response.set_data(response.get_data()[:self.spec["cut"]])
        if "status" not in self.spec and "html" not in self.spec:
            response.headers.update(self.spec.get("headers", {}))
        if "json" in self.spec and response.is_json:  # the whole answer, also one that "set" cannot change: a list
            response.set_data(json.dumps(self.spec["json"]))
        if "set" in self.spec and response.is_json:
            body = response.get_json() | self.spec["set"]
            response.set_data(json.dumps({k: v for k, v in body.items() if v is not None}))
        return response


class Faults:
    def __init__(self, specs: list[dict[str, Any]] | None = None) -> None:
        self.waiting = [{"times": 1, "skip": 0} | s for s in specs or []]
        self.lock = threading.Lock()
        for name in (n for s in self.waiting for n in s if n not in MEMBERS):
            raise ApiError(400, f"unknown member of a fault: '{name}'")
        for spec in self.waiting:
            check(spec.get("do", []))

    def take(self, method: str, path: str, asked: set[str] = frozenset(), by_id: Callable[[str], str] = str) -> Fault | None:
        """The first fault that fits; it is used up after `times` requests. asked: the issues of a bulkfetch, by id and key.
        by_id: the path with its issue named by id."""
        with self.lock:
            for f in self.waiting:
                fits = str.__eq__ if f.get("exact") else str.startswith
                named = fits(path, f["path"]) or fits(by_id(path), by_id(f["path"]))
                if f["times"] <= 0 or not named or f.get("method", method) != method:
                    continue
                if any(n in f and not asked & {str(i).upper() for i in f[n]} for n in ("issue_errors", "omit")):
                    continue
                if f["skip"] > 0:
                    f["skip"] -= 1
                    continue
                f["times"] -= 1
                return Fault(f)
        return None


def _cut_off(response: Response, arrive: int) -> Response:
    """The answer as it is, but the connection closes in the middle of its body."""
    data = response.get_data()

    def stream():
        yield data[:arrive]
        raise ConnectionAbortedError("mock fault: connection dropped")
    out = Response(stream(), response.status_code, response.headers.copy())
    out.headers["Content-Length"] = str(len(data))
    return out


def _dropped() -> Response:
    """Headers that promise a body, then the connection closes (see server.py)."""
    def stream():
        yield b'{"'
        raise ConnectionAbortedError("mock fault: connection dropped")
    response = Response(stream(), mimetype="application/json")
    response.headers["Content-Length"] = "4096"
    return response
