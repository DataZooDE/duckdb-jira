"""INSERT INTO uploads from Python: str and bytes as parameters arrive as they are.

Needs EXT and CLI in the environment, as test_sync.py does. The package duckdb must be of the version of CLI.
"""

from __future__ import annotations

import hashlib
import os
import subprocess

import duckdb
import pytest

from test_sync import Server

TEXT, BYTES = 'Größe \\x41 {"text": "x"}', bytes(range(256))


@pytest.fixture
def server():
    s = Server()
    yield s
    s.close()


@pytest.fixture
def con(server, monkeypatch, tmp_path):
    line = subprocess.run([os.environ["CLI"], "-version"], capture_output=True, text=True, check=True).stdout
    if line.split()[0] != f"v{duckdb.__version__}":
        pytest.skip(f"the extension is for {line.split()[0]}, the package duckdb is {duckdb.__version__}")
    monkeypatch.setenv("DATAZOO_DISABLE_TELEMETRY", "1")
    monkeypatch.setenv("HOME", str(tmp_path))
    con = duckdb.connect(config={"allow_unsigned_extensions": "true"})
    con.execute(f"LOAD '{os.environ['EXT']}'")
    con.execute("SET GLOBAL jira_allow_insecure_loopback = true")
    con.execute(f"CREATE SECRET j (TYPE jira, SITE '{server.url}', EMAIL 'admin@example.com', API_TOKEN 'mock-token')")
    con.execute("ATTACH '' AS j (TYPE jira, SECRET j, READ_ONLY false)")
    yield con
    con.close()


def test_str_is_text_and_bytes_are_bytes(server, con):
    put = "INSERT INTO j.uploads (issue_key, filename, content) VALUES (?, ?, ?)"
    con.execute(put, ["DEV-1", "str", TEXT])
    con.execute(put, ["DEV-1", "bytes", BYTES])
    con.executemany(put, [["DEV-1", "many str", TEXT], ["DEV-1", "many bytes", BYTES]])
    con.execute("INSERT INTO j.uploads (issue_key, filename, content) VALUES ('DEV-1', 'named', $content)", {"content": BYTES})
    there = {f["filename"]: f for f in server.control.get("/__mock/attachments").json() if f["issue"] == "DEV-1"}
    for name, content, kind in (("str", TEXT.encode(), "text/plain"), ("bytes", BYTES, "application/octet-stream"),
                                ("many str", TEXT.encode(), "text/plain"), ("many bytes", BYTES, "application/octet-stream"),
                                ("named", BYTES, "application/octet-stream")):
        assert (there[name]["sha256"], there[name]["mime_type"]) == (hashlib.sha256(content).hexdigest(), kind), name
    rows = con.execute("SELECT filename, content FROM jira_attachment_content('j', 'DEV-1')").fetchall()
    assert dict(rows)["bytes"] == BYTES and dict(rows)["str"] == TEXT.encode()
