# Errors and what to do

[DuckDB Jira](../README.md) / Errors and what to do

The errors you are likely to meet, with their full text. Conditions on lists and structs that are errors are on the
[tables](tables.md#lists-and-structs) page.

The examples run top to bottom as one session and are tested against a mock Jira. The data is invented: a pump maker with
the projects `DEV` and `SUP`. You need the [extension installed](../README.md#install) and your API token in the
environment variable `JIRA_TOKEN` ([connect](connect.md)). The session starts with:

<!-- runs -->
```sql
LOAD jira;
CREATE SECRET acme (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', API_TOKEN getenv('JIRA_TOKEN'));
ATTACH 'acme.atlassian.net' AS j (TYPE jira, PROJECTS ['DEV', 'SUP']);
```

## By error

At the first `ATTACH`:

| Message | What to do |
|---|---|
| `no Jira secret for <site>. Create one: CREATE SECRET (...)` | make the secret; without `PERSISTENT` it ends with DuckDB |
| `several Jira secrets for <site>: acme, me. Name one: ATTACH ...` | add `SECRET acme` to the `ATTACH`, as the message shows |
| `'<site>' is not the site of secret 'acme'` | correct the address, or name the right secret |
| `project 'DEV' does not exist, or secret 'acme' may not see it` | choose from the projects that the message lists |

A wrong token:

```sql
CREATE SECRET old (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', API_TOKEN 'expired');
ATTACH '' AS k (TYPE jira, SECRET old);
```

```text
IO Error: Jira 401 on GET /rest/api/3/myself: Client must be authenticated to access this resource. The site rejected the login of secret 'old'. Check its EMAIL and API_TOKEN; a token can be expired or revoked
```

Make a new token and `CREATE OR REPLACE SECRET`.

## Signing in

The logins and their secrets: [connect](connect.md#four-ways-to-log-in). The service account logins
are tested against a simulated Atlassian, not yet against a real one. In the texts `acme` or `me` is the name of your
secret, `<words>` is what Atlassian, DuckDB or the system says, and secrets and tokens are never part of it.

```sql
CALL jira_login('acme');
```

```text
Invalid Input Error: jira_login: secret 'acme' uses PROVIDER api_token; only PROVIDER oauth_authorization_code signs in with a browser
```

<!-- runs -->
```sql
CREATE SECRET browser (TYPE jira, PROVIDER oauth_authorization_code, SITE 'acme.atlassian.net',
  CLIENT_ID 'your-client-id', CLIENT_SECRET getenv('JIRA_CLIENT_SECRET'));
```

```sql
CALL jira_login('browser', redirect_url := 'http://localhost:65000/?code=x&state=y');
```

```text
IO Error: jira_login: no login of secret 'browser' is waiting for an address. Start with jira_login('browser', open_browser := false)
```

### Making the secret

| Message | What to do |
|---|---|
| `jira: SITE is required, for example SITE 'acme.atlassian.net'` | give `SITE` |
| `jira: CLIENT_SECRET is required for provider oauth_authorization_code: Atlassian gives one to every app, under Settings in the developer console` | give `CLIENT_ID` and `CLIENT_SECRET` of your app |
| `jira: CLIENT_SECRET is required for provider oauth_client_credentials: it was shown once, when the credential of the service account was made` | give both; make a new credential if it is lost |
| `jira: API_TOKEN is required for provider service_account: a token of the service account, made in Atlassian Administration` | give `API_TOKEN` |
| `jira: REDIRECT_URI must be an http:// address on this computer with a port, for example http://localhost:65000/, and the same as the callback URL of your app` | correct `REDIRECT_URI` |

### `jira_login`

| Message | What to do |
|---|---|
| `jira_login needs the name of a secret` | name one |
| `jira: no secret named 'me' of TYPE jira` | make the secret first |
| `Invalid Configuration Error: Ambiguity detected for secret name 'me', secret occurs in multiple storage backends.` | a temporary and a persistent secret have this name: `DROP TEMPORARY SECRET me` or `DROP PERSISTENT SECRET me` |
| `jira_login: secret 'acme' uses PROVIDER api_token; only PROVIDER oauth_authorization_code signs in with a browser` | the other logins need no `jira_login` |
| `jira_login cannot run inside a transaction: COMMIT or ROLLBACK first` | end the transaction |
| `jira_login: enable_external_access is false in this session: no browser is started and nothing is sent` | use a session that is not sandboxed |
| `jira_login: cannot listen on http://localhost:65000/: the port is in use. End the program that uses it, or give your app another callback URL and set it as REDIRECT_URI` | as it says |
| `jira_login: REDIRECT_URI of secret 'me' is no http:// address on this computer with a port` | `CREATE OR REPLACE` the secret |
| `jira_login: no answer from the browser at http://localhost:65000/ within 300 seconds. Open the address printed above in a browser on this computer, or use jira_login('me', open_browser := false). If Atlassian showed an error page, compare the callback URL and the client id of your app with REDIRECT_URI and CLIENT_ID` | as it says, or raise `jira_login_timeout` |
| `jira_login: no answer from the browser at http://localhost:65000/ within 300 seconds. Use jira_login('me', open_browser := false), which shows the address to open. If Atlassian showed an error page, compare the callback URL and the client id of your app with REDIRECT_URI and CLIENT_ID` | the same; your own browser command got the address, and it was not printed |
| `jira_login: Atlassian refused the login (access_denied: <words>). Run it again and accept` | as it says |
| `jira_login: Atlassian refused the login (invalid_scope: <words>). Add the scopes of OAUTH_SCOPE to your app under Permissions` | as it says |
| `jira_login: Atlassian refused the login (<code>: <words>)` | another reason of Atlassian, on its way back from the browser |
| `jira_login: Atlassian refused the login (<code>: <words>). Check CLIENT_ID, CLIENT_SECRET and REDIRECT_URI of secret 'me'` | as it says |
| `jira_login: the answer to the login was lost. Run it again` | run it again |
| `jira_login: Atlassian gave no usable answer to the login (HTTP 429); try again later` | try again later; the reason in brackets can differ |
| `jira_login: Atlassian gave no refresh token, so the login would end within the hour. Nothing was stored` | run it again; report it if it stays |
| `jira_login: cannot read which sites the login is for: <words>. Nothing was stored; run it again` | run it again |
| `jira_login: this login is not for acme.atlassian.net, but for <hosts>. Run it again and choose acme.atlassian.net on Atlassian's page` | choose the site of the secret; `but for no Jira site` if none was chosen |
| `jira_login: Atlassian's list of sites has a broken entry for this site. Nothing was stored` | report it |
| `jira_login: the login cannot read its own user, so it was not stored: <words>` | give your app and `OAUTH_SCOPE` the scope `read:jira-user`, if the text says that a scope is missing |
| `jira_login: no login of secret 'me' is waiting for an address. Start with jira_login('me', open_browser := false)` | start again in this DuckDB process and paste within `jira_login_timeout` |
| `jira_login: this address does not belong to the login that was started. Start again with jira_login('me', open_browser := false)` | start again and paste the new address: the old one is used up |
| `jira_login: secret 'me' was changed during the login. Run it again` | somebody replaced the secret or signed in meanwhile |
| `jira_login: secret 'me' cannot be written: <words>. Correct it first: a login that is not stored would be lost` | make the folder of the secret writable. If `<words>` says that its file is gone, another process dropped the secret: make it again |
| `jira_login: the login worked, but secret 'me' could not be stored: <words>. Nothing was kept; correct it and run jira_login again` | as it says |
| `jira: secret 'me' exists only in this connection, so a login cannot be kept in it. Make it with CREATE SECRET or CREATE PERSISTENT SECRET` | DuckDB 2.0: as it says |
| `jira: secret 'me' is in the secret storage '<name>', where a login cannot be kept. Make it with CREATE SECRET or CREATE PERSISTENT SECRET` | as it says |
| `jira_login: cannot run jira_login_browser_command '<path>'` | name a program that can be started |
| `jira_login_browser_command starts a program, so it is set for the whole database only: SET GLOBAL jira_login_browser_command = '/absolute/path'` | use `SET GLOBAL` |
| `jira_login_browser_command must be an absolute path (got '<path>')` | give the whole path |

On Windows, `jira_login_browser_command` is not supported.

### When the login is used

| Message | What to do |
|---|---|
| `jira: secret 'me' has no login yet. Sign in: CALL jira_login('me')` | sign in |
| `jira: the login of secret 'me' has expired or was revoked (<code>: <words>). Sign in again: CALL jira_login('me')` | sign in again |
| `jira: secret 'me' was signed in again while this statement ran. Run the statement again` | as it says |
| `jira: secret 'me' was signed in again by another process, and this one cannot take the login over: <words>. Correct it, or restart DuckDB` | as it says |
| `jira: Atlassian gave no access token for secret 'me' (<reason>). The login is still good; try again later` | try again later |
| `jira: Atlassian gave no access token for secret 'me' (<reason>). Try again within 10 minutes: the renewal may have worked, and then the old login ends` | run it again within 10 minutes |
| `jira: Atlassian refused the app of secret 'me' (access_denied: <words>). Check CLIENT_ID and CLIENT_SECRET` | correct the secret |
| `jira: Atlassian refused the credential of secret 'job' (invalid_client: <words>). Check CLIENT_ID and CLIENT_SECRET` | correct the secret, or make a new credential |
| `jira: the access token of secret 'me' has ended, and a new one could not be stored: <words>. Nothing was renewed, so the login is still good. Correct it and run the statement again` | make the folder of the secret writable |
| `jira: the login of secret 'me' was renewed but could not be stored: <words>. It is only in this DuckDB process: correct that and run the statement again before you close DuckDB` | make the folder of the secret writable **before** you close DuckDB, or sign in again afterwards |
| `The login of secret 'me' lacks a scope for this. It has: read:jira-work read:jira-user. Add the scope to your app, CREATE OR REPLACE the secret with it in OAUTH_SCOPE, then CALL jira_login('me')` | follows Jira's `401 ... scope does not match`; as it says |
| `The login of secret 'robot' lacks a scope for this. Add it to the token or credential in Atlassian Administration` | make a new token or credential with the scope, and `CREATE OR REPLACE` the secret with it |
| `ATTACH: the login of secret 'me' may only read (read:jira-work read:jira-user). To change issues, add write:jira-work to your app, CREATE OR REPLACE the secret with it in OAUTH_SCOPE, then CALL jira_login('me')` | as it says |
| `jira: cannot find the Atlassian site behind acme.atlassian.net: <reason>. Check SITE of secret 'robot'` | correct `SITE` |
| `The site rejected the login of secret 'me'. Sign in again: CALL jira_login('me')` | follows Jira's `401`; as it says |
| `The site rejected the login of secret 'robot'. Check its API_TOKEN; a token can be expired or revoked` | new token, `CREATE OR REPLACE SECRET` |
| `The site rejected the login of secret 'job'. Check its CLIENT_ID and CLIENT_SECRET; a credential can be expired or revoked` | new credential, `CREATE OR REPLACE SECRET` |

If a login ends during a `COMMIT`, DuckDB puts `Failed to commit: ` in front of the error. The error then begins with
`Nothing was sent to Jira:`, `The COMMIT stopped:`, `Jira no longer accepts the login` or, where an answer was lost,
`The outcome of ... is unknown`. It counts what was applied and what was not sent; `jira_last_commit()` has each change. If
something was applied, send only the skipped changes again: the whole transaction would create its issues twice.

## Other errors

A project that does not exist, or that you may not see:

```sql
ATTACH '' AS k (TYPE jira, SECRET acme, PROJECTS ['SUPP']);
```

```text
Binder Error: ATTACH: project 'SUPP' does not exist, or secret 'acme' may not see it. Projects it can see: DEV, HR, SUP. If it was deleted, leave it out of PROJECTS; a mirror then asks for accept_missing_projects
```

A typo in JQL:

```sql
SELECT key FROM jira_query('j', 'prority = High');
```

```text
Binder Error: jira_query: Jira cannot read this JQL: Field 'prority' does not exist or you do not have permission to view it. A search would give a wrong result, without an error
```

The words of Jira's screen for a status category:

```sql
SELECT key FROM j.issues WHERE status.category <> 'Done';
```

```text
Binder Error: issues.status.category is 'new', 'indeterminate' or 'done', not 'Done'. Write status.category <> 'done'
```

The same for the column of the table `statuses`:

```sql
SELECT name FROM j.statuses WHERE category <> 'Done';
```

```text
Binder Error: statuses.category is 'new', 'indeterminate' or 'done', not 'Done'. Write category <> 'done'
```

A NULL test on a list, which is never NULL:

```sql
SELECT key FROM j.issues WHERE labels IS NULL;
```

```text
Binder Error: issues.labels is never NULL; write len(labels) = 0
```

Writing:

```sql
UPDATE j.issues SET summary = 'x' WHERE key = 'DEV-1';
```

```text
Binder Error: 'j' is attached read-only. To change issues, attach the site once more for writing: ATTACH 'acme.atlassian.net' AS j_write (TYPE jira, SECRET acme, READ_ONLY false, PROJECTS ['DEV', 'SUP'])
```

Other errors of writing. Those about a `COMMIT` leave what was applied; `jira_last_commit()` says what became of each
change.

| Message contains | What to do |
|---|---|
| `The outcome of`, `unknown` | look in Jira before you run it again; new issues: [find them by the commit id](reference.md#writing) |
| `Jira rejected`, `not sent` | read `error_message` in `jira_last_commit()`, correct it, and send only the `rejected` and `skipped` rows again |
| `The change may have been made` | a `jira_request` without a sure answer: look in Jira before you run it again |
| `does not allow deletes` | `ATTACH` once more with `ALLOW_DELETE true`, as the message shows |
| `DELETE without WHERE` | add a `WHERE`; `WHERE true` if you mean every issue |
| `transitions lead` | choose one: `SET jira_transition = '...'`, run the `UPDATE` again, then `RESET jira_transition` |
| `has formatting` | attach with `RICH_TEXT 'adf'` to write the document, or `SET jira_overwrite_formatting = true` to lose the formatting |
| `jira_max_write_rows allows`, `jira_max_delete_rows allows` | narrow the statement, or raise the settings that the message names |
| `never deletes sub-tasks by itself` | name the sub-tasks in the same `DELETE` |

Keeping a result: create it in your own database.

```sql
CREATE TABLE j.mine AS SELECT 1 AS a;
```

```text
Not implemented Error: CREATE TABLE is not supported on an attached Jira site. To keep a result, create it in a local database, for example: CREATE TABLE memory.main.my_copy AS SELECT ...
```

Other messages:

| Message contains | What to do |
|---|---|
| `the site asked for a pause` | wait, or raise `jira_max_retry_wait` as the message says |
| `The site limits the requests of this user` | try again later; lower `jira_max_streams` |
| `Jira cannot be reached`, `Jira did not answer` | check `SITE`, the network and any proxy's certificate |
| `was changed after this statement had read it` | the secret was replaced meanwhile: run the statement again |
| `is for another site, user or provider than when it was attached` | `DETACH` and `ATTACH` again |
| `several Jira secrets for` | name one with `SECRET` in `ATTACH` |
| `no field 'issuelinks'` | issue linking is switched off on the site, or your user may not see it; `links` has nothing to read |
| `Jira's links of issue`, `Jira's link ... of issue` | Jira's answer could lose a link: run it again, and report it if it stays |
| `changed each time while they were read`, `ended early` | comments or worklogs could be missing: run it again; see [comments and worklogs](history.md#comments-and-worklogs) |

Errors of files ([files of issues](reference.md#files-of-issues)):

| Message contains | What to do |
|---|---|
| `does not exist, or secret ... may not see it` | check the key or id of the issue, and your user's rights |
| `is not in them` | the issue is outside `PROJECTS`: attach with its project |
| `is NULL`, `holds a NULL` | a lookup found nothing: `coalesce(..., [])` around a list where no rows are meant, so look up a list of keys, not one key; leave `filename` or `ids` out to have no filter |
| `no attachment ... in the issues given` | the file was deleted, or belongs to another issue: look in `attachments` |
| `more than jira_max_attachment_bytes` | run the `SET` that the message names, or leave the file out with a `WHERE` on `size` |
| `is not there any more`, `its list says` | the file changed or went away while the statement ran: run it again |
| `came without its list of attachments` | the field may be hidden in that project: name the other projects you need with `project_key =` or `IN` (`<>` and `NOT IN` do not keep it from being read), or leave the issue out of the list |
| `Jira's attachments of issue` | Jira's answer could lose a file: run it again, and report it if it stays. Attachments may be switched off on the site |
| `attachments is not supported` | add a file with `INSERT INTO <catalog>.uploads`; delete one with `jira_request` in a catalog with `ALLOW_DELETE` |
| `a value of DuckDB holds at most` | the file is too long to be read into DuckDB: leave it out with a `WHERE` on `size` |
| `uploads only takes INSERT` | read `attachments`, or `jira_attachment_content` for the bytes |
| `UPDATE uploads is not supported`, `DELETE FROM uploads is not supported` | Jira cannot change a file: delete it with `jira_request` in a catalog with `ALLOW_DELETE`, and insert it anew |
| `MERGE and ON CONFLICT are not supported for uploads` | Jira keeps files of the same name: leave out those that are there with an [anti-join](reference.md#uploading-files) by `issue_id` and `filename` |
| `the files are known after COMMIT` | `RETURNING` is not supported: `SELECT id, key FROM jira_last_commit()` |
| `needs issue_key or issue_id, filename, and content` | name the missing column, or filter out the rows where it is NULL |
| `is not the key of an issue`, `is not the id of an issue`, `name two different issues` | correct `issue_key` or `issue_id` |
| `Jira would store '...' as '...'` | a name for `uploads`: `parse_filename(filename)` for a path, `replace` for another character |
| `the filename is empty`, `has a control character`, `not valid UTF-8`, `characters; Jira takes at most`, `bytes in UTF-8` | give the file a shorter or a clean name |
| `is not a media type` | `mime_type` such as `application/xml`, without parameters, or leave it out |
| `content is JSON` | cast it: `content::VARCHAR` |
| `its attachments cannot be read` | at `COMMIT` Jira gave no list of files for this issue, so none was sent to it: run it again; attachments may be switched off on the site |
| `attachments are switched off on this site` | an administrator of Jira can switch them on |
| `this site takes at most` | the file is larger than the site allows: leave it out, or have the limit raised |
| `a transaction holds at most 256 MB`, `would hold more than 256 MB` | upload [fewer files](reference.md#uploading-files) in one transaction; one file over 256 MB cannot be uploaded from here |
| `where the customer may see a new file`, `where a customer may see a new file`, `may be shown to a customer` | files are not sent to service desks: attach it in Jira |

Errors of `jira_sync` begin with `jira_sync: `. When it refuses or fails, the copy is as it was
([keep a copy](mirror.md)):

| Message contains | What to do |
|---|---|
| `are gone from Jira` | look in Jira and at your user's rights; if the issues were deleted, run once with the `max_delete` or `accept_empty` of the message |
| `does not see project`, `which is not in PROJECTS any more` | [projects that vanish](mirror.md#projects-that-vanish): restore the project or right, or `accept_missing_projects` |
| `another run on`, `has taken over` | wait; after a killed run see [a run that was killed](mirror.md#a-run-that-was-killed) |
| `exists and is not a mirror` | choose another target, or drop the table yourself |
| `mirrors`, `, not` | the copy was made with other options: use another target, or `full := true` |
| `Jira cannot read this JQL` | correct `query`; a field or sprint that it names may be gone |

If `ATTACH` says that a project of `PROJECTS` does not exist, take it out of `PROJECTS`; a copy that had it then asks for
`accept_missing_projects`.

A sandboxed session sends nothing to Jira. DuckDB does not let you turn this back on in the same session:

```sql
SET enable_external_access = false;
SELECT key FROM j.issues LIMIT 1;
```

```text
Permission Error: Jira cannot be reached: enable_external_access is false in this session
```
