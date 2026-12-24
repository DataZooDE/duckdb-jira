#!/usr/bin/env python3
"""Post-build smoke test: does the shipped artifact load and work?

Everything else in CI runs a DuckDB with the extension linked in. This downloads the official DuckDB CLI of the target
version, installs the built file into it, loads it and calls a function, which is what a user does.

Usage:
    python3 scripts/smoke_test.py <extension_path> <duckdb_version> <arch>

    arch is the DuckDB arch name used by the build matrix, e.g. linux_amd64.
"""

from __future__ import annotations

import os
import platform
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
import zipfile

EXTENSION_NAME = "jira"

# Needs no network and no login. It prints the version that the function reports and the one in the file's footer; both
# come from the same literal, and must agree.
SMOKE_QUERY = (
    "SELECT jira_version() || ' ' || extension_version FROM duckdb_extensions() "
    "WHERE extension_name = 'jira';"
)

# DuckDB 1.x publishes the CLI as `duckdb_cli-<os>-<arch>.zip`. 2.0 renamed
# every asset to `duckdb-cli-<os>-<arch>.tar.gz` (Windows also ships a .zip)
# and dropped the old names, so a 1.x URL 404s for 2.0.1. Both are kept,
# because both lines are built, smoke-tested and shipped.
ARCH_TO_CLI_V1: dict[str, str] = {
    "linux_amd64": "duckdb_cli-linux-amd64.zip",
    "linux_arm64": "duckdb_cli-linux-arm64.zip",
    "linux_amd64_musl": "duckdb_cli-linux-amd64.zip",
    "osx_amd64": "duckdb_cli-osx-universal.zip",
    "osx_arm64": "duckdb_cli-osx-universal.zip",
    "windows_amd64": "duckdb_cli-windows-amd64.zip",
}
ARCH_TO_CLI_V2: dict[str, str] = {
    "linux_amd64": "duckdb-cli-linux-amd64.tar.gz",
    "linux_arm64": "duckdb-cli-linux-arm64.tar.gz",
    "linux_amd64_musl": "duckdb-cli-linux-amd64-musl.tar.gz",
    "linux_arm64_musl": "duckdb-cli-linux-arm64-musl.tar.gz",
    "osx_amd64": "duckdb-cli-osx-amd64.tar.gz",
    "osx_arm64": "duckdb-cli-osx-arm64.tar.gz",
    "windows_amd64": "duckdb-cli-windows-amd64.zip",
}


def _cli_asset(version: str, arch: str) -> str:
    major = version.lstrip("v").split(".", 1)[0]
    table = ARCH_TO_CLI_V1 if major in ("0", "1") else ARCH_TO_CLI_V2
    name = table.get(arch)
    if name is None:
        raise SystemExit(f"Unsupported arch '{arch}' for DuckDB {version}. Supported: {sorted(table)}")
    return name


def _download_duckdb_cli(version: str, arch: str, dest_dir: str) -> str:
    asset = _cli_asset(version, arch)
    url = f"https://github.com/duckdb/duckdb/releases/download/{version}/{asset}"
    archive = os.path.join(dest_dir, asset)

    print(f"Downloading official DuckDB {version} CLI ({arch}):\n  {url}")
    urllib.request.urlretrieve(url, archive)

    if asset.endswith(".zip"):
        with zipfile.ZipFile(archive, "r") as zf:
            members = zf.namelist()
            zf.extractall(dest_dir)
    else:
        with tarfile.open(archive, "r:gz") as tf:
            members = tf.getnames()
            tf.extractall(dest_dir, filter="data")

    bin_name = "duckdb.exe" if platform.system() == "Windows" else "duckdb"
    binary = None
    for root, _dirs, files in os.walk(dest_dir):
        if bin_name in files:
            binary = os.path.join(root, bin_name)
            break
    if binary is None:
        raise SystemExit(
            f"DuckDB binary {bin_name} not found after extracting {asset}\n"
            f"Archive contents: {members}"
        )

    if platform.system() != "Windows":
        os.chmod(binary, 0o755)
    return binary


def _run_sql(duckdb_bin: str, sql: str, home: str) -> subprocess.CompletedProcess:
    # An isolated HOME keeps the developer's real ~/.duckdb untouched, and
    # -unsigned is required because a locally built artifact is not signed.
    env = dict(os.environ)
    env["HOME"] = home
    env["USERPROFILE"] = home
    return subprocess.run(
        [duckdb_bin, "-unsigned", "-noheader", "-list", "-c", sql],
        capture_output=True,
        text=True,
        env=env,
        timeout=300,
    )


def _fail(message: str, proc: subprocess.CompletedProcess | None = None) -> None:
    out = ""
    if proc is not None:
        out = f"\n  exit code : {proc.returncode}\n"
        if proc.stdout:
            out += f"  stdout    : {proc.stdout.strip()}\n"
        if proc.stderr:
            out += f"  stderr    : {proc.stderr.strip()}\n"
    raise SystemExit(f"Smoke test FAILED: {message}{out}")


def run_smoke_test(extension_path: str, duckdb_version: str, arch: str) -> None:
    if not os.path.isfile(extension_path):
        raise SystemExit(f"Smoke test FAILED: artifact not found: {extension_path}")

    # Forward slashes work in DuckDB SQL on every platform, Windows included.
    ext = extension_path.replace("\\", "/")

    with tempfile.TemporaryDirectory() as tmpdir:
        duckdb_bin = _download_duckdb_cli(duckdb_version, arch, tmpdir)
        home = os.path.join(tmpdir, "home")
        os.makedirs(home, exist_ok=True)

        print(
            f"\nSmoke test\n"
            f"  extension : {extension_path}\n"
            f"  duckdb    : {duckdb_version} ({arch})\n"
        )

        # 1. Install -- catches a truncated or wrong-platform artifact.
        print("[1/3] Installing the artifact into a stock CLI")
        proc = _run_sql(duckdb_bin, f"INSTALL '{ext}';", home)
        if proc.returncode != 0:
            _fail("the artifact is not installable on this platform", proc)

        # 2. Load, and confirm DuckDB itself agrees it loaded.
        print("[2/3] Loading and checking duckdb_extensions()")
        proc = _run_sql(
            duckdb_bin,
            f"LOAD {EXTENSION_NAME};\n"
            f"SELECT loaded FROM duckdb_extensions() "
            f"WHERE extension_name = '{EXTENSION_NAME}';",
            home,
        )
        if proc.returncode != 0:
            _fail(f"{EXTENSION_NAME} did not load", proc)
        if "true" not in (proc.stdout or "").lower():
            _fail(
                f"{EXTENSION_NAME} does not report loaded=true. An artifact that "
                f"builds green but will not instantiate is exactly what this "
                f"test exists to catch",
                proc,
            )

        # 3. Call a real function -- loading alone does not prove the registered
        #    functions work.
        print(f"[3/3] Calling a real function:\n      {SMOKE_QUERY}")
        proc = _run_sql(duckdb_bin, f"LOAD {EXTENSION_NAME};\n{SMOKE_QUERY}", home)
        if proc.returncode != 0:
            _fail("the smoke query failed", proc)
        if not (proc.stdout or "").strip():
            _fail("the smoke query returned no output", proc)
        said = proc.stdout.split()
        if len(said) != 2 or said[0] != said[1]:
            _fail("jira_version() and the file's metadata do not name the same version", proc)
        print(f"      -> {proc.stdout.strip()}")

    print(f"\nSmoke test PASSED ({EXTENSION_NAME} on {arch})")


if __name__ == "__main__":
    if len(sys.argv) != 4:
        raise SystemExit(
            f"Usage: {sys.argv[0]} <extension_path> <duckdb_version> <arch>"
        )
    run_smoke_test(
        extension_path=sys.argv[1],
        duckdb_version=sys.argv[2],
        arch=sys.argv[3],
    )
