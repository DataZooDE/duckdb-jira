#!/usr/bin/env python3
"""Copies the stories for the finished slices, which test/sql/SLICE lists, without the parts that need another one.

Stories hold their final text from the start. What needs a slice stands between a mark and `#= end`, each on a line of its
own, between records:

    #= from slice N         slice N is finished
    #= needs slices N M     all of these are finished
    #= only slice N-M       slice N is finished, and M+1, which replaces this part, is not (also `#= only slice N`)

Slices can be finished in another order than their numbers: `1 2 3 4 7`. In the copy the marks and the parts left out are
empty, so a line keeps its number (docs/design/duckdb-layer.md, 14). A story of which no statement is left is not copied.
With --any-site neither is one that needs the mock's own data (require-env JIRA_STORY_MOCK).

    scripts/story_slice.py [--slices N ...] [--any-site] [--src test/sql/stories] [--out build/stories]
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MARK = re.compile(r"#= (?:from slice (\d+)|only slice (\d+)(?:-(\d+))?|needs slices (\d+(?: \d+)+)|(end))")
RECORD = re.compile(r"^(statement|query)\b", re.M)
NEEDS_MOCK = re.compile(r"^require-env JIRA_STORY_MOCK$", re.M)


def is_kept(mark: re.Match[str], slices: set[int]) -> bool:
    if mark[2]:
        return int(mark[2]) in slices and int(mark[3] or mark[2]) + 1 not in slices
    return slices.issuperset(int(n) for n in (mark[1] or mark[4]).split())


def cut(text: str, slices: set[int], name: str = "story") -> str:
    out: list[str] = []
    part = None  # (line of the mark, whether the part is kept)
    for number, line in enumerate(text.split("\n"), 1):
        if not line.lstrip().startswith("#="):
            out.append(line if part is None or part[1] else "")
            continue
        mark = MARK.fullmatch(line.rstrip())
        if not mark or (mark[3] and int(mark[2]) > int(mark[3])):
            raise ValueError(f"{name}:{number}: unknown mark")
        if mark[5]:
            if part is None:
                raise ValueError(f"{name}:{number}: '#= end' without a part")
            part = None
        else:
            if part is not None:
                raise ValueError(f"{name}:{number}: a part inside a part")
            part = (number, is_kept(mark, slices))
        out.append("")
    if part is not None:
        raise ValueError(f"{name}:{part[0]}: this part has no '#= end'")
    return "\n".join(out)


def read_slices(file: Path) -> list[int]:
    text = file.read_text().strip()
    slices = [int(n) for n in text.split(" ")] if re.fullmatch(r"[0-9]+( [0-9]+)*", text) else []
    if not slices or slices != sorted(set(slices)):
        raise ValueError(f"{file.name} must hold the finished slices, such as 1 2 3")
    return slices


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(description="copy the stories for the finished slices")
    p.add_argument("--src", type=Path, default=ROOT / "test" / "sql" / "stories")
    p.add_argument("--out", type=Path, default=ROOT / "build" / "stories")
    p.add_argument("--slice-file", type=Path, default=ROOT / "test" / "sql" / "SLICE")
    p.add_argument("--slices", type=int, nargs="+", help="instead of those in the file")
    p.add_argument("--any-site", action="store_true", help="only stories that hold on any site")
    args = p.parse_args(argv)
    try:
        if args.out.resolve() == args.src.resolve():
            raise ValueError("the copy cannot go into the folder of the stories")
        slices = args.slices or read_slices(args.slice_file)
        named = " ".join(map(str, slices))
        stories = sorted(args.src.glob("*.test"))
        if not stories:
            raise ValueError(f"no story in {args.src}")
        # all of them are read before the first is written: a mistake leaves no half copy
        copies = {s.name: cut(s.read_text(encoding="utf-8"), set(slices), s.name) for s in stories}
        copies = {name: text for name, text in copies.items() if RECORD.search(text)}
        if args.any_site:
            copies = {name: text for name, text in copies.items() if not NEEDS_MOCK.search(text)}
        if not copies:
            raise ValueError(f"no story for slices {named}")
        args.out.mkdir(parents=True, exist_ok=True)
        for old in args.out.glob("*.test"):
            if old.name not in copies:
                old.unlink()
        for name, text in copies.items():
            (args.out / name).write_text(text, encoding="utf-8")
    except (ValueError, OSError) as e:
        print(f"story_slice: {e}", file=sys.stderr)
        return 1
    print(f"story_slice: {len(copies)} stories for slices {named} in {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
