"""Files of issues (J-193 to J-202): upload, the field `attachment`, download, limits, JQL and the gateway."""

import base64
import hashlib
import time

import httpx
import pytest

from conftest import ADMIN, AGENT, API
from test_oauth import ONE, login

BOUNDARY = "mock-boundary"
MEMBERS = {"self", "id", "filename", "author", "created", "size", "mimeType", "content"}
ADMIN_ID = "712020:a0000001"
RESTRICTED = "SUP-11"


def part(written: str, content: bytes = b"x", mime: str | None = "text/plain", name: str = "file") -> bytes:
    """One part; `written` is what stands between the quotes of filename, so escapes are the test's own."""
    head = f'Content-Disposition: form-data; name="{name}"; filename="{written}"\r\n'
    head += f"Content-Type: {mime}\r\n" if mime else ""
    return head.encode() + b"\r\n" + content


def send(client, key: str, *parts: bytes, check: str | None = "no-check", prefix: str = "") -> httpx.Response:
    body = b"".join(f"--{BOUNDARY}\r\n".encode() + p + b"\r\n" for p in parts) + f"--{BOUNDARY}--\r\n".encode()
    headers = {"Content-Type": f"multipart/form-data; boundary={BOUNDARY}"}
    if check:
        headers["X-Atlassian-Token"] = check
    return client.post(f"{prefix}{API}/issue/{key}/attachments", content=body, headers=headers)


def upload(client, key: str, *parts: bytes) -> list[dict]:
    r = send(client, key, *parts)
    assert r.status_code == 200, f"{r.status_code} {r.text}"
    return r.json()


def by_id(files: list[dict]) -> list[dict]:
    """Those of one request come in any order."""
    return sorted(files, key=lambda f: int(f["id"]))


def files(client, key: str) -> list[dict]:
    return by_id(client.get(f"{API}/issue/{key}", params={"fields": "attachment"}).json()["fields"]["attachment"])


def fresh(client) -> str:
    r = client.post(f"{API}/issue", json={"fields": {"project": {"key": "SUP"}, "issuetype": {"name": "Task"},
                                                     "summary": "files"}})
    return r.json()["key"]


def updated(client, key: str) -> str:
    return client.get(f"{API}/issue/{key}").json()["fields"]["updated"]


def bytes_of(client, file_id: str, **headers) -> httpx.Response:
    return client.get(f"{API}/attachment/content/{file_id}", params={"redirect": "false"}, headers=headers)


def problem(r: httpx.Response, status: int, title: str, detail: str) -> None:
    assert (r.status_code, r.headers["Content-Type"]) == (status, "application/problem+json"), r.text
    assert r.json() == {"type": "about:blank", "title": title, "status": status, "detail": detail,
                        "instance": r.request.url.path}


def too_large(r: httpx.Response) -> None:
    problem(r, 413, "Payload Too Large", "Maximum upload size exceeded")


# ------------------------------------------------------------------ what a test can set up
def test_a_control_adds_a_file_with_content(client, mock):
    key = fresh(client)
    mock.post("/change", json=[
        {"add_attachment": key, "filename": "a.txt", "content": "Grüße", "mime_type": "text/plain",
         "author": "712020:a0000002"},
        {"add_attachment": key, "filename": "b.bin", "content_base64": base64.b64encode(b"\x00\xff").decode()},
    ]).raise_for_status()
    one, two = (f for f in mock.get("/attachments").json() if f["issue"] == key)
    assert (one["filename"], one["size"], one["mime_type"]) == ("a.txt", 7, "text/plain")
    assert one["sha256"] == hashlib.sha256("Grüße".encode()).hexdigest()
    assert (two["size"], two["mime_type"], two["sha256"]) == (2, None, hashlib.sha256(b"\x00\xff").hexdigest())
    first, second = files(client, key)
    assert first["author"]["accountId"] == "712020:a0000002" and second["author"]["accountId"] == ADMIN_ID
    assert bytes_of(client, second["id"]).content == b"\x00\xff"


# ------------------------------------------------------------------ upload
@pytest.mark.assumption("J-197")
def test_an_upload_answers_a_list_of_the_new_files(client, mock):
    key = fresh(client)
    before = updated(client, key)
    mock.delete("/mails")
    time.sleep(0.01)
    made = upload(client, key, part("a.csv", b"a;b\n", "text/csv"), part("b.txt", b"two"))
    assert [(f["filename"], f["size"], f["mimeType"]) for f in made] == [("a.csv", 4, "text/csv"), ("b.txt", 3, "text/plain")]
    assert set(made[0]) == MEMBERS and made[0]["author"]["accountId"] == ADMIN_ID
    assert files(client, key) == made
    assert updated(client, key) > before
    log = client.get(f"{API}/issue/{key}/changelog").json()["values"]
    assert [h["items"] for h in log] == [[{"field": "Attachment", "fieldtype": "jira", "fieldId": "attachment", "from": None,
                                           "fromString": None, "to": f["id"], "toString": f["filename"]}] for f in made]
    assert [(m["issue"], m["what"]) for m in mock.get("/mails").json()] == [(key, "attachment")]


@pytest.mark.assumption("J-197")
def test_the_same_name_again_makes_a_second_file(client):
    key = fresh(client)
    upload(client, key, part("a.txt", b"1"))
    upload(client, key, part("a.txt", b"2"))
    first, second = files(client, key)
    assert int(first["id"]) < int(second["id"]) and first["filename"] == second["filename"] == "a.txt"
    assert [bytes_of(client, f["id"]).content for f in (first, second)] == [b"1", b"2"]


@pytest.mark.assumption("J-198")
@pytest.mark.parametrize("check", [None, "nocheck"])
def test_without_the_header_it_is_a_404_that_is_not_json(client, check):
    key = fresh(client)
    r = send(client, key, part("a.txt"), check=check)
    assert r.status_code == 404 and r.headers["Content-Type"].startswith("application/json")
    with pytest.raises(ValueError):
        r.json()
    assert files(client, key) == []


def test_a_missing_issue_is_a_404_in_jiras_form(client, agent):
    for who, key in ((client, "SUP-999"), (agent, RESTRICTED)):
        r = send(who, key, part("a.txt"))
        assert (r.status_code, r.json()["errorMessages"]) == (404, ["Issue does not exist or you do not have permission to see it."])


def head_of(written: str, mime: str | None) -> int:
    """The bytes that Jira counts: the header lines with their ends, and the blank line."""
    return len(part(written, b"", mime))


@pytest.mark.assumption("J-199")
@pytest.mark.parametrize("mime", ["text/plain", None])
def test_the_head_of_a_part_holds_512_bytes(client, mime):
    key = fresh(client)
    room = 512 - head_of("", mime)
    name = "ü" * 200 + "a" * (room - 400)
    assert head_of(name, mime) == 512
    assert upload(client, key, part(name, mime=mime))[0]["filename"] == name
    r = send(client, key, part(name + "a", mime=mime))
    too_large(r)
    assert r.headers["X-AACCOUNTID"] == ADMIN_ID
    assert len(files(client, key)) == 1


@pytest.mark.assumption("J-199")
def test_a_name_holds_255_characters(client):
    key = fresh(client)
    assert upload(client, key, part("a" * 255))[0]["filename"] == "a" * 255
    assert upload(client, key, part("😀" * 105, mime=None))[0]["filename"] == "😀" * 105
    r = send(client, key, part("a" * 256))
    assert (r.status_code, r.text) == (400, "Got error while saving attachment: File Name length: 256 exceeds max allowed "
                                            "length: 255")
    assert r.headers["Content-Type"].startswith("application/json") and r.headers["X-AACCOUNTID"] == ADMIN_ID
    assert len(files(client, key)) == 2


@pytest.mark.assumption("J-199")
@pytest.mark.parametrize("written, stored", [
    ("a/b<c>d:e|f?g*h.txt", "a_b_c_d_e_f_g_h.txt"),
    (r"a\"b.txt", "a_b.txt"), (r"a\\b.txt", "a_b.txt"), (r"a\b.txt", "a_b.txt"),
    ("R&D, 'x';%22 \tü😀..txt", "R&D, 'x';%22 \tü😀..txt"),
])
def test_which_characters_of_a_name_are_replaced(client, written, stored):
    key = fresh(client)
    assert upload(client, key, part(written))[0]["filename"] == stored


@pytest.mark.assumption("J-199")
def test_an_empty_name_is_taken_and_of_two_names_the_first_counts(client):
    key = fresh(client)
    assert upload(client, key, part(""))[0]["filename"] == ""
    assert upload(client, key, part('x.pdf"; filename="evil.html'))[0]["filename"] == "x.pdf"


@pytest.mark.assumption("J-199")
@pytest.mark.parametrize("parts", [
    [], [b'Content-Disposition: form-data; name="file"\r\n\r\nx'], [part("a.txt", name="other")]], ids=["none", "no name", "other"])
def test_an_upload_without_a_file(client, parts):
    r = send(client, fresh(client), *parts)
    problem(r, 400, "Bad Request", "Required part 'file' is not present.")


@pytest.mark.assumption("J-200")
def test_an_empty_file_and_twenty_files_are_taken_and_more_are_not(client):
    key = fresh(client)
    assert upload(client, key, part("empty", b""))[0]["size"] == 0
    assert len(upload(client, key, *(part(f"{n}.txt") for n in range(20)))) == 20
    too_large(send(client, key, *(part(f"{n}.txt") for n in range(21))))
    assert len(files(client, key)) == 21


def test_the_bytes_arrive_as_they_are(client):
    key = fresh(client)
    data = bytes(range(256)) + b"\r\n--" + BOUNDARY.encode()[:5] + b"\r\n\r\n"
    (made,) = upload(client, key, part("raw.bin", data, "application/octet-stream"))
    assert bytes_of(client, made["id"]).content == data
    r = client.post(f"{API}/issue/{key}/attachments", files={"file": ("h.txt", data)},
                    headers={"X-Atlassian-Token": "no-check"})
    assert bytes_of(client, r.json()[0]["id"]).content == data


@pytest.mark.assumption("J-199")
def test_a_part_without_a_type_has_none(client):
    key = fresh(client)
    (made,) = upload(client, key, part("a.csv", mime=None))
    assert set(made) == MEMBERS - {"mimeType"}
    assert files(client, key) == [made]
    assert bytes_of(client, made["id"]).headers["Content-Type"] == "application/octet-stream"


@pytest.mark.assumption("J-201")
def test_the_limit_and_the_switch_are_settings(client, mock):
    key = fresh(client)
    assert client.get(f"{API}/attachment/meta").json() == {"enabled": True, "uploadLimit": 1073741824}
    mock.post("/config", json={"upload_limit": 4}).raise_for_status()
    assert client.get(f"{API}/attachment/meta").json() == {"enabled": True, "uploadLimit": 4}
    upload(client, key, part("a", b"1234"))
    too_large(send(client, key, part("a", b"1"), part("b", b"12345")))
    mock.post("/config", json={"attachments_enabled": False}).raise_for_status()
    assert client.get(f"{API}/attachment/meta").json()["enabled"] is False
    r = send(client, key, part("a"))
    assert r.status_code == 403 and r.json()["errorMessages"]
    assert len(files(client, key)) == 1


# ------------------------------------------------------------------ the field
@pytest.mark.assumption("J-195")
def test_the_field_is_a_plain_list_wherever_an_issue_is_read(client):
    key = fresh(client)
    made = upload(client, key, part("b"), part("a"))
    assert [int(f["id"]) for f in made] == sorted(int(f["id"]) for f in made)
    assert files(client, key) == made
    search = client.post(f"{API}/search/jql", json={"jql": f"key = {key}", "fields": ["attachment"]}).json()
    assert by_id(search["issues"][0]["fields"]["attachment"]) == made
    bulk = client.post(f"{API}/issue/bulkfetch", json={"issueIdsOrKeys": [key], "fields": ["attachment"]}).json()
    assert by_id(bulk["issues"][0]["fields"]["attachment"]) == made
    assert by_id(client.get(f"{API}/issue/{key}").json()["fields"]["attachment"]) == made
    assert files(client, fresh(client)) == []
    field = next(f for f in client.get(f"{API}/field").json() if f["id"] == "attachment")
    assert field["clauseNames"] == ["attachments"] and field["schema"]["type"] == "array"


def test_the_field_cannot_be_written(client):
    r = client.put(f"{API}/issue/SUP-2", json={"fields": {"attachment": []}})
    assert r.status_code == 400 and "attachment" in r.json()["errors"]


# ------------------------------------------------------------------ download
@pytest.mark.assumption("J-193")
def test_a_download_redirects_unless_told_not_to(client):
    (made,) = upload(client, fresh(client), part("Maß 1;%.html", b"<p>0123</p>", "text/html"))
    url = made["content"]
    assert url == f"{str(client.base_url).rstrip('/')}{API}/attachment/content/{made['id']}"
    r = client.get(url)
    assert r.status_code == 303 and httpx.URL(r.headers["Location"]).host != client.base_url.host
    r = client.get(url, params={"redirect": "false"})
    assert (r.status_code, r.content) == (200, b"<p>0123</p>")
    assert r.headers["Content-Type"] == "text/html"
    assert (r.headers["Content-Encoding"], r.headers.get("Content-Length")) == ("gzip", None)  # as httpx takes it
    r = client.get(url, params={"redirect": "false"}, headers={"Accept-Encoding": "identity"})
    assert (r.content, r.headers["Content-Length"]) == (b"<p>0123</p>", "11")
    assert r.headers["Accept-Ranges"] == "bytes" and r.headers["X-AACCOUNTID"] == ADMIN_ID
    assert r.headers["Content-Disposition"] == "attachment; filename*=UTF-8''Ma%C3%9F%201%3B%25.html"


@pytest.mark.assumption("J-193")
@pytest.mark.parametrize("asked, status, body, range_", [
    ("bytes=2-5", 206, b"2345", "bytes 2-5/10"), ("bytes=8-", 206, b"89", "bytes 8-9/10"),
    ("bytes=-3", 206, b"789", "bytes 7-9/10"), ("bytes=5-500", 206, b"56789", "bytes 5-9/10"),
    ("bytes=10-", 416, None, "bytes */10"), ("lines=1-2", 200, b"0123456789", None),
])
def test_a_range_of_a_download(client, asked, status, body, range_):
    (made,) = upload(client, fresh(client), part("d", b"0123456789"))
    r = bytes_of(client, made["id"], Range=asked, **{"Accept-Encoding": "identity"})
    assert r.status_code == status and r.headers.get("Content-Range") == range_
    assert body is None or (r.content == body and r.headers["Content-Length"] == str(len(body)))


@pytest.mark.assumption("J-196")
def test_the_metadata_does_not_name_the_issue(client):
    (made,) = upload(client, fresh(client), part("a.txt"))
    r = client.get(made["self"])
    assert r.status_code == 200
    assert r.json() == made | {"id": int(made["id"])}


@pytest.mark.assumption("J-194")
def test_a_missing_file_and_one_of_a_hidden_issue(client, agent, base_url, mock):
    mock.post("/change", json={"add_attachment": RESTRICTED, "filename": "secret.txt", "content": "s"}).raise_for_status()
    hidden = files(client, RESTRICTED)[-1]["id"]
    for who, file_id in ((client, "1"), (agent, hidden)):
        for path in (f"{API}/attachment/content/{file_id}", f"{API}/attachment/{file_id}"):
            r = who.get(path, params={"redirect": "false"} if "content" in path else None)
            assert (r.status_code, r.json()["errorMessages"]) == (404, [f"The attachment with id '{file_id}' does not exist"])
            assert r.headers["X-AACCOUNTID"]
    for params in ({"redirect": "false"}, {}):
        r = httpx.get(f"{base_url}{API}/attachment/content/{hidden}", params=params, auth=(ADMIN[0], "wrong"))
        assert r.status_code == 403 and r.json()["errorMessages"] and "X-AACCOUNTID" not in r.headers
    assert bytes_of(client, hidden).content == b"s"


def test_an_unknown_parameter_of_a_download_is_refused(client):
    r = client.get(f"{API}/attachment/content/1", params={"thumbnail": "true"})
    assert r.status_code == 400
    assert client.get(f"{API}/issue/SUP-1", params={"redirect": "false"}).status_code == 400


def test_a_removed_file_and_a_deleted_issue_leave_no_file(client):
    key, other = fresh(client), fresh(client)
    (made,) = upload(client, key, part("a"))
    (gone,) = upload(client, other, part("b"))
    assert client.put(f"{API}/issue/{key}", json={"update": {"attachment": [{"remove": {"id": made["id"]}}]}}).status_code == 204
    assert client.delete(f"{API}/issue/{other}").status_code == 204
    assert [bytes_of(client, f["id"]).status_code for f in (made, gone)] == [404, 404]


# ------------------------------------------------------------------ JQL
@pytest.mark.assumption("J-202")
def test_jql_finds_issues_with_and_without_files(client, mock, search):
    key = fresh(client)
    mine = f"key = {key} AND attachments IS"
    assert (search(f"{mine} EMPTY"), search(f"{mine} NOT EMPTY")) == ([key], [])
    mock.post("/config", json={"index_lag": 1.0})
    (made,) = upload(client, key, part("a"))
    assert (search(f"{mine} EMPTY"), search(f"{mine} NOT EMPTY")) == ([key], [])
    time.sleep(1.1)
    assert (search(f"{mine} EMPTY"), search(f"{mine} NOT EMPTY")) == ([], [key])
    client.put(f"{API}/issue/{key}", json={"update": {"attachment": [{"remove": {"id": made["id"]}}]}})
    time.sleep(1.1)
    assert search(f"{mine} NOT EMPTY") == []


def test_another_operator_on_attachments_is_refused(client):
    r = client.post(f"{API}/search/jql", json={"jql": "attachments = 1"})
    assert r.status_code == 400


# ------------------------------------------------------------------ the gateway
@pytest.mark.assumption("J-188")
def test_the_gateway_needs_the_scope_for_reading_and_for_writing(base_url, client, mock):
    (made,) = upload(client, "SUP-2", part("a"))
    gate = f"/ex/jira/{ONE}"
    mock.post("/config", json={"oauth": {"keeps_wider_scopes": False}})  # each login has its own scope alone
    for scope, reading, writing in (("read:jira-work", 200, 401), ("write:jira-work", 401, 200)):
        token = login(mock, scope=f"{scope} offline_access")["access_token"]
        with httpx.Client(base_url=base_url, headers={"Authorization": f"Bearer {token}"}) as web:
            for path in (f"attachment/content/{made['id']}?redirect=false", f"attachment/{made['id']}", "attachment/meta"):
                assert web.get(f"{gate}{API}/{path}").status_code == reading, (scope, path)
            assert send(web, "SUP-2", part("b"), prefix=gate).status_code == writing, scope


# ------------------------------------------------------------------ faults
def test_a_download_that_is_cut_or_dropped(client, mock):
    (made,) = upload(client, fresh(client), part("d", b"0123456789"))
    content = f"{API}/attachment/content/"
    mock.post("/faults", json=[{"path": content, "cut": 4}])
    assert bytes_of(client, made["id"]).content == b"0123"
    mock.post("/faults", json=[{"path": content, "drop": "after", "cut": 4}])
    with pytest.raises(httpx.TransportError, match="expected 10"):
        bytes_of(client, made["id"])
    assert bytes_of(client, made["id"]).content == b"0123456789"


def test_an_upload_whose_answer_is_lost(client, mock):
    key = fresh(client)
    for fault, there in (({"drop": "before"}, 0), ({"drop": "after"}, 1)):
        mock.post("/faults", json=[{"path": f"{API}/issue/{key}/attachments", "method": "POST", **fault}])
        with pytest.raises(httpx.TransportError):
            send(client, key, part("a"))
        assert len(files(client, key)) == there
    mock.post("/faults", json=[{"path": f"{API}/issue/{key}/attachments", "status": 503}])
    assert send(client, key, part("a")).status_code == 503


# ------------------------------------------------------------------ the seed
def test_the_seeded_files(client, agent, mock):
    seeded = mock.get("/attachments").json()
    by_name = {f["filename"]: f for f in seeded}
    assert [(f["issue"], f["filename"]) for f in seeded] == [
        ("SUP-2", "pressures.csv"), ("SUP-2", "invoice.xml"), ("SUP-3", "orders.edi"), ("SUP-4", "report.pdf"),
        ("SUP-5", "log.txt"), ("SUP-5", "log.txt"), (RESTRICTED, "confidential.txt")]

    def content(name: str) -> bytes:
        return bytes_of(client, by_name[name]["id"]).content
    assert content("pressures.csv").decode().count("\n") == 4
    assert "Müller" in content("invoice.xml").decode("utf-8")
    edi = content("orders.edi")
    assert edi.startswith(b"UNB+UNOC:3") and "Müller" in edi.decode("iso-8859-1") and by_name["orders.edi"]["mime_type"] is None
    with pytest.raises(UnicodeDecodeError):
        edi.decode("utf-8")
    assert content("report.pdf").startswith(b"%PDF-") and bytes(range(256)) in content("report.pdf")
    assert bytes_of(agent, by_name["confidential.txt"]["id"]).status_code == 404
    assert client.post(f"{API}/search/jql", json={"jql": "attachments IS NOT EMPTY", "fields": ["summary"]}).status_code == 200
