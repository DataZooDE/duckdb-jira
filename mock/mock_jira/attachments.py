"""Files of issues (J-193 to J-202): upload, download, metadata and the settings."""

from __future__ import annotations

import json
import re
from urllib.parse import quote

from flask import Flask, Response, g, jsonify, request

from . import changes, notify
from .errors import ApiError
from .metadata import API
from .multipart import Part, parts
from .payload import issue_of

MAX_HEAD = 512  # bytes of a part's head (J-199)
MAX_FILES = 20  # of one upload (J-200)
MAX_NAME = 255  # characters
REPLACED = re.compile(r'[/\\<>:|?*"]')
ELSEWHERE = "https://media.example.invalid"  # where a download is sent to: a client that follows finds nothing


def register(app: Flask, site) -> None:
    store = site.store

    def problem(status: int, title: str, detail: str) -> Response:
        body = {"type": "about:blank", "title": title, "status": status, "detail": detail, "instance": request.path}
        return Response(json.dumps(body), status, content_type="application/problem+json")

    def too_large() -> Response:
        return problem(413, "Payload Too Large", "Maximum upload size exceeded")

    def words(status: int, text: str) -> Response:
        """Observed: a sentence that says it is JSON."""
        return Response(text, status, content_type="application/json;charset=UTF-8")

    @app.post(f"{API}/issue/<id_or_key>/attachments")
    def upload(id_or_key: str) -> Response:
        if request.headers.get("X-Atlassian-Token") != "no-check":  # J-198
            return words(404, "XSRF check failed")
        row = issue_of(store, id_or_key)
        if not site.control.attachments_enabled:  # not measured
            raise ApiError(403, "Mock: attachments are disabled.")
        sent = parts(request.headers.get("Content-Type", ""), request.get_data()) or []
        if any(p.head > MAX_HEAD for p in sent):
            return too_large()
        files: list[Part] = [p for p in sent if p.name == "file" and p.filename is not None]
        if len(files) > MAX_FILES:
            return too_large()
        if not files:
            return problem(400, "Bad Request", "Required part 'file' is not present.")
        if g.strict and any(p.name != "file" for p in sent):
            raise ApiError(400, "mock strict mode: the parts of an upload are named 'file'")
        names = [REPLACED.sub("_", p.filename) for p in files]
        for name in names:
            if len(name) > MAX_NAME:
                return words(400, f"Got error while saving attachment: File Name length: {len(name)} exceeds max allowed "
                                  f"length: {MAX_NAME}")
        if any(len(p.content) > site.control.upload_limit for p in files):
            return too_large()
        with store.lock:
            made = [changes.add_file(store, row["id"], name, p.content, p.mime_type, g.user.account_id, history=True)
                    for name, p in zip(names, files)]
        notify.mail(site.control, "attachment", row)  # there is no way to be silent
        return jsonify([g.render.file(changes.file_of(store, i)) for i in made])

    def seen(file_id: str) -> dict:
        """The file, if the user may browse its issue."""
        row = changes.file_of(store, file_id)
        if row is None or store.issue(g.user, str(row["issue_id"])) is None:
            raise ApiError(404, f"The attachment with id '{file_id}' does not exist")
        return row

    @app.get(f"{API}/attachment/meta")
    def settings() -> Response:
        return jsonify({"enabled": site.control.attachments_enabled, "uploadLimit": site.control.upload_limit})

    @app.get(f"{API}/attachment/<file_id>")
    def metadata_of(file_id: str) -> Response:
        out = g.render.file(seen(file_id))  # not its issue (J-196)
        return jsonify(out | {"id": int(out["id"])})  # a number here, as documented; a text in the field

    @app.get(f"{API}/attachment/content/<file_id>")
    def content(file_id: str) -> Response:
        if g.login_failed:  # J-194
            raise ApiError(403, f"You do not have permission to view attachment with id: {file_id}")
        row = seen(file_id)
        if request.args.get("redirect") != "false":
            return Response(status=303, headers={"Location": f"{ELSEWHERE}/file/{row['id']}/binary"})
        data = changes.bytes_of(store, row["id"])
        headers = {"Accept-Ranges": "bytes",
                   "Content-Disposition": "attachment; filename*=UTF-8''" + quote(row["filename"], safe="")}
        status, wanted = 200, byte_range(request.headers.get("Range"), len(data))
        if wanted == ():
            return Response(status=416, headers={"Content-Range": f"bytes */{len(data)}"})
        if wanted:
            first, last = wanted
            headers["Content-Range"] = f"bytes {first}-{last}/{len(data)}"
            status, data = 206, data[first:last + 1]
        kind = row["mime_type"] or "application/octet-stream"
        if status == 200 and kind.startswith("text/") and "gzip" in request.headers.get("Accept-Encoding", ""):
            headers["Content-Encoding"] = "gzip"  # server.py packs it, so that a fault cuts the text and not the packed bytes
        return Response(data, status, headers, content_type=kind)


def byte_range(asked: str | None, size: int) -> tuple | None:
    """One range of a Range header as (first, last); (): none of the file is in it; None: the whole file is answered."""
    found = re.fullmatch(r"bytes=(\d*)-(\d*)", asked or "")
    if not found or found.groups() == ("", ""):
        return None
    start, end = found.groups()
    if not start:
        first, last = max(0, size - int(end)), size - 1
    else:
        first, last = int(start), min(int(end), size - 1) if end else size - 1
        if end and int(end) < first:
            return None
    return (first, last) if first <= last and first < size else ()
