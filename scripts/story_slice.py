#!/usr/bin/env python3
"""Copies the stories for the slice named in test/sql/SLICE, without the parts of other slices.

Stories hold their final text from the start. What needs a later slice stands between `#= from slice N` (or
`#= only slice N`, `#= only slice N-M`) and `#= end`, each on a line of its own, between records. In the copy those
lines and the parts left out are empty, so a line keeps its number (docs/design/duckdb-layer.md, 14). A story of which no
statement is left is not copied. With --any-site neither is one that needs the mock's own data (require-env JIRA_STORY_MOCK).

    scripts/story_slice.py [--slice N] [--any-site] [--src test/sql/stories] [--out build/stories]
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MARK = re.compile(r"#= (?:from slice (\d+)|only slice (\d+)(?:-(\d+))?|(end))")
RECORD = re.compile(r"^(statement|query)\b", re.M)
NEEDS_MOCK = re.compile(r"^require-env JIRA_STORY_MOCK$", re.M)


def cut(text: str, slice_: int, name: str = "story") -> str:
    out: list[str] = []
    part = None  # (line of the mark, whether the part is kept)
    for number, line in enumerate(text.split("\n"), 1):
        if not line.lstrip().startswith("#="):
            out.append(line if part is None or part[1] else "")
            continue
        mark = MARK.fullmatch(line.rstrip())
        first, last = (int(mark[2]), int(mark[3] or mark[2])) if mark and mark[2] else (0, 0)
        if not mark or first > last:
            raise ValueError(f"{name}:{number}: unknown mark")
        if mark[4]:
            if part is None:
                raise ValueError(f"{name}:{number}: '#= end' without a part")
            part = None
        else:
            if part is not None:
                raise ValueError(f"{name}:{number}: a part inside a part")
            part = (number, slice_ >= int(mark[1]) if mark[1] else first <= slice_ <= last)
        out.append("")
    if part is not None:
        raise ValueError(f"{name}:{part[0]}: this part has no '#= end'")
    return "\n".join(out)


def read_slice(file: Path) -> int:
    text = file.read_text().strip()
    if not re.fullmatch(r"[0-9]+", text):
        raise ValueError(f"{file.name} must hold one number, the slice")
    return int(text)


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(description="copy the stories for one slice")
    p.add_argument("--src", type=Path, default=ROOT / "test" / "sql" / "stories")
    p.add_argument("--out", type=Path, default=ROOT / "build" / "stories")
    p.add_argument("--slice-file", type=Path, default=ROOT / "test" / "sql" / "SLICE")
    p.add_argument("--slice", type=int, help="instead of the number in the file")
    p.add_argument("--any-site", action="store_true", help="only stories that hold on any site")
    args = p.parse_args(argv)
    try:
        if args.out.resolve() == args.src.resolve():
            raise ValueError("the copy cannot go into the folder of the stories")
        slice_ = args.slice if args.slice is not None else read_slice(args.slice_file)
        stories = sorted(args.src.glob("*.test"))
        if not stories:
            raise ValueError(f"no story in {args.src}")
        # all of them are read before the first is written: a mistake leaves no half copy
        copies = {s.name: cut(s.read_text(encoding="utf-8"), slice_, s.name) for s in stories}
        copies = {name: text for name, text in copies.items() if RECORD.search(text)}
        if args.any_site:
            copies = {name: text for name, text in copies.items() if not NEEDS_MOCK.search(text)}
        if not copies:
            raise ValueError(f"no story for slice {slice_}")
        args.out.mkdir(parents=True, exist_ok=True)
        for old in args.out.glob("*.test"):
            if old.name not in copies:
                old.unlink()
        for name, text in copies.items():
            (args.out / name).write_text(text, encoding="utf-8")
    except (ValueError, OSError) as e:
        print(f"story_slice: {e}", file=sys.stderr)
        return 1
    print(f"story_slice: {len(copies)} stories for slice {slice_} in {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
