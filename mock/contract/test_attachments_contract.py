"""J-193 to J-203: the files of an issue: upload, the field, download and what is refused."""

from __future__ import annotations

from urllib.parse import urlsplit

import pytest

from jira_site import API, STABLE, settle

MEMBERS = {"self", "id", "filename", "author", "created", "size", "mimeType", "content"}
PLAIN = "text/plain"


def uploaded(s, issue: str, *files) -> list[dict]:
    r = s.upload_as_written(issue, *files)
    assert r.status_code == 200, r.status_code
    return r.json()


def listed(s, issue: str) -> list[dict]:
    r = s.get(f"{API}/issue/{issue}", fields="attachment")
    assert r.status_code == 200, r.status_code
    return r.json()["fields"]["attachment"]


def me(s) -> str:
    return s.get(f"{API}/myself").json()["accountId"]


def not_json(r) -> bool:
    try:
        r.json()
    except ValueError:
        return True
    return False


@pytest.fixture
def issue(writable):
    """An issue of the run that goes, with its files, when the test ends."""
    made = writable.create("files")
    yield made["id"]
    writable.delete(made["id"])


@pytest.mark.assumption("J-193")
def test_a_download_redirects_to_another_host_unless_told_not_to(writable, issue, observe):
    s = writable
    content = b"<p>0123456789</p>"
    (made,) = uploaded(s, issue, ("page.html", content, "text/html"))
    r = s.download(made["id"])
    assert r.status_code == 303, r.status_code
    observe("attachments.redirect_to_another_host",
            urlsplit(r.headers["Location"]).hostname != urlsplit(s.url).hostname)
    r = s.download(made["id"], redirect="false")
    assert (r.status_code, r.content) == (200, content)
    assert r.headers["Content-Type"].startswith("text/html")
    # text is packed for a client that takes it, and then nothing says how long it is
    assert (r.headers.get("Content-Encoding"), r.headers.get("Content-Length")) == ("gzip", None)
    r = s.download(made["id"], headers={"Accept-Encoding": "identity"}, redirect="false")
    assert (r.content, r.headers.get("Content-Encoding"), r.headers["Content-Length"]) == (content, None, str(len(content)))
    assert r.headers["X-AACCOUNTID"] == me(s)
    r = s.download(made["id"], headers={"Range": "bytes=3-6"}, redirect="false")
    assert (r.status_code, r.content) == (206, content[3:7])


@pytest.mark.assumption("J-194")
def test_a_missing_file_and_a_wrong_login(writable, observe):
    s = writable
    made = s.create("files that go")
    (file,) = uploaded(s, made["id"], ("a.txt", b"a", PLAIN))
    r = s.download(file["id"], token="made-up-and-wrong", redirect="false")
    observe("attachments.wrong_login_on_content", r.status_code)
    assert r.status_code == 403 and r.json()["errorMessages"]
    assert s.delete(made["id"]) == 204
    r = s.download(file["id"], redirect="false")
    assert r.status_code == 404 and r.json()["errorMessages"]
    assert r.headers["X-AACCOUNTID"] == me(s)


@pytest.mark.assumption("J-195")
def test_the_field_is_a_plain_list_of_all_files(writable, issue, observe):
    s = writable
    made = uploaded(s, issue, *((f"{n}.txt", b"x", PLAIN) for n in range(20)))
    made += uploaded(s, issue, *((f"{n}.txt", b"x", PLAIN) for n in range(20, 25)))
    ids = {f["id"] for f in made}
    assert len(ids) == 25
    fetched = s.post(f"{API}/issue/bulkfetch", {"issueIdsOrKeys": [issue], "fields": ["attachment"]}).json()["issues"]
    came = [f["id"] for f in fetched[0]["fields"]["attachment"]]
    assert set(came) == ids and len(came) == 25
    observe("attachments.files_of_one_request_come_by_id", came == sorted(came, key=int))
    assert {f["id"] for f in listed(s, issue)} == ids

    def searched() -> bool:
        found = s.page(f"id = {issue}", fields=["attachment"], reconcileIssues=[int(issue)]).json()["issues"]
        return len(found) == 1 and {f["id"] for f in found[0]["fields"]["attachment"]} == ids
    settle(searched, 1.0 if s.is_mock else STABLE)


@pytest.mark.assumption("J-196")
def test_a_file_does_not_name_its_issue(writable, issue):
    s = writable
    assert listed(s, issue) == []
    (made,) = uploaded(s, issue, ("a.txt", b"abc", PLAIN))
    assert set(made) == MEMBERS and listed(s, issue)[0]["size"] == 3
    r = s.get(f"{API}/attachment/{made['id']}")
    assert r.status_code == 200
    assert not {"issue", "issueId", "issueKey"} & set(r.json()) and str(r.json()["id"]) == made["id"]


@pytest.mark.assumption("J-197")
def test_an_upload_moves_updated_and_is_in_the_history(writable, issue):
    s = writable

    def updated() -> str:
        return s.get(f"{API}/issue/{issue}", fields="updated").json()["fields"]["updated"]
    before = updated()
    made = uploaded(s, issue, ("a.txt", b"1", PLAIN)) + uploaded(s, issue, ("a.txt", b"2", PLAIN))
    assert updated() > before
    assert [f["filename"] for f in listed(s, issue)] == ["a.txt", "a.txt"] and made[0]["id"] != made[1]["id"]
    logs = s.post(f"{API}/changelog/bulkfetch", {"issueIdsOrKeys": [issue]}).json()["issueChangeLogs"]
    items = [i for log in logs for h in log["changeHistories"] for i in h["items"]]
    assert sorted(i["to"] for i in items if i["field"] == "Attachment") == sorted(f["id"] for f in made)


@pytest.mark.assumption("J-198")
def test_without_the_header_an_upload_is_not_found(writable, issue):
    s = writable
    r = s.upload(issue, ("a.txt", b"a", PLAIN), checked=False)
    assert r.status_code == 404 and not_json(r)
    assert listed(s, issue) == []


@pytest.mark.assumption("J-199")
def test_which_names_are_taken_and_how(writable, issue, observe):
    s = writable
    # as written between the quotes, and as it is stored
    names = [(r'a/b\\c<d>e:f|g?h*i\"j.txt', "a_b_c_d_e_f_g_h_i_j.txt"),
             ("R&D, 'x';%22 \tü😀..txt", "R&D, 'x';%22 \tü😀..txt"), ("a" * 255, "a" * 255), ("😀" * 105, "😀" * 105),
             ("", ""), ('x.pdf"; filename="evil.html', "x.pdf")]
    made = uploaded(s, issue, *((written, b"x", None) for written, _ in names))
    assert [f["filename"] for f in made] == [stored for _, stored in names]
    r = s.upload_as_written(issue, ("a" * 256, b"x", PLAIN))
    assert r.status_code == 400 and not_json(r) and r.headers["X-AACCOUNTID"] == me(s)

    # the header lines of a part and the blank line together
    def name_for(head: int) -> str:
        room = head - len('Content-Disposition: form-data; name="file"; filename=""\r\n\r\n')
        return "ü" * 200 + "a" * (room - 400)
    observe("attachments.head_of_512_bytes", s.upload_as_written(issue, (name_for(512), b"x", None)).status_code)
    r = s.upload_as_written(issue, (name_for(513), b"x", None))
    assert (r.status_code, r.json()["detail"]) == (413, "Maximum upload size exceeded")
    assert r.headers["X-AACCOUNTID"] == me(s)


@pytest.mark.assumption("J-203")
def test_a_part_without_a_type_makes_a_file_without_one(writable, issue, observe):
    s = writable
    # with an extension and content that would allow a guess
    made = uploaded(s, issue, ("a.csv", b"a;b\n", None), ("b.xml", b"<?xml version='1.0'?><b/>", None),
                    ("c.csv", b"a;b\n", "text/csv"))
    observe("attachments.a_part_without_a_type_has_one", any("mimeType" in f for f in made[:2]))
    assert ["mimeType" in f for f in made] == [False, False, True] and made[2]["mimeType"] == "text/csv"
    by_name = {f["filename"]: f for f in listed(s, issue)}
    assert ["mimeType" in by_name[n] for n in ("a.csv", "b.xml", "c.csv")] == [False, False, True]


@pytest.mark.assumption("J-200")
def test_an_empty_file_is_taken_and_sixty_files_are_not(writable, issue):
    s = writable
    assert uploaded(s, issue, ("empty", b"", PLAIN))[0]["size"] == 0
    r = s.upload_as_written(issue, *((f"{n}.txt", b"x", PLAIN) for n in range(60)))
    assert (r.status_code, r.json()["detail"]) == (413, "Maximum upload size exceeded")
    assert len(listed(s, issue)) == 1


@pytest.mark.assumption("J-201")
def test_the_site_says_how_large_a_file_may_be(site, observe):
    meta = site.get(f"{API}/attachment/meta").json()
    assert set(meta) == {"enabled", "uploadLimit"} and meta["enabled"] is True
    observe("env.attachments.upload_limit", meta["uploadLimit"])


@pytest.mark.assumption("J-202")
def test_jql_knows_whether_an_issue_has_files(writable, issue, observe):
    s = writable

    def found(condition: str) -> bool:
        return s.ids(f"id = {issue} AND attachments IS {condition}") == [issue]
    settle(lambda: found("EMPTY") and not found("NOT EMPTY"), 1.0 if s.is_mock else STABLE)
    uploaded(s, issue, ("a.txt", b"a", PLAIN))
    seconds, _ = settle(lambda: found("NOT EMPTY") and not found("EMPTY"), 1.0 if s.is_mock else STABLE)
    observe("env.attachments.seconds_until_jql_finds_the_file", seconds)
