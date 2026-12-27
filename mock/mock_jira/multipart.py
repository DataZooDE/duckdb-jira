"""A multipart/form-data body, read by hand: Jira counts the bytes of a part's head and reads a file name its own way,
and the werkzeug parser shows neither. The proxy of the contract suite reads its uploads with it too."""

from __future__ import annotations

import re
from dataclasses import dataclass

BOUNDARY = re.compile(r"multipart/form-data\s*;.*?\bboundary=(?:\"([^\"]+)\"|([^\s;]+))", re.IGNORECASE)
PARAMETER = re.compile(r";\s*([A-Za-z*-]+)\s*=\s*(\"(?:\\.|[^\"\\])*\"|[^;]*)")


@dataclass(frozen=True)
class Part:
    head: int  # bytes of the header lines with their ends, and of the blank line
    name: str
    filename: str | None  # None: no file name is given
    mime_type: str | None  # None: the part has no Content-Type
    content: bytes


def parts(content_type: str, body: bytes) -> list[Part] | None:
    """None: this is no complete multipart/form-data body."""
    found = BOUNDARY.match(content_type or "")
    if not found:
        return None
    pieces = (b"\r\n" + body).split(b"\r\n--" + (found[1] or found[2]).encode())
    out = []
    for piece in pieces[1:]:
        if piece.startswith(b"--"):
            return out
        rest = piece.partition(b"\r\n")[2]
        end = 0 if rest.startswith(b"\r\n") else rest.find(b"\r\n\r\n") + 2
        if end == 1:  # no blank line
            return None
        head, content = rest[:end + 2], rest[end + 2:]
        out.append(_part(head, content))
    return None


def _part(head: bytes, content: bytes) -> Part:
    headers = {}
    for line in head.decode("utf-8", errors="replace").split("\r\n"):
        name, colon, value = line.partition(":")
        if colon:
            headers.setdefault(name.strip().lower(), value.strip())
    parameters: dict[str, str] = {}
    for name, value in PARAMETER.findall(headers.get("content-disposition", "")):
        if value.startswith('"'):
            value = re.sub(r'\\([\\"])', r"\1", value[1:-1])
        parameters.setdefault(name.lower(), value)  # of two, the first counts
    return Part(len(head), parameters.get("name", ""), parameters.get("filename"), headers.get("content-type"), content)
