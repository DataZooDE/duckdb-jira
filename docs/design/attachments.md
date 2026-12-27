# Attachments: list, read, upload

Status: design after two reviews (correctness and security; use and tests). The user chose "list, read and upload" (2026-12-27) and asked that uploads fit extensions such as `erpl_edi`.

## 1. What a user writes

```sql
-- which files are there
SELECT issue_key, filename, mime_type, size, author.name, created FROM j.attachments WHERE project_key = 'SUP';

-- their bytes, of one issue or of a list of issues
SELECT filename, content FROM jira_attachment_content('j', 'SUP-7', filename := '*.xml');
SELECT document_parse(content) FROM jira_attachment_content('j', 'SUP-7', filename := '*.xml');          -- erpl_edi
COPY (SELECT content FROM jira_attachment_content('j', 'SUP-7', filename := 'pumps.csv')) TO 'pumps.csv' (FORMAT blob);

-- the files that a query found, across issues: one variable
SET VARIABLE f = (SELECT {'issues': list(DISTINCT issue_key), 'ids': list(id)} FROM j.attachments WHERE project_key = 'DEV' AND mime_type = 'application/pdf');
SELECT issue_key, filename, content FROM jira_attachment_content('j', getvariable('f').issues, ids := getvariable('f').ids);

-- many files to disk, one each, with no name that a stranger chose: inbox/id=10007/data_0.blob
COPY (SELECT id, content FROM jira_attachment_content('j', ['DEV-4', 'DEV-7'], filename := '*.edi')) TO 'inbox' (FORMAT blob, PARTITION_BY (id));
SELECT filename, number FROM read_invoice('inbox/**', ignore_errors := true);                            -- erpl_edi

-- upload: content takes text and bytes
INSERT INTO w.uploads (issue_key, filename, content) SELECT 'DEV-4', number || '.xml', to_xrechnung(b) FROM billing b;
INSERT INTO w.uploads (issue_key, filename, content) SELECT 'DEV-4', number || '.pdf', to_zugferd_pdf(b) FROM billing b;
INSERT INTO w.uploads (issue_key, filename, content) SELECT 'DEV-4', parse_filename(filename), content FROM read_blob('out/*.edi');

-- run a batch again after a COMMIT that failed in part: only what is not there yet
INSERT INTO w.uploads (issue_key, filename, content)
SELECT o.issue_key, o.filename, o.xml FROM outbox o ANTI JOIN (FROM w.attachments WHERE issue_key IN getvariable('keys')) a
  ON a.issue_key = upper(o.issue_key) AND a.filename = o.filename; -- keys: upper(issue_key) of the outbox; moved issues: by issue_id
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
| J-199 | Names, measured with raw bytes: `/ \ < > : \| ? *` and `"` become `_`; all else stays, also `&`, `%22`, umlauts, emoji and a tab. More than 255 characters: 400, text that is not JSON. The head of a part, with its line ends and the blank line, may have 512 bytes; more is a **413 "Maximum upload size exceeded"** (255 `ü` are too many). Both name our account. A second `filename=` in the head is ignored |
| J-203 | A part without a type: the file has no `mimeType`. Jira does not guess |
| J-200 | An empty file is taken. 60 files in one request: 413; 20 are taken |
| J-201 | `attachment/meta`: `{enabled, uploadLimit}`, 1 GiB there |
| J-202 | JQL `attachments IS NOT EMPTY` finds an issue 0.8 s after its first file |

Open: the same behind the gateway (documented scopes: `read:jira-work`, `write:jira-work`); whether customers of a
service desk see such a file; whether deleting a file moves `updated`.

DuckDB: `VARCHAR` to `BLOB` fails for `ü`, and turns the four characters `\x41` into `A` without a word; `BLOB` to `VARCHAR` writes the byte FF as the four characters `\xFF`. Into a column `UNION("text" VARCHAR, bytes BLOB)` text goes as text and bytes as bytes, on 2.0.1 and 1.5.6: from `SELECT`, `VALUES` (also mixed), parameters, `read_csv`, `read_text`, `read_blob` and `BY NAME`. `to_xrechnung`, `to_ubl`, `to_cii`, `to_peppol` and `to_ksef` of `erpl_edi` return
`VARCHAR`, `to_zugferd_pdf` a `BLOB`. `document_parse`, `document_detect` and `pdf_attachments` take a `BLOB`; `read_invoice` and `edi_segments` take paths only, so for them the file is written with `COPY`.

## 3. Decisions

**T-1. The table `attachments`** is a third table of `jira_comment_tables.cpp`: `id, issue_id, issue_key, project_key, filename, mime_type, size, author, created`. No `content`: `SELECT *` would download everything, a limit would make `SELECT *` fail, and NULL would lie.
Its list has no total and is complete (J-195): it needs a reader of its own, and a list that is missing is an error. `created >=` becomes `updated >=`, as for comments (J-197). **`attachments IS NOT EMPTY` is not sent**, though it would save requests: a file that a colleague adds would be missing until the index has it,
in a query without any WHERE (J-34), and nothing may be sent that can bring fewer rows. The reference says what the table costs: a request for each 100 issues.

**T-2. Bytes come from a function that is asked by issue**, `jira_attachment_content(catalog, issue or [issues], filename := pattern, ids := [...])`, with the columns of the table and `content BLOB`. Asked by the id of a file alone, neither `PROJECTS` could be kept nor `issue_key` be filled (J-196).
`filename` matches a glob without regard to case, or the exact name (`scan [1].pdf`). `filename` and `ids` together: both must hold. What is named twice gives one row. Errors: a NULL anywhere (`ids is NULL: did the lookup in attachments find nothing? Use coalesce(..., []) for no rows`; never "no filter"); an issue that does not exist or is outside `PROJECTS`;
`no attachment 10007 in the issues given: it was deleted, or belongs to another issue`. `[]` gives no row.

**T-3. A download** asks with `redirect=false`; a 303 is an error and never followed. No sink: `max_body_bytes` is the size that the list named, so the library limits, repeats and accounts for it. The body stays as it is: `CheckAnswer` is not called for a 2xx. Its length must be the listed size, else an error. The login is proven as everywhere (`LoginProof`), and with
`PROJECTS` the issue is looked at again after its files. `jira_max_attachment_bytes`, 64 MiB for each file, at most 4 GiB less one byte: a longer one is refused before it is asked for, with the `SET` that would read it. One file is one range of the scan. Filters on the other columns are applied before the download, and nothing is downloaded if `content` is not selected.
The memory limit holds for the scan; what DuckDB collects above it is not ours.

**T-4. Uploads go into a table of their own, `uploads`**: `issue_id, issue_key, filename, mime_type, content UNION("text" VARCHAR, bytes BLOB)`. One column takes both, so nothing has to be guessed from casts, which cannot be told from the user's own once bound. Text is sent as UTF-8, bytes as they are.
Known limit, in the reference: where a query mixes text and bytes itself (`UNION ALL`, `CASE`), DuckDB makes bytes of both before we see it; write `encode(text)` there. `SELECT` from it is refused: `uploads only takes INSERT. The files are in attachments, their bytes in jira_attachment_content('j', '<issue key>')`. INSERT into `attachments` names `uploads`.
UPDATE and DELETE of either have texts. Both tables have comments that name the function and the other table; `DESCRIBE` and `jira_describe` work.

**T-5. Staged and sent like a comment**, one file per request, in order, at COMMIT; ROLLBACK sends nothing. `jira_max_write_rows` and the 256 MB of a transaction hold, and the texts fit files: one file that is too big (`'scan.pdf' has 314572800 bytes; a transaction holds at most 256 MB, so this file cannot be uploaded from here`), or too many
(`upload fewer files in one statement`). A chunk's sizes are added up before anything is copied. The request reads the bytes through `body_source`, by offset.
**Names.** What Jira would change is refused while staging: `INSERT uploads: Jira would store 'out/RE-1.edi' as 'out_RE-1.edi'. For a path use parse_filename(filename), else replace the character, for example replace(number, '/', '-')`. So nothing can end the quoted name in the head of the part. Also refused: empty, control characters, invalid UTF-8,
more than 255 UTF-16 units, a head of more than 512 bytes. The boundary is random, 128 bits, made once per upload and kept for a repeat.
**Types.** `mime_type` must be `token/token` (RFC 7230). Without one: by the extension from a short list (xml, csv, json, txt, html, pdf, zip, xlsx, docx, png, jpg), else `text/plain` for text and `application/octet-stream` for bytes. A type is always sent (J-203).
**Size** against `uploadLimit`, and `enabled`, from `attachment/meta`, once per statement.

**T-6. Service desks** are refused while staging, and at COMMIT an upload is held back if the project is another one than while staging, both as for comments: customers may see the file. `INSERT uploads: SUP-7 is in a service desk, where the customer may see a new file. Nothing was staged. Attach it in Jira`. Reading is allowed.

**T-7. A lost upload** cannot carry a marker. `MustLook`: the READ right before it keeps the ids of the issue's files. After a lost answer the list is read for up to 30 s: a file with a new id, by our account, with our name and size. If there is exactly one, it is downloaded and its bytes compared: equal is `applied`, all else stays `unknown`. Never sent again.
Without an own case, settling would fall into the last branch, where no field differs and all is `applied`. The places that need one: `ShowsChange` (200 and a list), `MustLook`, `Looked`, `NextOfSettling`, `Settle`, `BytesOf`, `Name`, `ForLog`. First red test: an upload that is lost before Jira has it stays `unknown`.

**T-8. Verified** by the answer: name, size, author. For uploads 400, 404 and 413 that name our account are `rejected`, also if they are not JSON (J-199). `may_have_mailed` is true: there is no silent way. In `jira_last_commit()` `id` is the file's, `key` the issue's, `summary` the filename.

**T-9. Not built:** deleting files (`jira_request` in a catalog with `ALLOW_DELETE` can), thumbnails, the inside of ZIP files, `jira_sync` of attachments. A Ctrl-C waits until the upload that is out is answered; on a slow line that is as long as the file takes (reference).

## 4. Tests

Contract tests for J-193 to J-203 on mock and site. Pure: name, head of 512 and 513 bytes, 255 and 256 units, boundary, type, glob.
*Stories:* a support case with a CSV on to `read_csv`; many invoices to many issues, one refused, run again with the anti-join, each there once; new issues and their files in two transactions; files copied from one issue to another; files found by a query, to disk and back; text with umlauts, PDF bytes and EDIFACT in ISO 8859-1, byte for byte.
*COMMIT:* the answer lost before and after Jira had the file; a file of that name and size already there; two equal ones in one COMMIT; a colleague's of the same size with other bytes; 413 as HTML; token revoked, issue moved to a service desk or out of `PROJECTS`; Ctrl-C between two files.
*Downloads:* cut off, longer or shorter than listed, another account, a 303, deleted between list and download, a filter that keeps a too long file from being asked for.
*Values:* 0 and 1 byte, 00 to FF, text with `\x41` and a zero byte; each limit and one more; `[]`, NULL, a list with NULL; content through `SELECT`, `VALUES`, CTE, `BY NAME` and prepared, as `str` and `bytes`.
Memory: 100 files of 5 MB. Once with the real `erpl_edi`, on the mock and on the site.

## 5. Packages

1. Mock, contract tests, guard and proxy. 2. Table `attachments`. 3. `jira_attachment_content`. 4. `uploads`: staging, sending, settling. 5. Stories, reference, README, skills. Packages 2 and 3 can run beside 4 after 1.
