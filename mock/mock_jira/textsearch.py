"""The fuzzy word search behind `~`: whole words without their ending, wildcards, quoted phrases; case is ignored."""

from __future__ import annotations

import json
import re
from fnmatch import fnmatchcase

WORD = re.compile(r"[\w*?]+")


def plain(value: str | None) -> str:
    """The text of a summary or of a document."""
    if not value or not value.startswith('{"'):
        return value or ""

    def texts(node):
        if "text" in node:
            yield node["text"]
        for child in node.get("content", []):
            yield from texts(child)
    return " ".join(texts(json.loads(value)))


def stem(word: str) -> str:
    word = word.lower()
    for ending in ("ing", "es", "ed", "s"):
        if word.endswith(ending) and len(word) > len(ending) + 2:
            return word[:-len(ending)]
    return word


def matches(text: str, wanted: str) -> bool:
    words = [stem(w) for w in WORD.findall(text)]
    if phrase := re.fullmatch(r'\s*"(.*)"\s*', wanted):
        parts = [stem(w) for w in WORD.findall(phrase.group(1))]
        return any(words[i:i + len(parts)] == parts for i in range(len(words) - len(parts) + 1))
    lower = [w.lower() for w in WORD.findall(text)]
    return all(any(fnmatchcase(w, part.lower()) for w in lower) if set(part) & {"*", "?"} else stem(part) in words
               for part in WORD.findall(wanted))


def matching_ids(store, source: str, columns: list[str], wanted: str) -> list[int]:
    rows = store.rows(f"SELECT id, {', '.join(columns)} FROM {source}")
    return [r["id"] for r in rows if matches(" ".join(plain(r[c]) for c in columns), wanted)]
