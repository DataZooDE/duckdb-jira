# Design: signing in as a user (slice 5)

Status: a design of 2026-12-26, before any code. Spike S-2 is answered (§2). Nothing was measured against Atlassian yet: §12 is what a real
sign-in has to show. The model is `servicenow_login` in duckdb-servicenow; the parts come from `datazoo-http`.

How sure a statement is: **(doc)** Atlassian's documentation, read through a documentation index and a web search, not on the site itself;
**(forum)** reports of users or staff in Atlassian's forums; **(open)** assumed, not measured; **(seen)** shown by an experiment here; **(code)**
read in the source. J-x: [assumptions.md](../assumptions.md), M-x: a measurement.

## In short

```sql
CREATE PERSISTENT SECRET acme (TYPE jira, PROVIDER oauth_authorization_code, SITE 'acme.atlassian.net',
  CLIENT_ID '...', CLIENT_SECRET getenv('JIRA_CLIENT_SECRET'), OAUTH_SCOPE 'read:jira-work read:jira-user write:jira-work');
CALL jira_login('acme');                                    -- opens the browser
ATTACH 'acme.atlassian.net' AS j (TYPE jira);
```

1. A login is named by a random `login_id`, never by a token. So a renewed token changes nothing for statements, transactions and what is remembered.
2. The new refresh token **and the access token** are written to the stored secret at once, over a connection of the extension's own. Both DuckDB
   lines allow it, also in a scan and in a COMMIT (S-2). Before a renewal the stored secret is read from disk, so a second process uses what the
   first one got instead of renewing again.
3. A refresh may be repeated: Atlassian documents 10 minutes in which a used refresh token still works. A dropped answer then costs nothing.
4. The token for a change is fetched **before** the change counts as sent. No token: `not sent`, and never `unknown`.
5. A missing scope is a 401 at the gateway, the same status as an expired token. The two are told apart by the text; only the second renews.
6. No change of the library is needed but one small hook (L-4, §5).

## 1. SQL surface

### Secrets

| Provider | Required | Optional | Written by `jira_login` or a renewal |
|---|---|---|---|
| `api_token` (default) | `SITE`, `EMAIL`, `API_TOKEN` | | |
| `service_account` | `SITE`, `API_TOKEN` | | |
| `oauth_client_credentials` | `SITE`, `CLIENT_ID`, `CLIENT_SECRET` | | |
| `oauth_authorization_code` | `SITE`, `CLIENT_ID`, `CLIENT_SECRET` | `REDIRECT_URI` (`http://localhost:65000/`), `OAUTH_SCOPE` (`read:jira-work read:jira-user`) | `login_id`, `account_id`, `cloud_id`, `granted_scope`, `refresh_token`, `access_token`, `expires_at` |

- **`oauth_client_credentials` has no `OAUTH_SCOPE`**, unlike the table in [duckdb-layer.md](duckdb-layer.md) §2: the scopes are chosen when the
  credential is made in Atlassian's administration, and the documented request has only `grant_type`, `client_id` and `client_secret` (doc). An option
  without effect would mislead. If M-13 shows that `scope` narrows the token, it can be added.
- **The default scopes only read.** Asking for less is the safe default, and Atlassian accepts only scopes that were added to the app (doc). `offline_access`
  is always added and need not be written.
- `redact_keys`: `api_token`, `client_secret`, `refresh_token`, `access_token`. The rest is shown; `login_id` and `cloud_id` give no access.
- `CREATE OR REPLACE SECRET` makes a secret without a login. That is right: it may be for another app or site.
- The user's options do not include the seven written ones: DuckDB refuses them as unknown parameters. So nobody can copy a `login_id` into a second secret.

### `jira_login(secret, open_browser := true, redirect_url := NULL)`

Returns one row: `secret, site, user_id, user_name, granted_scope, stored_in, url`. `stored_in` is `memory` or `local_file`. The steps:

1. External access, the secret's provider, no open transaction (below), `REDIRECT_URI`.
2. `LoopbackListener` binds the port; only then is the address printed and the browser opened (`jira_login_browser_command`, else the default one).
3. `Wait` until the redirect, Ctrl-C or `jira_login_timeout`; then `ExchangeCode`, once.
4. `GET /oauth/token/accessible-resources`: the entry whose `url` is `SITE` gives the cloud id. No such entry: an error, and nothing is stored.
5. `/myself` through the gateway gives the account. A login that cannot read `/myself` is not stored.
6. A new `login_id`; all values are written to the secret in one step; the token store is filled.

- **Without a browser on this computer:** `open_browser := false` returns the `url` at once. A second call with `redirect_url := '<the address the browser
  ended on>'` finishes, in the same process and within `jira_login_timeout`. Pending logins are kept per DuckDB instance and secret, and used once.
- **Not inside `BEGIN`.** The secret is written over another connection, which an open transaction would not see: the user would sign in and then read
  "no login yet" (seen: a statement and a transaction keep their old view). *Rejected:* writing in the user's transaction; a ROLLBACK would throw a login away.
- *Rejected:* opening the browser from ATTACH or a query. A scheduled job would wait for nobody.

### Error texts

`<s>` is the secret's name, quoted as SQL text. What an error of Atlassian says is cleaned by the library: known codes only, no secrets.

| # | Case | Text |
|---|---|---|
| L1 | `SITE` missing | as today: `jira: SITE is required, for example SITE 'acme.atlassian.net'` |
| L2 | `CLIENT_ID` or `CLIENT_SECRET` missing | `jira: CLIENT_SECRET is required for provider oauth_authorization_code: Atlassian gives one to every app, under Settings in the developer console` · for client credentials: `...: it was shown once, when the credential of the service account was made` |
| L3 | `API_TOKEN` missing for a service account | `jira: API_TOKEN is required for provider service_account: a token of the service account, made in Atlassian Administration` |
| L4 | unusable `REDIRECT_URI` | `jira: REDIRECT_URI must be an http:// address on this computer with a port, for example http://localhost:65000/, and the same as the callback URL of your app` |
| L5 | another kind of secret | `jira_login: secret 'acme' uses PROVIDER api_token; only PROVIDER oauth_authorization_code signs in with a browser` |
| L6 | inside a transaction | `jira_login cannot run inside a transaction: COMMIT or ROLLBACK first` |
| L7 | no external access | `jira_login: enable_external_access is false in this session: no browser is started and nothing is sent` |
| L8 | port in use | `jira_login: cannot listen on http://localhost:65000/: the port is in use. End the program that uses it, or give your app another callback URL and set it as REDIRECT_URI` |
| L9 | no redirect in time | `jira_login: no answer from the browser at http://localhost:65000/ within 300 seconds. Open the address printed above in a browser on this computer, or use jira_login('acme', open_browser := false)` |
| L10 | the user or Atlassian says no | `jira_login: Atlassian refused the login (access_denied: <words>)` |
| L11 | the code cannot be exchanged | `jira_login: Atlassian refused the login (<code>: <words>). Check CLIENT_ID, CLIENT_SECRET and REDIRECT_URI of secret 'acme'` · lost: `jira_login: the answer to the login was lost. Run it again` |
| L12 | consent for other sites only | `jira_login: this login is not for acme.atlassian.net, but for <hosts>. Run it again and choose acme.atlassian.net on Atlassian's page` · without any: `... but for no Jira site` |
| L13 | second step without a first, or too late | `jira_login: no login of secret 'acme' is waiting for an address. Start with jira_login('acme', open_browser := false)` |
| L14 | an address of another login | `jira_login: this address does not belong to the login that was started. Start again with jira_login('acme', open_browser := false)` |
| L15 | the secret cannot be written | `jira_login: the login worked, but secret 'acme' could not be stored: <DuckDB's words>. Nothing was kept; correct it and run jira_login again` |
| L16 | the secret was replaced while the browser was open | `jira_login: secret 'acme' was changed during the login. Run it again` |
| L20 | not signed in yet (ATTACH, any statement) | `jira: secret 'acme' has no login yet. Sign in: CALL jira_login('acme')` |
| L21 | refresh token refused | `jira: the login of secret 'acme' has expired or was revoked (invalid_grant: <words>). Sign in again: CALL jira_login('acme')` |
| L22 | another process has signed in anew | `jira: secret 'acme' was signed in again by another process, and the login that this one uses has ended. Restart DuckDB, or CALL jira_login('acme')` |
| L23 | token endpoint does not answer | `jira: Atlassian gave no access token for secret 'acme' (<HTTP 503 or the reason>). The login is still good; try again later` |
| L24 | client refused | `jira: Atlassian refused the app of secret 'acme' (invalid_client: <words>). Check CLIENT_ID and CLIENT_SECRET` |
| L25 | a scope is missing | `Jira 401 on GET /rest/agile/1.0/board: Unauthorized; scope does not match. The login of secret 'acme' lacks a scope for this. It has: read:jira-work read:jira-user. Add the scope to your app and to OAUTH_SCOPE, then CALL jira_login('acme')`. For the two service account providers the end is `Add it to the token or credential in Atlassian Administration`, without `It has` |
| L26 | `READ_ONLY false` and no scope that writes | `ATTACH: the login of secret 'acme' may only read (read:jira-work read:jira-user). To change issues, add write:jira-work to your app and to OAUTH_SCOPE, then CALL jira_login('acme')`; for client credentials it ends as L25 does |
| L27 | cloud id not found | `jira: cannot find the cloud id of acme.atlassian.net: <reason>. Check SITE of secret 'acme'` |
| L28 | token refused right after it was made | `Jira 401 on GET <path>: <words>. The site rejected the login of secret 'acme'. Sign in again: CALL jira_login('acme')`; for `service_account` `Check its API_TOKEN; a token can be expired or revoked` |

- **L26 is checked only if the token answer names its scopes** and none begins with `write:`. A granular scope (`write:issue:jira`) is let through:
  we do not keep Atlassian's table of scopes, and L25 speaks if it is not enough.
- Advice about `EMAIL and API_TOKEN` in today's texts (`LoginAdvice`) goes only to `api_token`.
- `jira_ping` raises L20 to L24 as errors. `ok = false` stays for a site that refused a login; without a token the site was never asked.

## 2. Spike S-2: may the stored secret be written during a statement?

**Yes, on 2.0.1 and on 1.5.6, for temporary and persistent secrets.** Another process's newer token can be read too, but only from the file: DuckDB
keeps its own copy for as long as the process lives. Done with the loadable extension plus throwaway functions in the stock CLIs.

| Question | 2.0.1 | 1.5.6 |
|---|---|---|
| 200 writes from inside a running table scan, on foreign threads, each over a new connection with its own transaction | 200 of 200, at most 1.1 ms | 200 of 200, at most 1.7 ms |
| a new connection sees the new token at once; the file has it | 200 of 200 | 200 of 200 |
| the running statement and an open transaction see it | no, the old one until they end | same |
| written during the COMMIT of a Jira catalog, where no transaction of the caller is left | yes, 0.5 ms | yes, 1.1 and 5.9 ms |
| database file opened read-only; persistent secrets switched off (temporary secret) | works | works |
| the caller's later ROLLBACK | our write stays | same |
| process B, which had read the secret before A wrote | its connections: old token. The file, through a new `LocalFileSecretStorage`: the new one | same |
| reading the file while another process writes all the time | 177,000 reads, no failure | about 10 % find **no file** for a moment |
| two processes writing at once | no failure | 1.4 % fail: `Could not remove file` |
| killed (SIGKILL) while writing all the time, 25 times | file good 25 times | file **gone** 6 times |
| the user has replaced the secret in an open transaction, and we write | `Catalog write-write conflict`, but **our version is already in the file** | the same conflict; the file keeps the user's version |
| we have written, and the user's older transaction replaces the secret | the user gets the conflict, but the file already has the user's version, without our token | the user gets the conflict; the file keeps ours |
| the process ends while a thread still wants to write | not written | not written |

1.5.6 deletes the file and then renames the new one into its place; 2.0.1 only renames (code). The mean write took 0.13 ms (2.0.1) and 0.27 ms (1.5.6), and a
login writes about once an hour, so the 1.5.6 window is small. It is a sentence in the README, not a reason for a file format of our own.

**How a login is written** (`StoredLogin::Write`), as a result:
1. `local_file`: read the file. Its `login_id` must be ours, else stop: the secret was replaced or signed in anew. This also keeps us from writing into the file of a
   replacement that is not committed yet, as DuckDB writes the file before the transaction ends (seen, both lines).
2. New connection, `BEGIN`, read the secret there; `login_id` again; `RegisterSecret` with `REPLACE_ON_CONFLICT`, the same storage and persistence; `COMMIT`.
3. The values are those **of the file** with the new tokens, not those of DuckDB's copy, which can be old.
4. After an error: again up to 5 times, 20 ms apart. Then the login goes on in memory, marked as not stored; the next statement and the next renewal try again. One warning
   in DuckDB's log. A query never fails because its token could not be stored.

**How it is read** (`StoredLogin::Read`): `local_file` from the file, up to 5 times if it is missing for a moment; any other storage over a new connection.
Different `login_id`: nothing for us.

On 2.0.1 a replacement that fails or is rolled back can stay in the file (DuckDB's fault, seen). The next process then finds a secret without a login and says L20.

The primitives were measured; steps 1 to 4 together were not run. Between 1 and 2 a replacement can still slip in; that window is under a millisecond.

*Rejected:* ServiceNow's way, writing after the statement: a scan of hours would keep the only good token in memory. *Rejected:* a file of our own beside the
secret: a second place with tokens, which `DROP SECRET` would leave behind.

## 3. What names a login

| Name | Made of | Used for |
|---|---|---|
| **token identity** | `LoginIdentity`: provider, site, client id, `login_id`; for client credentials the client secret instead; for a static token the token | the process-wide `TokenStore`, the connection pool, `CheckSecret`, `SameLogin` |
| **memory identity** | provider, site, client id, granted scope, `account_id`; for all other providers the token identity | `LoginState`: names, columns, `/myself`, own changes |

- No refresh or access token is in either, so a renewal changes neither. The present `IdentityOf` hashes the token; for `api_token` that stays.
- **Two names, because they answer two questions.** After a new sign-in of the same person the own changes of the last 10 minutes must still be found by a lagging search, but the
  old tokens must not be used. Two people never share anything: their accounts differ.
- The scope is in the memory identity because it can decide what is seen.
- `SameLogin` compares the token identity. In one transaction it cannot change: the statements read the secret in the transaction's view, `jira_login` is refused there, and one from another
  connection is not visible.
- `PresentSite` compares `account_id` where it compares the e-mail address today. A catalog goes on after its user signed in again; if another person did, the error is today's: `... is for another site,
  user or provider than when it was attached. DETACH and ATTACH again`.
- The binding of a mirror is the account id and the site's host, so a mirror started with an API token goes on with the same person's browser login. Nothing changes in `jira_sync`.
- `LoginState` loses its authenticator and redactor to a new `SiteLogin`, one per `Site`. The redactor is one per token identity, as every new token must stay known to all.

## 4. The gateway

- `https://api.atlassian.com/ex/jira/<cloud id>` (doc) replaces the site for all three new providers. The secret and every text keep the site.
- `SiteApi` and `WriteApi` take a **`Base {origin, prefix}`** instead of an origin; `Raw` puts the prefix before the path. `Site::Base()` is where requests go, `Site::Login().origin` stays what the user calls the
  site. Five places outside `jira_site.cpp` make a `CloudWriteApi(site.Login().origin)`; they take `Base()`.
- **The check "to another address than the site's"** compares origin *and* prefix, with a `/` behind the cloud id. On the gateway all sites share one origin: without the prefix a request could reach another site of the same login.
- **The cloud id** must be a UUID before it enters a path. Browser login: from `accessible-resources`, compared by parsed origin. Service account and client credentials: `GET <site>/_edge/tenant_info`,
  sent **without a login**, kept for the life of the instance (forum: the address is not in Atlassian's documentation; M-13). *Rejected:* an option `CLOUD_ID`; it stays the way out if M-13 fails.
- **Errors** show the path without the prefix (`GET /rest/api/3/myself`): the same text for every provider, and the paths that `jira_request` takes. **DuckDB's HTTP log** shows the real address, because a log is for finding out what was sent.
- **Traffic.** Pauses and the governor belong to origin and prefix, not to the shared gateway: one site's 429 must not stop another. The token endpoint gets a governor of its own per client id.
- **External access.** `RequireExternalAccess` before each request stays the only gate, and it is before the first token request too. The switch is all or nothing, so new hosts need no list. The CA file is read once per statement and used
  for all hosts.
- **`self` URLs** in answers will name the gateway. They are never followed; only raw `jira_request` answers show them.
- **`X-AACCOUNTID` and `X-Seraph-LoginReason` may be missing behind the gateway** (open). Everything that needs them already falls back to `/myself`: an empty scan asks once more, and a COMMIT asks after
  every change. That would double the requests of a COMMIT, so M-14 measures it before writing is called done. If they are missing, a 2xx answer to a Bearer token counts as proven for that token: a gateway has no anonymous answers. That must be
  measured too, not assumed.
- **Addresses for tests.** `AtlassianHosts Of(site)` is a pure function: `auth.atlassian.com` and `api.atlassian.com`; for a loopback site, which needs `jira_allow_insecure_loopback`, both are the loopback origin. No setting and no option changes them: whoever could would get the
  client secret. The contract proxy on loopback can so stand in for both.

## 5. Tokens while something runs

`SiteLogin` is our `Authenticator` over the library's process-wide `TokenStore`. For each fetch it makes a small `Grant` that knows the token that was refused:

1. Read the stored login. Its access token is good for more than 60 s and is not the refused one: use it, send nothing.
2. Else `RefreshGrant` with the stored refresh token.
3. Write refresh token, access token and end; only then may the next renewal start (`Grant::Rotated`).

- **The access token is stored too.** Reasons: (a) a report says that a refresh ends the old access token (forum). Two processes that only shared the refresh token would then end each other's access token in turn, and both would fail with 401
  under load. (b) Ten short `duckdb -c` calls would be ten renewals. It adds no risk: refresh token and client secret beside it can do more. `expires_at` is wall clock time; a clock that is wrong costs one 401 and one renewal.
- **A refresh may be repeated:** `Provider::refresh_tokens_rotate = false`. The name misleads; in the library it means "a refresh is repeated like a read", and a new refresh token is still taken and kept (code). Atlassian's rule: a used refresh
  token still works for 10 minutes, "to avoid network concurrency issues" (doc); after that a second use ends the whole login (forum). With `true` one dropped answer costs a login; with `false` it costs nothing within 10 minutes, and after them the login was lost
  anyway. M-14 checks it; if it is wrong, the constant becomes `true` and L21 gets the library's "answer was lost".
- **Ctrl-C** does not cut a renewal that is out: it gets up to 10 s to bring its token home. All waits end after 30 s with L23.
- The grant holds the `DatabaseInstance` from the first byte until the token is stored; if the instance is gone before, nothing is sent. A process that ends in that moment loses the new token (seen); the old one works for the 10 minutes.
- Client credentials: `ClientCredentialsGrant`, in memory only. Access tokens last 60 minutes (doc) and cost nothing to get again. Service account: a fixed Bearer.
- `LoginError` becomes a DuckDB error with the texts L20 to L24 in `SiteLogin`, not in each caller; cancelled becomes `InterruptException`.

**Library, L-4:** `Policy::renew`, a function that says whether a 401 is worth a new token; empty: always, as today. We say no for a missing scope. Without it each such statement would spend a renewal and send its request twice. L-4 is about ten lines and its own test.

### Long scan

Any stream that finds the token within 60 s of its end renews it; the others wait and share the result. A 401 in between: one renewal, and the request again; all reads, also POST, are `Repeat::SAFE`. If it is refused twice the scan ends with L28. No row is lost
or read twice, as a page is sent whole. Open: whether a `nextPageToken` survives a new access token (M-14). If not, a scan would have to start its ranges again behind the last row; that would be a change of `jira_issue_scan.cpp` and is not planned before it is known.

### COMMIT

As built, an exception while a token is fetched is caught after `may_be_out = true` and reported as `LOST`, so `unknown` (code, `jira_site_write.cpp`). The rule:

| Moment | What happens | Reported |
|---|---|---|
| before the first request | `LOGIN` cannot get a token: the flush is `NotStarted` | every change `skipped`, `not sent: ` + L20 to L24 |
| before a change | `Try` fetches the token itself, **before** `may_be_out`; the exchange gets exactly that token | this change and all later ones `skipped`, `not sent: ...`; the earlier ones stay `applied` |
| the change is answered 401, not for a scope | nothing ran: a 401 means "not applied" (RFC 9110, 15.5.2). One new token, then once more. With `look_again` it is `NOT_SENT` with a pause of 0 instead, so the flush reads the issue again first | as the second answer says; no token: `not sent: ...` |
| 401 for a scope | no renewal | `skipped`, `not sent: ` + L25; the COMMIT stops, as every later change would need the scope too |
| the answer to a change is lost, and then there is no token to look for it | the change was sent, so `unknown` is right | `unknown`, and the reason why it could not be looked for |

- `Reply` gets no new kind: `NOT_SENT` with `login = DEAD` says "no use in trying again". `VerdictOf` must respect that; today it ignores `login` unless there was an answer, and a `look_again` change would be tried 5 more times with growing pauses.
  L23 is such a stop too: the token request has done its own retries.
- **"Never unknown"** is a property of `test_flush_random.cpp`: whatever the order of replies, a change for which only `NOT_SENT` was reported ends as `skipped` or `rejected`.
- A token that ends during a long create does not matter: it is checked when the request arrives (open), and it had 60 s left.
- `Site::ForCommit` reads no secret, and that stays. `SiteLogin` reads the stored login over a connection of its own, which works in a COMMIT (seen).

### Mirror run

`jira_sync` runs on an internal connection of the same instance, and its scans use the same `SiteLogin`. Tokens are written at once, not in the run's transaction, so a run that fails keeps its login. If no token can be had: the run ends with `jira_sync: ` + L20 to L24, the target is as before, and the next run goes
on. Nothing is removed without the two proofs, and both need a token. A missing scope is an error (401), not a shorter list, so it cannot look like deleted issues; M-14 checks that for `read:jira-user` and for fields.

## 6. Two processes with one secret

Allowed, for a persistent secret. No lock file: the stored login is read right before a renewal, and the 10 minutes cover two that start at the same moment. Then both get a token, the last one written stays, and the other process takes it over at its next renewal.

| Case | Result |
|---|---|
| A renews; B's token ends or is refused | B reads A's access token from the file; no renewal |
| both renew within the same second | both work (doc, for the reuse; whether both *new* refresh tokens stay good is open, M-14) |
| B signs in again as the same or another person | A goes on with its own tokens until they are refused, then L22 |
| the secret was dropped or replaced by B | A goes on in memory and stores nothing; at the end L21 |
| two temporary secrets, two processes | two logins, nothing shared |

If M-14 shows that two new refresh tokens end each other, a lock file beside the secret comes in: DuckDB's file system has locks on all platforms. *Rejected now:* it brings its own faults (killed owner, network drives) for a case the documentation covers.

## 7. Scopes

| Work | Scope | Source |
|---|---|---|
| issues, projects, comments, worklogs, changelog, fields, JQL, `/mypermissions` | `read:jira-work` | doc for the endpoints looked up; the full list is part of M-14 |
| `/myself`, `/users/search` | `read:jira-user` | doc for `/users/search`, open for `/myself` |
| every change, also delete, comment, worklog, link and the marker property | `write:jira-work` | open, each one |
| `boards` | `read:board-scope:jira-software`, `read:project:jira` | doc; Jira Software has no classic scopes |
| `sprints` | `read:sprint:jira-software`, and those of `boards` | doc |

- Reports disagree whether classic and granular scopes work in one token, and whether the Agile API works at all with a service account (forum). So boards and sprints with these logins are promised only after M-13 and M-14.
- Names of a sprint or board filter that need these lists give L25 too; the rest of the site works without them.
- **What a missing scope looks like:** 401 with `{"code":401,"message":"Unauthorized; scope does not match"}` (forum, many reports). `MissingScope(status, body)`: status 401 and `scope does not match` in the message, ignoring case. `ParseError` already reads this shape (code).
  If Atlassian changes the words, the effect is one useless renewal and L28 instead of L25.
- The rights of the user still apply on top of the scopes; a 403 or 404 keeps today's texts.

## 8. Security

| Threat | Rule | Test |
|---|---|---|
| another program or page answers in the browser's place | random `state`, compared in constant time; every other request changes nothing and gets a fixed page | wrong, missing and repeated `state` |
| another program gets the code | the listener has `127.0.0.1` and `::1` before the browser opens; a port in use is an error, never another port; no port sharing | squatters on either address |
| a stolen code | it is useless without the client secret. **PKCE is not sent**: it is not in Atlassian's documentation for apps, and an unknown parameter could break the login. If M-14 shows that it does no harm, `pkce` becomes `true` | the authorize request has no `code_challenge` |
| the login page shows what it was sent | fixed text | request with markup |
| tokens in texts | the redactor learns client secret, code, refresh and access tokens before they are sent or used, in all encodings | every error text and the HTTP log searched for each secret the mock has seen |
| **never logged or shown** | tokens, code, `state`, client secret, `Authorization`, bodies of token requests and answers, the pasted address. The HTTP log has method, address without the values of parameters, status and time | same |
| the printed address | it holds client id, scopes, redirect and `state`. It goes to the terminal and into `url`, as the user has to open it; not into a log | mock SQL |
| the client secret goes elsewhere | only to the token address, which is fixed (§4), over TLS; redirects are not followed | second mock sees nothing |
| the access token goes elsewhere | only to the gateway's origin, and only under the prefix of the cloud id | Catch2, two sites in the mock |
| consent for a site other than `SITE` | L12, nothing stored | two sites |
| a program started through a setting | `jira_login_browser_command`: absolute path, `SET GLOBAL` only, `execv` without a shell, not without external access | as ServiceNow |
| tokens on disk | DuckDB writes persistent secrets **unencrypted**, with rights for the owner only. The README says so and recommends a temporary secret where that matters | docs |
| a token lives on after `DROP SECRET` | memory is cleared with the instance; a revocation is done by the user in the Atlassian account. The README names the place. *Rejected:* a `jira_logout`: no documented address revokes a token | docs |

## 9. What the mock needs

One module `mock/mock_jira/oauth.py`, on the mock's own origin. A second site with its own cloud id, so that a wrong prefix is seen. Numbers continue at J-170.

| Id | Behaviour | Known from |
|---|---|---|
| J-170 | `GET /authorize`: `audience`, `client_id`, `scope`, `redirect_uri`, `state`, `response_type=code`, `prompt=consent` are all required; answers with a redirect with `code` and `state` | doc; what an error looks like: open |
| J-171 | `redirect_uri` must equal the app's callback URL; `http://localhost:<port>/` is allowed | doc; localhost: open |
| J-172 | `POST /oauth/token` takes JSON with `client_id` and `client_secret`; answers `access_token`, `expires_in`, `scope`, and `refresh_token` only with `offline_access` | doc |
| J-173 | a code works once and for a short time | open (OAuth standard) |
| J-174 | a refresh gives a new refresh token; the used one works for 10 minutes more, then its use ends the login | first part doc; ending all tokens: forum |
| J-175 | a bad refresh token: **403** `{"error": "invalid_grant", "error_description": "Unknown or invalid refresh token."}` | doc; also seen by users: `unauthorized_client` with `refresh_token is invalid` (forum), which becomes L24, not L21 |
| J-176 | a refresh ends the access token before it; a switch, as the mock must be able to do both | forum |
| J-177 | `GET /oauth/token/accessible-resources`: a list of `id`, `url`, `name`, `scopes`; several sites are possible | doc; that `url` is the plain `https` address of the site: open |
| J-178 | `/ex/jira/<cloud id>/rest/...` serves the REST API with Bearer; an unknown cloud id is 404 | doc; the 404: open |
| J-179 | an expired or unknown access token at the gateway is a 401 with a JSON body | open; J-13 saw 403 for a made-up Bearer **at the site's own address** |
| J-180 | a missing scope: 401 with the text of §7 | forum |
| J-181 | the gateway passes `X-AACCOUNTID` on; a switch for without | open |
| J-182 | `GET /_edge/tenant_info` gives `{"cloudId": ...}` without a login | forum |
| J-183 | client credentials: `grant_type=client_credentials` at the same token address, 3600 s, no refresh token | doc |
| J-184 | a service account's API token is a Bearer for the gateway and is refused at the site's address | doc; how it is refused: open |
| J-185 | a `nextPageToken` goes on with a new access token | open |

Controls: `token_ttl`, `leeway`, `refresh_ends_access`, `consent` (as whom, denied, for which sites), `scopes_of_app`, `account_header`, `revoke`; faults on `/oauth/token` (drop before or after it acted, 503, HTML, slow). The request log keeps, for a token request, the grant, a hash of the token and
whether it was reused, not the token. Scopes are checked per path from one table; an unknown path is an error in strict mode.

## 10. Tests, stories first

1. **`test/sql/stories/my_own_login.test`** (slice 5): secret, ATTACH before the login (L20), `jira_login`, `jira_ping` names the user, an open issue of `currentUser()` is read, the write ATTACH is refused for its scope (L26), a new login with the scope, one UPDATE and one comment, read back, a mirror is
   loaded and brought up to date, and another person's login does not go on with it.
2. **`test/sql/stories/service_job.test`**: `service_account` and `oauth_client_credentials` read and mirror without a browser; a board without its scope (L25).
3. **`mock/e2e/test_login.py`**, stock CLI, both lines: a second process works without a login and **without a token request**; the token renewed in process 1 is used by process 2; two processes with `token_ttl` of 2 s and `refresh_ends_access`, both scanning and both without an error; killed after the token answer, then a new process;
   Ctrl-C while waiting frees the port; Ctrl-C during a renewal keeps the login; ports in use on either address; the page echoes nothing; a sandboxed session starts no program; no secret of the mock in any output or log.
4. **`mock/e2e/test_login_commit.py`**: token endpoint down before, between and after the changes of a COMMIT: `skipped` and `not sent`, never `unknown`, and the mock saw no change; an answer lost and then no token: `unknown`.
5. **Mock SQL:** `login.test` (every text L5 to L16), `secrets_oauth.test` (L1 to L4, redaction, no option `SCOPE`), `gateway.test` (paths, errors without prefix, log with it, two sites, pause of one site), `login_scopes.test`, `login_renewal.test` (scan over three token lives: rows equal to those with an API token; one renewal at a time with 16
   streams; the same after a dropped token answer), `login_sync.test` (token gone in mid-run: target unchanged; a mirror started by token goes on after a login).
6. **C++ with DuckDB** (`test/duckdb`): `test_stored_login.cpp` for every row of the table in §2 that is a case of ours, on both lines; `test_site_login.cpp`: identities, own changes after a new login, another user, instance closed during a renewal.
7. **Catch2:** hosts and base, the cloud id, `MissingScope`, `accessible-resources`, the text for each `LoginProblem`; flush: `NOT_SENT` with a dead login, and the property of §5.
8. **pytest** for the mock, one per row of §9. **ThreadSanitizer** locally over `login_renewal` and `test_site_login`.
9. **Contract**, by hand with a person at the browser (§12).

## 11. Work packages

Every package: red first, both lines, no file of another package. **[S]** needs the stronger reviewer.

| Package | Files | After | Done when |
|---|---|---|---|
| **L-4** Library | `datazoo-http`: `exchange.{hpp,cpp}`, its test | – | `Policy::renew`; pin moved here |
| **5M** Mock | `mock/mock_jira/oauth.py` (new), `auth.py`, `app.py`, `control.py`, `mock/tests/test_oauth.py` | – | §9; the REST tests pass through the gateway as well |
| **5A** Pure | `src/{include,pure}/jira_gateway.*` (new: hosts, `Base`, cloud id, sites, `MissingScope`, scope checks), `jira_login_text.*` (new: L20 to L28), `jira_site_api.*`, `jira_write_api.*`, their Catch2 tests | – | an `Origin` still converts to a `Base`, so nothing else changes yet |
| **5F** Flush | `src/pure/jira_flush.cpp`, `jira_flush.hpp`, `test_flush.cpp`, `test_flush_random.cpp` | – | `NOT_SENT` with a dead login; the property |
| **5W** Stored login **[S]** | `src/{include,ext}/jira_stored_login.*` (new), `test/duckdb/test_stored_login.cpp` | – | §2, both lines |
| **5S** Secrets | `src/ext/jira_secret.cpp`, `jira_site.hpp` (`Credentials` only), `secrets_oauth.test` | 5A | all four providers; `ReadSecret` gives their fields |
| **5L** Site and tokens **[S]** | `src/{include,ext}/jira_site_login.*` (new), `jira_site.{hpp,cpp}`, `jira_site_write.{hpp,cpp}`, the five callers of `CloudWriteApi`, `test_site_login.cpp`, `test_site_write.cpp`, `gateway.test` | L-4, 5A, 5F, 5S, 5W, 5M | §3 to §5; `service_account` and client credentials work |
| **5B** Browser | `src/ext/jira_login.cpp` (new), `jira_register.hpp`, `jira_extension.cpp`, `scripts/test_browser*.sh` (new), `with_mock.sh`, `login.test` | 5L | §1 |
| **5C** ATTACH and ping | `jira_catalog.cpp`, `jira_ping.cpp`, `login_scopes.test` | 5L | L20, L25, L26 |
| **5T** End to end | `mock/e2e/test_login*.py`, `login_renewal.test`, `login_sync.test`, the two stories, `test/sql/SLICE` | 5B, 5C; the stories are written first and stay red | §10 |
| **5D** Docs | `docs/connect.md`, `errors.md`, `reference.md`, `decisions.md`, `assumptions.md`, the skills | 5B | examples run |
| **5R** Real site | `mock/contract/proxy.py`, `guard.py`, `oauth_probe.py` (new) | 5M | §12, with the user |

At once: L-4, 5M, 5A, 5F, 5W and the probe of 5R, six people. Then 5S, then 5L, the one narrow place; then 5B, 5C and 5D together, then 5T. The probe should run **before 5L ends**: its answers can change three constants (`refresh_tokens_rotate`, `pkce`, how a login is proven) and, if J-185 is wrong, the scan.

## 12. What a real sign-in must show

By hand, with one consent in the browser, on the test site, through `oauth_probe.py`. It prints status, names of members and yes or no, never a value. Client id and secret come from `.env` (`JIRA_TEST_CLIENT_ID`, `JIRA_TEST_CLIENT_SECRET`), the service account's from `JIRA_TEST_SERVICE_TOKEN`.

| # | Question | If not as assumed |
|---|---|---|
| M-14a | Is `http://localhost:65000/` accepted as a callback URL and matched exactly? | another default for `REDIRECT_URI`, or pasting only |
| M-14b | Shape of the token answer: `scope`, `expires_in`, a refresh token | L26 falls away |
| M-14c | Is a login with PKCE accepted? With a wrong verifier refused? | `pkce` stays off |
| M-14d | Two refreshes with one token within a minute: does each work, and do both *new* refresh tokens work afterwards? | `refresh_tokens_rotate = true`; a lock file |
| M-14e | Does a refresh end the older access token? | the stored access token stays, for fewer renewals |
| M-14f | Gateway: an expired, a revoked and a made-up token, and a missing scope: status, body, `X-AACCOUNTID`, `X-Seraph-LoginReason` on 200, 204, 401, 404 | `MissingScope`, `Policy::renew`, the proof of a login |
| M-14g | Does a page token go on with a new access token? | the scan starts ranges again |
| M-14h | Which scope does each request of the extension need: all of `SiteApi` and `WriteApi`, once with the classic scopes only, once with the granular ones added | §7, the README's line for `OAUTH_SCOPE` |
| M-14i | Without `read:jira-user`: errors, or issues with missing members? | an extra check at the login |
| M-14j | `accessible-resources`: does `url` equal the site? With consent for a second site? | the comparison in step 4 |
| M-14k | After the consent is taken back in the account: status and body of a refresh and of a request | L21 |
| M-14l | The stories with this login through the proxy, one COMMIT and one mirror run longer than an access token lives | – |
| M-13 | Service account: `tenant_info`, Bearer, `/myself`, search, one write, `/board`; the same with client credentials, and whether `scope` in the request matters | an option `CLOUD_ID`; `OAUTH_SCOPE` |

The 10 minutes themselves (a use after 11 minutes ends the login) cost one more sign-in and are measured last.

## 13. Decisions for the user

1. **Who makes the app?** Each user or company makes its own in Atlassian's developer console and enters id and secret (as designed). An app of ours for everybody would need our client secret in a public binary. *Recommended: their own*, with a guide in `connect.md`.
2. **The access token is stored in the secret as well** (§5). *Recommended: yes.*
3. **Default scopes only read** (§1). The other choice is `write:jira-work` in the default, so that the first login can write; it asks every reader for more than needed. *Recommended: reading only.*
4. **For the measurement:** an app with the callback `http://localhost:65000/` and the scopes of §7, about ten minutes at the browser, and if possible a service account.
