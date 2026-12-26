"""contract/login_run.py against the mock, whose tokens live 65 seconds here instead of an hour."""

import os
import subprocess
import sys
from pathlib import Path

from test_login import free_port, server  # noqa: F401  a fixture

CONTRACT = Path(__file__).resolve().parents[1] / "contract"


def test_the_long_run(server, tmp_path):  # noqa: F811
    browser = tmp_path / "xdg-open"  # found like the desktop's; one redirect of the proxy and one of the mock
    browser.write_text("#!/bin/sh\nexec curl --noproxy '*' -sL -o /dev/null \"$1\"\n")
    browser.chmod(0o755)
    port = free_port()
    server.register(port)
    server.configure(oauth={"token_ttl": 65, "leeway": 5})
    code = f"""if 1:
        import sys
        sys.path.insert(0, {str(CONTRACT)!r})
        from proxy import main
        sys.exit(main(["--no-seed", "--max-issues", "20", "--", sys.executable, {str(CONTRACT / "login_run.py")!r}, "--life", "35",
                       "--leeway", "-55", "--port", "{port}"],
                      credentials={{"URL": {server.url!r}, "EMAIL": "admin@example.com", "API_TOKEN": "mock-token",
                                   "PROJECT": "SUP", "CLIENT_ID": "mock-app", "CLIENT_SECRET": "mock-app-secret"}}))"""
    done = subprocess.run([sys.executable, "-c", code], stdout=subprocess.PIPE, stderr=None, text=True, timeout=100,
                          env=os.environ | {"PATH": f"{tmp_path}:{os.environ['PATH']}", "DISPLAY": ":0"})
    print(done.stdout)
    assert done.returncode == 0
    assert "a token that has ended: 401, JSON with code, message, text 'Unauthorized'" in done.stdout
    assert "two refreshes at the same moment: 200" in done.stdout
    assert "the first refresh token now: 403, JSON with error, error_description, error unauthorized_client" in done.stdout
    assert "error access_denied" in done.stdout
    assert "the newest one after that: 200" in done.stdout
    assert "0 step(s) failed" in done.stdout
