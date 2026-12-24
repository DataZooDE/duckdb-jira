"""Run the mock: `uv run mock-jira --port 8098`."""

import argparse

from .app import DATA, create_app
from .server import serve


def main() -> None:
    p = argparse.ArgumentParser(description="Jira Cloud REST API mock")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=8098)
    p.add_argument("--data", choices=sorted(DATA), default="default",
                   help="the site to serve: the tests' one, or the complaints and bugs of examples/support-to-development")
    args = p.parse_args()
    serve(create_app(args.data), args.host, args.port).serve_forever()


if __name__ == "__main__":
    main()
