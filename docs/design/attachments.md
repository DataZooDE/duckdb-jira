# Attachments: list, read, upload

Status: design, before review. The user chose "list, read and upload" (2026-12-27) and asked that uploads fit extensions such as `erpl_edi`.

## 1. What a user writes

```sql
-- which files are there
SELECT issue_key, filename, mime_type, size, author.name, created FROM j.attachments WHERE project_key = 'SUP';

-- their bytes, of one issue or of a list of issues
SELECT filename, content FROM jira_attachment_content('j', 'SUP-7', filename := '*.xml');
SELECT document_parse(content) FROM jira_attachment_content('j', 'SUP-7', filename := '*.xml');          -- erpl_edi
COPY (SELECT content FROM jira_attachment_content('j', 'SUP-7', filename := 'pumps.csv')) TO 'pumps.csv' (FORMAT blob);

-- upload: bytes in content, or text in text
INSERT INTO w.uploads (issue_key, filename, text)    SELECT 'SUP-7', number || '.xml', to_xrechnung(b) FROM billing b;
INSERT INTO w.uploads (issue_key, filename, content) SELECT 'SUP-7', number || '.pdf', to_zugferd_pdf(b) FROM billing b;
INSERT INTO w.uploads (issue_key, filename, content) SELECT 'SUP-7', parse_filename(filename), content FROM read_blob('out/*.edi');
```

## 2. What was measured (team-managed project, 2026-12-27, issues of the run, all deleted)

| Id | Jira |
|---|---|
| J-193 | `GET attachment/content/<id>` answers 303 to another host; with `redirect=false` 200 with the bytes, their type, `Content-Length` and `X-AACCOUNTID`. `Range` gives 206. An HTML file comes as `text/html` |
| J-194 | A missing file is a 404 in Jira's error form that names our account; a wrong login gets **403**, also in that form |
| J-195 | `bulkfetch` with `attachment` brings a plain list without a total: all 115 of 115, by id. The same in a search and in a single issue. It takes 100 issues at a time (J-66) |
| J-196 | An attachment has `id, filename, author, created, size, mimeType, content, self`: **not its issue** |
| J-197 | An upload answers 200 with a list of the new files, seen at once in `bulkfetch`; it moves `updated` and is in the history as `Attachment`. The same name again makes a second file |
| J-198 | Without `X-Atlassian-Token: no-check`: 404 with a text that is not JSON |
| J-199 | Names: `/ \ < > & : | ? *` and `"` become `_`; umlauts, emoji, `;`, `%22`, spaces, `..` and a tab stay. More than 255 characters: 400, text that is not JSON. 255 characters `ü` (506 bytes): **413 "Maximum upload size exceeded"**; 255 ASCII characters are taken, so the bytes of the part's head are limited, probably to 512. No name: 400 |
| J-200 | An empty file is taken. 60 files in one request: 413; 20 are taken |
| J-201 | `attachment/meta`: `{enabled, uploadLimit}`, 1 GiB there |
| J-202 | JQL `attachments IS NOT EMPTY` finds an issue 0.8 s after its first file |

Open: the same behind the gateway (documented scopes: `read:jira-work`, `write:jira-work`); what type Jira gives a part without one; whether customers of a
service desk see such a file; whether deleting a file moves `updated`.

DuckDB, both measured: `VARCHAR` to `BLOB` fails for `ü`, and turns the four characters `\x41` into `A` without a word. `to_xrechnung`, `to_ubl`, `to_cii`, `to_peppol` and `to_ksef` of `erpl_edi` return
`VARCHAR`, `to_zugferd_pdf` a `BLOB`. `document_parse`, `document_detect` and `pdf_attachments` take a `BLOB`; `read_invoice` and `edi_segments` take paths only, so for them the file is written with `COPY`.

## 3. Decisions

**T-1. The table `attachments`** is a third table of `jira_comment_tables.cpp`: `id, issue_id, issue_key, project_key, filename, mime_type, size, author, created`. No `content`: `SELECT *` would download everything.
Its list has no total and is complete (J-195), so there is no list of its own to page. A list that is missing is an error. The search gets `AND attachments IS NOT EMPTY` (J-202); issues that this login changed lately are read beside it, as for all tables.

**T-2. Bytes come from a function that is asked by issue**, `jira_attachment_content(catalog, issue or [issues], filename := glob, ids := [...])`, with the columns of the table and `content BLOB`. Asked by the id of a file alone, `PROJECTS` could not be kept (J-196). `filename` is a glob
(`*`, `?`, `[...]`, not case sensitive). An issue that does not exist is an error, an issue without files gives no row. A NULL or an empty list: as in ServiceNow, NULL is an error with a hint at the lookup, `[]` gives no row.

**T-3. A download** asks with `redirect=false`; a 303 is an error and never followed. The body goes through a sink with a limit, untouched: no redaction, no repair of half characters, no check for HTML. A 2xx must name our account and have the length that the list said, else it is an error. Limits: `jira_max_attachment_bytes`, 64 MiB for each file,
at most 4 GiB less one byte; a longer one is refused by its `size`, before it is asked for. One file is one row; a scan holds at most one file per thread, and at most four are loaded at a time. A file that disappears meanwhile is an error that names it.

**T-4. Uploads go into a table of their own, `uploads`**: `issue_id, issue_key, filename, mime_type, content BLOB, text VARCHAR`. `SELECT` from it is refused: `uploads only takes INSERT: the files are in attachments`. `INSERT INTO attachments` says to use `uploads`.
In `attachments` the columns `content` and `text` would have to lie to a reader or download everything. A row needs an issue, a filename and exactly one of `content` and `text`. `text` is sent as UTF-8, as it is. Text written to `content` is refused while binding, as DuckDB's cast would fail or change it:
`INSERT uploads.content: this is text, and DuckDB would read \x41 in it as a byte. Write it to the column text`. A constant such as `'\x00'::BLOB`, cast by the user, stays allowed.

**T-5. Staged and sent like a comment**, one file per request, in order, at COMMIT; ROLLBACK sends nothing. `jira_max_write_rows` and the 256 MB of a transaction hold. The issue is resolved while staging, `PROJECTS` is checked again before sending (`MustLook`). Bytes are kept once: the request reads them through `body_source`.
Checked while staging: name not empty, no control characters, at most 255 characters and a head of the part of at most 512 bytes (`the name is too long for Jira: ...`), size against `uploadLimit`, `enabled`. `mime_type` only as `type/subtype`. Without one no type is sent.

**T-6. Service desks** are refused as for comments, as customers may see the file.

**T-7. A lost upload** cannot carry a marker. The READ before it asks for `attachment` and keeps the ids. After a lost answer the list is read for up to 30 s: a file with a new id, by our account, with the name that Jira makes of ours and the same size, is it. Exactly one: `applied`. None or several: `unknown`.
Never sent again. A run beside this one with the same login, name and size would be mistaken for it; the text says `a file of that name and size`.

**T-8. Verified** by the answer: name (with the replacements of J-199), size, author. A replaced name is `different` and the message names the stored one. Mails: there is no silent way, so `may_have_mailed` is true.
Answers that are not JSON (400 of J-199) are `unknown` by P-8; the checks of T-5 keep them away.

**T-9. Not built:** deleting files (as before `jira_request` in a catalog with `ALLOW_DELETE`), thumbnails, the inside of ZIP files, `jira_sync` of attachments.

## 4. Tests

Mock first: content, 303, `redirect`, `Range`, replaced names, 255 characters, 512 bytes, 413, header check, scopes of the gateway, `attachments` in JQL. Contract tests for J-193 to J-202 on mock and site.
Stories: a support case with a CSV on to `read_csv`; invoices from `erpl_edi`'s shape (text with umlauts, PDF bytes, EDIFACT in ISO 8859-1) up and back, byte for byte; ROLLBACK; every error text. Fault tests of COMMIT: the answer lost before and after Jira took the file. Once, locally and
on the site, with the real `erpl_edi`. Memory: 100 files of 5 MB are read without holding more than four.

## 5. Packages

1. Mock, contract tests, guard and proxy. 2. Table `attachments`. 3. `jira_attachment_content`. 4. `uploads`: staging, sending, settling. 5. Stories, reference, README, skills. Packages 2 and 3 can run beside 4 after 1.
