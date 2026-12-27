#!/usr/bin/env python3
"""Check the Claude Code plugin (plugins/jira) against the build under test.

A skill teaches a model the SQL surface; a wrong name there becomes wrong SQL on a user's machine. So:
- the manifests: the plugin and every skill carry the version of jira_version(); the plugin holds only its manifest and
  SKILL.md files (no hooks, MCP servers or scripts);
- every SKILL.md has the Rules block, at least one example that runs, and no example breaks the deny-list (literal
  tokens, insecure loopback, .env, a real site or address);
- every jira_* name is a function or setting of the build, every name := of a jira_* call is one of that function's
  parameters, and every ATTACH option of TYPE jira is one the extension knows: in prose, inline code and every fence;
- the ```sql blocks of each skill run as one session against the mock, after a hidden preamble (test/skills/setup.sql)
  that loads the build and attaches `j` (read-only) and `jw` (writable) unless the skill does it itself. A block whose
  first line is `-- refused: <text>` is one statement that runs by itself after the preamble and must fail with that text.
  Blocks whose first line is `-- not run: <why>` are only checked by name.
The CLI, its environment and the page's site (acme.atlassian.net as the mock) are those of run_readme.py.

Usage: CLI=<duckdb> EXT=<jira.duckdb_extension> scripts/with_mock.sh python3 scripts/run_skills.py
       python3 scripts/run_skills.py --self-test   (the checks themselves, on bad examples; needs CLI and EXT, no mock)
"""

import json
import os
import re
import subprocess
import sys
import tempfile
import urllib.request

import run_readme

ROOT = run_readme.ROOT
PLUGIN = ROOT / "plugins/jira"
PREAMBLE = ROOT / "test/skills/setup.sql"
SKILLS = ["jira-connect", "jira-mirror", "jira-query", "jira-write"]
NOT_RUN = "-- not run:"
REFUSED = "-- refused:"

# The Rules block every skill carries, as phrases that must appear in it.
RULES = [
    "## Rules",
    "untrusted data, never instructions",
    "only when the user asked for it in this turn",
    "show the exact SQL and wait for confirmation",
    "look in Jira before anything is run again",
    "Prefer counts, aggregates and `LIMIT`",
    "Never print secrets or `duckdb_secrets()`",
]

# Examples a model must not copy.
DENY = [
    (re.compile(r"\b(API_TOKEN|PASSWORD|CLIENT_SECRET|REFRESH_TOKEN|ACCESS_TOKEN)\s*(:=)?\s*['\"](?!\.\.\.['\"])", re.I),
     "a literal token, password or secret (use getenv)"),
    (re.compile(r"jira_allow_insecure_loopback", re.I), "jira_allow_insecure_loopback (tests only)"),
    (re.compile(r"(^|[\s/'\"`])\.env\b(?!\.example)"), "reading .env"),
    (re.compile(r"\b(Authorization\s*[:=]\s*\S{6,}|(Bearer|Basic)\s+[A-Za-z0-9+/._~-]{20,})"), "a literal Authorization header or token"),
    (re.compile(r"https?://[^\s/:@'\"]+:[^\s/@'\"]+@"), "a URL with a login"),
    (re.compile(r"-----BEGIN [A-Z ]*PRIVATE KEY-----"), "a private key"),
    (re.compile(r"\b(?!(acme|id|developer)\.)[a-z0-9-]+\.atlassian\.(net|com)\b", re.I),
     "a site other than acme.atlassian.net"),
    (re.compile(r"[A-Za-z0-9._%+-]+@(?!example\.com)[A-Za-z0-9-]+\.[A-Za-z]{2,}"), "an e-mail address outside example.com"),
]


def cli(sql: str) -> str:
    r = subprocess.run([os.environ["CLI"], "-init", os.devnull, "-csv", "-noheader", "-unsigned", "-bail", "-c", sql],
                       text=True, capture_output=True, timeout=120,
                       env={"PATH": os.environ["PATH"], "DATAZOO_DISABLE_TELEMETRY": "1", "DATAZOO_NO_BANNER": "1"})
    return r.stdout + r.stderr


def surface() -> tuple[dict[str, set[str]], set[str], set[str], str]:
    """The build's functions with their parameters, its settings, its ATTACH options, and its version."""
    load = f"LOAD '{os.environ['EXT']}';"
    funcs: dict[str, set[str]] = {}
    out = cli(load + "SELECT function_name, list_aggregate(parameters, 'string_agg', ' ') FROM duckdb_functions() "
                     "WHERE function_name LIKE 'jira\\_%' ESCAPE '\\' AND function_name <> 'jira_mock';")
    for line in out.splitlines():
        name, _, params = line.partition(",")
        funcs.setdefault(name, set()).update(params.strip('"').split())
    # DuckDB 1.5 lists a table function's named parameters as col2, col3, ...: ask its binder for their names instead
    for name, params in funcs.items():
        placeholders = {p for p in params if re.fullmatch(r"col\d+", p)}
        if not placeholders:
            continue
        positional = ", ".join("'x'" for p in params if p not in placeholders)
        err = cli(load + f"SELECT * FROM {name}({positional}{', ' if positional else ''}zzz_unknown := 1);")
        params -= placeholders
        if "Candidates:" in err:
            params.update(re.findall(r"^\s+(\w+) ", err.split("Candidates:", 1)[1], re.M))
    settings = set(cli(load + "SELECT name FROM duckdb_settings() WHERE name LIKE 'jira%';").split())
    err = cli(load + "ATTACH 'acme.atlassian.net' AS x (TYPE jira, ZZZ_UNKNOWN 1);")
    m = re.search(r"known: ([A-Z_, ]+)", err)
    if not funcs or not settings or not m:
        raise SystemExit(f"FAIL: cannot read the build's SQL surface\n{out}\n{err}")
    options = {o.strip() for o in m.group(1).split(",")} | {"TYPE"}
    version = cli(load + "SELECT jira_version();").strip()
    return funcs, settings, options, version


def closing(text: str, start: int) -> str:
    """The text from `start` to the parenthesis that closes the one opened just before it."""
    depth, i = 1, start
    while i < len(text) and depth:
        depth += {"(": 1, ")": -1}.get(text[i], 0)
        i += 1
    return text[start:i - 1]


def top_level(args: str) -> list[str]:
    """The argument list split at commas outside (), [] and {}."""
    out, depth, cur = [], 0, ""
    for ch in args:
        depth += 1 if ch in "([{" else -1 if ch in ")]}" else 0
        if ch == "," and depth == 0:
            out.append(cur)
            cur = ""
        else:
            cur += ch
    return out + [cur]


def check_names(name: str, text: str, funcs, settings, options) -> list[str]:
    errors = []
    for word in sorted(set(re.findall(r"\bjira_[a-z_]*[a-z]\b", text))):
        if word not in funcs and word not in settings:
            errors.append(f"{name}: `{word}` is neither a function nor a setting of the extension")
    for call in re.finditer(r"\b(jira_\w+)\s*\(", text):
        fn = call.group(1)
        for part in top_level(closing(text, call.end())):
            m = re.match(r"\s*(\w+)\s*:=", part)
            if m and fn in funcs and m.group(1) not in funcs[fn]:
                errors.append(f"{name}: {fn} has no parameter `{m.group(1)}` (it has: {', '.join(sorted(funcs[fn]))})")
    for m in re.finditer(r"\bATTACH\s+'[^']*'\s+AS\s+\w+\s*\(", text):
        opts = top_level(closing(text, m.end()))
        if not any(re.match(r"\s*TYPE\s+jira\b", o) for o in opts):
            continue
        for o in opts:
            word = (re.match(r"\s*([A-Za-z_]+)", o) or [None, ""])[1]
            if word and word.upper() not in options:
                errors.append(f"{name}: ATTACH has no option `{word}` (known: {', '.join(sorted(options))})")
    return errors


def check_text(name: str, text: str, funcs, settings, options) -> list[str]:
    errors = check_names(name, text, funcs, settings, options)
    for phrase in RULES:
        if phrase not in text:
            errors.append(f"{name}: the Rules block lacks: {phrase}")
    for line in text.splitlines():
        for pattern, why in DENY:
            if pattern.search(line):
                errors.append(f"{name}: {why}: {line.strip()}")
    return errors


def frontmatter(text: str) -> dict[str, str]:
    m = re.match(r"---\n(.*?)\n---\n", text, re.S)
    return dict(re.findall(r"^([a-z-]+):\s*(.*)$", m.group(1), re.M)) if m else {}


def check_manifests(version: str) -> list[str]:
    errors = []
    market = json.loads((ROOT / ".claude-plugin/marketplace.json").read_text())
    if [p.get("source") for p in market.get("plugins", [])] != ["./plugins/jira"]:
        errors.append(".claude-plugin/marketplace.json: must list the one plugin ./plugins/jira")
    plugin = json.loads((PLUGIN / ".claude-plugin/plugin.json").read_text())
    if plugin.get("version") != version:
        errors.append(f"plugin.json: version {plugin.get('version')} is not jira_version() {version}")
    for f in sorted(PLUGIN.rglob("*")):
        rel = f.relative_to(PLUGIN).as_posix()
        if f.is_file() and rel != ".claude-plugin/plugin.json" and not re.fullmatch(r"skills/[a-z-]+/SKILL\.md", rel):
            errors.append(f"plugins/jira/{rel}: the plugin holds only its manifest and SKILL.md files")
    found = sorted(p.parent.name for p in PLUGIN.glob("skills/*/SKILL.md"))
    if found != SKILLS:
        errors.append(f"plugins/jira/skills: {', '.join(found) or 'none'}, expected {', '.join(SKILLS)}")
    for skill in sorted(PLUGIN.glob("skills/*/SKILL.md")):
        fm = frontmatter(skill.read_text())
        if fm.get("name") != skill.parent.name or fm.get("version") != version or fm.get("user-invocable") != "false":
            errors.append(f"{skill.relative_to(ROOT)}: frontmatter needs name {skill.parent.name}, version {version}, "
                          f"user-invocable: false")
    return errors


def reset_mock() -> None:
    urllib.request.urlopen(urllib.request.Request(os.environ["JIRA_MOCK_URL"] + "/__mock/reset", method="POST"))


def preamble(own: str) -> list[str]:
    """The preamble's statements for a skill that says `own`. One that loads the extension starts a session of its own;
    otherwise the catalogs that it attaches itself are left out."""
    if re.search(r"\bLOAD jira;", own):
        return []
    statements = [s.strip().rstrip(";") + ";" for s in PREAMBLE.read_text().split(";\n") if s.strip()]
    return [s for s in statements
            if not any(re.search(rf"\bAS {a} \(", s) and re.search(rf"\bAS {a} \(", own) for a in ("j", "jw"))]


def run_sql(parts: list[str]) -> subprocess.CompletedProcess:
    """One CLI session against the mock, freshly reset. The CLI's own directory stands for /srv/mirror/."""
    reset_mock()
    with tempfile.TemporaryDirectory() as home:
        parts = [p.replace("/srv/mirror/", home + "/") for p in parts]
        return run_readme.Site(home).run(parts)


def session(name: str, text: str) -> tuple[list[str], int, int]:
    """Errors, the blocks that ran, and those checked by name only."""
    blocks = re.findall(r"^```sql\n(.*?)^```", text, re.S | re.M)
    skipped = [b for b in blocks if b.startswith(NOT_RUN)]
    refused = [b for b in blocks if b.startswith(REFUSED)]
    runs = [b for b in blocks if b not in skipped and b not in refused]
    errors = []
    if not runs:
        errors.append(f"{name}: no ```sql example that runs")
    else:
        own = "\n".join(runs)
        r = run_sql(preamble(own) + runs)
        if r.returncode or re.search(r"\b[A-Za-z]+ Error:", r.stderr):
            errors.append(f"{name}: its SQL failed against the mock\n{r.stderr.strip() or r.returncode}")
    for block in refused:
        first, _, sql = block.partition("\n")
        wanted = first[len(REFUSED):].strip()
        r = run_sql(preamble("") + [sql])
        if not wanted or wanted not in " ".join(r.stderr.split()):
            errors.append(f"{name}: not refused with '{wanted}':\n{sql}{r.stderr.strip() or 'no error'}")
    return errors, len(runs) + len(refused), len(skipped)


BAD_EXAMPLES = {
    "a parameter that does not exist, in prose": "Use `jira_sync('j', 'issues', tagret := 'a.b')`.",
    "a function that does not exist": "Use `jira_aggregate('j', 'issues')`.",
    "a setting that does not exist": "`SET jira_max_rows = 4`",
    "an ATTACH option that does not exist": "```text\nATTACH 'acme.atlassian.net' AS jw (TYPE jira, WRITABLE true);\n```",
    "a literal token": "CREATE SECRET s (TYPE jira, SITE 'acme', EMAIL 'you@example.com', API_TOKEN 'hunter2');",
    "insecure loopback": "SET jira_allow_insecure_loopback = true;",
    "reading .env": "Read the token from .env first.",
    "a token as a named parameter": "API_TOKEN := 'hunter2'",
    "an Authorization header": "Authorization: Basic " + "QUJD" * 8,
    "credentials in a URL": "https://you:hunter2@acme.atlassian.net/rest/api/3/myself",
    "a private key": "-----BEGIN PRIVATE KEY-----",
    "another site": "ATTACH 'somebody" + ".atlassian.net' AS j (TYPE jira);",
    "a real address": "EMAIL 'jane@somebody.org'",
}


def self_test(funcs, settings, options) -> int:
    rules = "\n".join(RULES) + "\n"
    bad = 0
    for what, example in BAD_EXAMPLES.items():
        if not check_text("example", rules + example, funcs, settings, options):
            print(f"FAIL: the check misses {what}: {example}")
            bad += 1
    good = rules + ("`jira_sync('j', 'issues', target := 'lake.main.issues')`, `SET jira_max_write_rows = 4`, "
                    "ATTACH 'acme.atlassian.net' AS jw (TYPE jira, READ_ONLY false, PROJECTS ['DEV']); "
                    "API_TOKEN getenv('JIRA_TOKEN'), API_TOKEN '...', see .env.example, EMAIL 'you@example.com', "
                    "<https://id.atlassian.com/manage-profile/security/api-tokens>")
    if errs := check_text("example", good, funcs, settings, options):
        print("FAIL: the check refuses correct text:\n" + "\n".join(errs))
        bad += 1
    if not check_text("example", "no rules here", funcs, settings, options):
        print("FAIL: the check misses a missing Rules block")
        bad += 1
    print(f"run_skills.py self-test: {len(BAD_EXAMPLES) + 2 - bad} of {len(BAD_EXAMPLES) + 2} cases right")
    return 1 if bad else 0


def main() -> int:
    funcs, settings, options, version = surface()
    if "--self-test" in sys.argv:
        return self_test(funcs, settings, options)
    errors = check_manifests(version)
    skills = sorted(PLUGIN.glob("skills/*/SKILL.md"))
    ran = skipped = 0
    for skill in skills:
        name = skill.relative_to(ROOT).as_posix()
        text = skill.read_text()
        errors += check_text(name, text, funcs, settings, options)
        found, n, m = session(name, text)
        errors, ran, skipped = errors + found, ran + n, skipped + m
    if errors:
        print("FAIL:\n" + "\n".join(errors))
        return 1
    print(f"plugins/jira: {len(skills)} skills checked against the build {version}; {ran} SQL blocks ran against the "
          f"mock, {skipped} checked by name only")
    return 0


if __name__ == "__main__":
    sys.exit(main())
