# Design: signing in as a user (slice 5)

Status: a design of 2026-12-26, revised after a review; of the code only headers and stubs exist (§11). Spike S-2 is answered (§2). Nothing was measured against Atlassian yet: §12 is what a real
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
   first one got instead of renewing again. No refresh token is sent while the file cannot be written.
3. A refresh may be repeated: Atlassian documents 10 minutes in which a used refresh token still works. A dropped answer then costs nothing.
4. The token for a change is fetched **before** the change counts as sent. No token: `not sent`, and never `unknown`. A 401 from a proxy stays `unknown`.
5. A missing scope is a 401 at the gateway, the same status as an expired token. The two are told apart by the text; only the second renews.
6. No change of the library is needed but one small hook (L-4, §5).
7. Atlassian knows **one grant per app and account**, not one per login (doc). Two logins of one person with one app are not independent (§6).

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
- `CREATE OR REPLACE SECRET` makes a secret without a login. That is right: it may be for another app or site. It is also the only way to change `OAUTH_SCOPE`: DuckDB cannot
  alter a secret. So every text that asks for another scope names both steps, the new secret and the new login.
- **`granted_scope` is fixed at the login** and is the `scopes` of the site's entry in `accessible-resources`, not the `scope` of a token answer: a grant can cover several sites, each with
  scopes of its own (doc). A renewal does not change it.
- DuckDB 2.0 can keep a secret for one connection or one transaction only (`transaction` and `connection` storage, code). Our own connection cannot see such a secret, so a login cannot be kept in it: L30.
- The user's options do not include the seven written ones: DuckDB refuses them as unknown parameters. So nobody can copy a `login_id` into a second secret.

### `jira_login(secret, open_browser := true, redirect_url := NULL)`

Returns one row: `secret, site, user_id, user_name, granted_scope, stored_in, url`. `stored_in` is `memory` or `local_file`. The steps:

1. External access, the secret's provider, no open transaction (below), `REDIRECT_URI`. The stored secret is read and must be writable: nobody should consent for nothing.
2. `LoopbackListener` binds the port; only then is the address printed and the browser opened (`jira_login_browser_command`, else the default one).
3. `Wait` until the redirect, Ctrl-C or `jira_login_timeout`; then `ExchangeCode`, once.
4. `GET /oauth/token/accessible-resources`: the entry whose `url` is `SITE` gives the cloud id and `granted_scope`. No such entry: an error, and nothing is stored. Sites of earlier
   consents are in the list as well; they are ignored.
5. `/myself` through the gateway gives the account. A login that cannot read `/myself` is not stored.
6. A new `login_id`; all values are written to the secret in one step; the token store is filled. If the secret has other options or another `login_id` than in step 1, somebody replaced it or
   signed in meanwhile: L16. New tokens alone are only a renewal.

- **Without a browser on this computer:** `open_browser := false` returns the `url` at once. A second call with `redirect_url := '<the address the browser
  ended on>'` finishes, in the same process and within `jira_login_timeout`. Pending logins are kept per DuckDB instance and secret, and used once.
  The pasted address is SQL text, so it can stay in the shell's history, and it holds the code. That code is of no use without the client secret, and works once. `connect.md` says so.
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
| L9 | no redirect in time | `jira_login: no answer from the browser at http://localhost:65000/ within 300 seconds. Open the address printed above in a browser on this computer, or use jira_login('acme', open_browser := false). If Atlassian showed an error page, compare the callback URL and the client id of your app with REDIRECT_URI and CLIENT_ID` |
| L10 | the user or Atlassian says no | `jira_login: Atlassian refused the login (access_denied: <words>). Run it again and accept`; for `invalid_scope` `Add the scopes of OAUTH_SCOPE to your app under Permissions` |
| L11 | the code cannot be exchanged | `jira_login: Atlassian refused the login (<code>: <words>). Check CLIENT_ID, CLIENT_SECRET and REDIRECT_URI of secret 'acme'` · lost: `jira_login: the answer to the login was lost. Run it again` |
| L12 | consent for other sites only | `jira_login: this login is not for acme.atlassian.net, but for <hosts>. Run it again and choose acme.atlassian.net on Atlassian's page` · without any: `... but for no Jira site` |
| L13 | second step without a first, or too late | `jira_login: no login of secret 'acme' is waiting for an address. Start with jira_login('acme', open_browser := false)` |
| L14 | an address of another login | `jira_login: this address does not belong to the login that was started. Start again with jira_login('acme', open_browser := false)` |
| L15 | the secret cannot be written | before the browser opens: `jira_login: secret 'acme' cannot be written: <DuckDB's words>. Correct it first: a login that is not stored would be lost` · after it: `jira_login: the login worked, but secret 'acme' could not be stored: <DuckDB's words>. Nothing was kept; correct it and run jira_login again` |
| L16 | the stored secret changed between the start and the end of this `jira_login`, and in no other case | `jira_login: secret 'acme' was changed during the login. Run it again` |
| L20 | not signed in yet (ATTACH, any statement) | `jira: secret 'acme' has no login yet. Sign in: CALL jira_login('acme')` |
| L21 | refresh token refused | `jira: the login of secret 'acme' has expired or was revoked (invalid_grant: <words>). Sign in again: CALL jira_login('acme')` |
| L22 | the stored secret holds another login than this statement (§6); it has been read in | `jira: secret 'acme' was signed in again while this statement ran. Run the statement again` · if DuckDB's copy cannot be changed: `jira: secret 'acme' was signed in again by another process, and this one cannot take the login over: <DuckDB's words>. Correct it, or restart DuckDB` |
| L23 | no usable answer from the token endpoint | the request surely did not arrive: `jira: Atlassian gave no access token for secret 'acme' (<reason>). The login is still good; try again later` · it may have arrived (no answer, or a 5xx): `... (<HTTP 503 or the reason>). Try again within 10 minutes: the renewal may have worked, and then the old login ends` |
| L24 | client refused | `jira: Atlassian refused the app of secret 'acme' (invalid_client: <words>). Check CLIENT_ID and CLIENT_SECRET`; for client credentials `the credential of secret` |
| L25 | a scope is missing | `Jira 401 on GET /rest/agile/1.0/board: Unauthorized; scope does not match. The login of secret 'acme' lacks a scope for this. It has: read:jira-work read:jira-user. Add the scope to your app, CREATE OR REPLACE the secret with it in OAUTH_SCOPE, then CALL jira_login('acme')`. For the two service account providers the end is `Add it to the token or credential in Atlassian Administration`, without `It has` |
| L26 | `READ_ONLY false` and no scope that writes | `ATTACH: the login of secret 'acme' may only read (read:jira-work read:jira-user). To change issues, add write:jira-work to your app, CREATE OR REPLACE the secret with it in OAUTH_SCOPE, then CALL jira_login('acme')`; for client credentials it ends as L25 does |
| L27 | cloud id not found | `jira: cannot find the Atlassian site behind acme.atlassian.net: <reason>. Check SITE of secret 'acme'` |
| L28 | token refused right after it was made | `Jira 401 on GET <path>: <words>. The site rejected the login of secret 'acme'. Sign in again: CALL jira_login('acme')`; for `service_account` `Check its API_TOKEN; a token can be expired or revoked` |
| L29 | a renewal is needed, but its result could not be stored | `jira: the access token of secret 'acme' has ended, and a new one could not be stored: <DuckDB's words>. Nothing was renewed, so the login is still good. Correct it and run the statement again` |
| L29 | after a renewal that could not be stored: the good tokens are in this process only | `jira: the login of secret 'acme' was renewed but could not be stored: <DuckDB's words>. It is only in this DuckDB process: correct that and run the statement again before you close DuckDB` |
| L30 | the secret belongs to one connection or transaction (2.0 only) | `jira: secret 'acme' exists only in this connection, so a login cannot be kept in it. Make it with CREATE SECRET or CREATE PERSISTENT SECRET` |

- **L26 is checked only if the scopes are known** and none begins with `write:`. A granular scope (`write:issue:jira`) is let through:
  we do not keep Atlassian's table of scopes, and L25 speaks if it is not enough.
- Advice about `EMAIL and API_TOKEN` in today's texts (`LoginAdvice`) goes only to `api_token`.
- **L20 to L24, L27 and L29 begin with `jira: ` and pass through every function unchanged.** `jira_sync` adds its name only to its own errors (code: `Fail` in `jira_sync_run.cpp` rethrows), so there
  is no `jira_sync: jira:`. In the text of a COMMIT the prefix `jira: ` goes, as `not sent: ` does today.
- **ATTACH before the first login is an error here** (L20): ATTACH asks `/myself` and the fields. In the ServiceNow extension it works. This goes into `decisions.md`.
- All of them are `IOException`, which ends an open transaction: "run the statement again" then sees the new secret.
- `jira_ping` raises L20 to L24 and L29 as errors. `ok = false` stays for a site that refused a login; without a token the site was never asked.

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

**How a login is written** (`StoredLogin::Keep`), as a result. **A secret in memory has no file and belongs to this process alone:** steps 1, 3 and 5
fall away, step 2 reads over a new connection, and only the user can get in the way, by a replacement (`REPLACED`) or `DROP SECRET` (`DROPPED`). When the process ends, the login is gone.

1. **Before a refresh token is sent** (`CheckWritable`): a file of the same size is written, synced and removed beside the secret's file, with a name that does not end in `.duckdb_secret`, as DuckDB
   reads all that do. The secret's own file is not touched. If that fails: L29, and nothing is sent. The reason: a renewal that is never stored leaves the used token in the file, and whoever
   sends that one after the 10 minutes is refused and has to sign in again (measured, J-174). A renewal that is still only in memory is stored first.
2. **After the answer:** read the file and keep its content. No file: the secret was dropped, nothing is written, the login goes on in memory. Another `login_id`: `REPLACED`. This also
   keeps us from writing into the file of a replacement that is not committed yet, as DuckDB writes the file before the transaction ends (seen, both lines).
3. **Is the file's refresh token one that this process has already sent?** Then it is older than ours, and ours is written. If not, another process has renewed and was faster: its tokens are used,
   ours are dropped, nothing is written (`NEWER`). So all processes end up with one token.
4. New connection, `BEGIN`, read the secret there; `login_id` again; `RegisterSecret` with `REPLACE_ON_CONFLICT`, the same storage and persistence; `COMMIT`. The values are those **of the file** with
   the new tokens, not those of DuckDB's copy, which can be old.
5. **After an error of ours:** 1.5.6 deletes the file before it writes the new one (code), so a failed write can leave none. Then the old file is put back (as built, 1 and 2). Start again at step 2. Up to 5 times, 20 ms apart. Then
   `FAILED`: the login goes on in memory, marked as not stored; the next statement and the next renewal try again first. One warning in DuckDB's log. The query does not fail for it.

Step 3 asks "sent from here?" and not "is it the token this renewal started from?". The two differ if an old token gets back into the file, as when another process writes back what it had read a moment
before: by the second rule we would take that old token over, by the first we replace it. The library remembers what was sent (`TokenStore::Spent`).

**How it is read** (`StoredLogin::Look`): `local_file` from the file, again for 100 ms if it is missing for a moment; `memory` over a new connection. An access token from the file is not used
while this process holds one that it could not store yet: its own is newer.

**How another process's login is taken over** (`StoredLogin::TakeOver`): DuckDB has no call that reads a file again, so what the file holds is registered as in step 4. That writes the same content once more.

On 2.0.1 a replacement that fails or is rolled back can stay in the file (DuckDB's fault, seen). The next process then finds a secret without a login and says L20.

**As built (package 5W), different from the steps above, with the reason:**

1. Before DuckDB writes, the old bytes are written and synced to `<file>.tmp-<uuid>`. After a failure this second file is moved back. A move needs no room on the disk; writing the file again would, and a full disk is the likely failure.
   If nothing can be opened any more (no descriptors left, 1.5.6), the move is tried all the same. If the move fails too, the second file stays, and the process puts it back before each later try: a file that we have lost ourselves is `FAILED`, never `DROPPED`, and `Look` says
   where the content is. If the process ends first, or is killed during a write, `<file>.tmp-<uuid>` stays with the tokens in it; `DROP SECRET` does not remove it.
2. What is put back are the old tokens, not the new ones; the next try writes the new ones. The contract is "the old state or the new one", and only the old bytes are there without room for a new file.
3. "No file" counts only after 100 ms, for a write as for a read: on 1.5.6 another process may just be writing.
4. `REPLACED` can write DuckDB's own copy back into the file. 2.0.1 writes the file before it finds a conflict, so our login may have covered the user's replacement there. A `login_id` never comes twice, so the copy is the newer one.
5. `DROPPED` can remove a file, for the same reason: only the one we put back ourselves, and only if it still has those bytes.
6. One mutex for the process around `Keep`, `SignIn` and `TakeOver`: two writes at once are only conflicts for DuckDB. Other processes are not held up.
7. In memory, an open transaction in which the user changes the secret gives `FAILED`, not `REPLACED`: it is not known before the commit how it ends. The login stays with this process and is written later.
8. `CheckWritable` writes the size of the file and 16 KB: a first login has no tokens in the file yet, so the file grows.
9. A secret in another storage (another extension's) has an error of its own: `jira: secret 'x' is in the secret storage 'y', where a login cannot be kept. Make it with CREATE SECRET or CREATE PERSISTENT SECRET`.

**The user's `DROP SECRET` or replacement at the same moment.** A test runs all orders of "the user's transaction begins, commits" and our steps. In memory the user always wins, on both lines. On 2.0.1 our write can put a file back over a change
that is not committed yet; whether it will be, nobody can know. So the process remembers what it put back and what DuckDB's copy was then. After its last try, and before the next write of a login, it looks whether the copy has changed since, and
then takes that file away or writes the user's version. *What stays open, 2.0.1 only:* the user's statement ran in the moment between our last look and our write, its transaction stays open for longer than our five tries (at least 80 ms), and the
process ends before it writes this secret's login again. Then the next process finds the old secret.

**What stays open between processes:** between the last look and the write another process can write, and ours then covers it. The window is under a millisecond, and
a renewal comes once an hour. If a renewal is covered by the older token, the process that made it puts it right at its next renewal (step 3), unless it has ended by then; then the next one finds a used token, and the login ends
with L21. The lock of §6 closes it between processes that can take it; what is left is a user who replaces the secret in that moment, and a folder without locks.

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
- `PresentSite` first checks that there is a login (L20): a replaced secret has no account yet, and "another user" would be wrong. Then it compares `account_id` where it compares the e-mail address today. A catalog goes on after its user signed in again; if another person did, the error is today's: `... is for another site,
  user or provider than when it was attached. DETACH and ATTACH again`.
- The binding of a mirror is the account id and the site's host, so a mirror started with an API token goes on with the same person's browser login. Nothing changes in `jira_sync`.
- `LoginState` loses its authenticator and redactor to a new `SiteLogin`, one per `Site`. The redactor is one per token identity, as every new token must stay known to all.
- **`SiteWriter` has a second redactor**, for bodies, without the e-mail address; today it is filled once from the secret (code). It comes from `SiteLogin::Bodies()` instead and learns each renewed token.
- **The tokens go with their last user.** The `TokenStore` lives as long as the process; when the last `SiteLogin` of a token identity goes, in any instance, `Forget` is called. An attached catalog keeps one, so tokens stay between statements;
  `DETACH` and the end of the instance remove them. Exception: tokens that could not be stored yet stay, or the login would be lost. What was sent stays known as a hash (`Spent`).

## 4. The gateway

- `https://api.atlassian.com/ex/jira/<cloud id>` (doc) replaces the site for all three new providers. The secret and every text keep the site.
- `SiteApi` and `WriteApi` take a **`SiteBase {origin, prefix}`** instead of an origin; `Raw` puts the prefix before the path. `Site::Base()` is where requests go, `Site::Login().origin` stays what the user calls the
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
- **Addresses for tests.** `HostsOf(site)` is a pure function: `auth.atlassian.com` and `api.atlassian.com`; for a loopback site, which needs `jira_allow_insecure_loopback`, both are the loopback origin. No setting and no option changes them: whoever could would get the
  client secret. The contract proxy on loopback can so stand in for both.

## 5. Tokens while something runs

`SiteLogin` is our `Authenticator` over the library's process-wide `TokenStore`. For each fetch it makes a small `Grant` that knows the token that was refused:

1. `Look` at the stored login. The same `login_id`, and its access token is good for more than 60 s, is not the refused one, and none of ours waits to be stored: use it, send nothing.
2. No such secret any more: go on with the tokens in memory; steps 3 and 5 fall away. Another `login_id`: `TakeOver`, then L22; a secret without a login: `TakeOver`, then today's `... was changed after this statement had read it. Run the statement again`. Tokens that are still good are used until they end, so this is only asked when a new one is needed.
3. The renewal lock (§6), then steps 1 and 2 once more: another process can have been faster. `CheckWritable`; not possible: L29.
4. `RefreshGrant` with the stored refresh token, or with ours if the stored one was already sent from here.
5. `Keep`; only then may the next renewal start (`Grant::Rotated`).

- **Our `Grant` reports `rotated` after every renewal.** The library calls `Rotated` only then, and only with the refresh token (code). Ours remembers the whole answer, so that the access token and its end are stored even if the site
  should send no new refresh token. Taken from the file, it reports `false`: there is nothing to write.
- **`unauthorized_client` as the answer to a refresh ends the login (L21)**, like `invalid_grant`: users see it with `refresh_token is invalid` (forum). The library counts it as a wrong client and does not look for a newer token (code), so our grant does:
  it looks at the stored login once more, and only if that holds the same token it gives up. For client credentials it stays L24.
- **The access token is stored too.** Reasons: (a) a report says that a refresh ends the old access token (forum). Two processes that only shared the refresh token would then end each other's access token in turn, and both would fail with 401
  under load. (b) Ten short `duckdb -c` calls would be ten renewals. It adds no risk: refresh token and client secret beside it can do more. `expires_at` is wall clock time. A clock that is wrong costs one 401 and one
  renewal, but only while the token in the file is the newest one: §6 sees to that. Without it a token whose end is still ahead by this computer's clock, but which the site has ended, was taken from the file as the answer to a 401; it was refused as
  well, and the statement ended with L28 (seen).
- **A refresh may be repeated:** `Provider::refresh_tokens_rotate = false`. The name misleads; in the library it means "a refresh is repeated like a read", and a new refresh token is still taken and kept (code). Atlassian's rule: a used refresh
  token still works for 10 minutes, "to avoid network concurrency issues" (doc); after that it is refused (measured, J-174). With `true` one dropped answer costs a login; with `false` it costs nothing within 10 minutes, and after them the login was lost
  anyway. Measured: M-14d.
- **Ctrl-C** does not cut a renewal that is out: it gets up to 10 s to bring its token home. All waits end after 30 s with L23.
- The grant holds the `DatabaseInstance` from the first byte until the token is stored; if the instance is gone before, nothing is sent. A process that ends in that moment loses the new token (seen); the old one works for the 10 minutes.
- Client credentials: `ClientCredentialsGrant`, in memory only. Access tokens last 60 minutes (doc) and cost nothing to get again. Service account: a fixed Bearer.
- `LoginError` becomes a DuckDB error with the texts L20 to L24 and L29 in `SiteLogin`, not in each caller; cancelled becomes `InterruptException`.

**Which 401 is worth a new token** (`KindOf401`): JSON in Jira's or the gateway's own form, and not about a scope. A page, or anything else that nobody can place, is not Jira's word: a proxy may have passed the request on. For a read a new token does no
harm, so Jira's plain text counts too (`ReadWantsNewToken`); a page never does. For a change the strict rule holds.

**Library, L-4:** `Policy::renew`, a function that says whether a 401 is worth a new token; empty: always, as today. We say no for a missing scope and for a page. Without it each such statement would spend a renewal and send its request twice. L-4 is about ten lines and its own test.

### Long scan

Any stream that finds the token within 60 s of its end renews it; the others wait and share the result. A 401 in between: one renewal, and the request again; all reads, also POST, are `Repeat::SAFE`. If it is refused twice the scan ends with L28. No row is lost
or read twice, as a page is sent whole. Open: whether a `nextPageToken` survives a new access token (M-14). If not, a scan would have to start its ranges again behind the last row; that would be a change of `jira_issue_scan.cpp` and is not planned before it is known.

### COMMIT

As built, an exception while a token is fetched is caught after `may_be_out = true` and reported as `LOST`, so `unknown` (code, `jira_site_write.cpp`). The rule:

| Moment | What happens | Reported |
|---|---|---|
| before the first request | `LOGIN` cannot get a token: a `Reply` with `stop` | every change `skipped`, `not sent: ` + L21 to L24, L27 or L29 |
| before a change | `Try` fetches the token itself, **before** `may_be_out`; the exchange gets exactly that token | this change and all later ones `skipped`, `not sent: ...`; the earlier ones stay `applied` |
| the change is answered 401, in JSON of Jira's or the gateway's form, not for a scope | the request did not run: a 401 means "not applied" (RFC 9110, 15.5.2). One new token, then once more. With `look_again` it is `NOT_SENT` with a pause of 0 and `uncounted` instead, so the flush reads the issue again first | as the second answer says; no token: `not sent: ...` |
| **any other 401: HTML, a proxy, text that is no JSON** | no renewal, no second request: it is not known who spoke ([writes.md](writes.md), P-8; `MeaningOf` in `jira_flush.cpp`) | `unknown`, then settled; the COMMIT stops |
| 401 for a scope | no renewal | `skipped`, `not sent: ` + L25; the COMMIT stops, as every later change would need the scope too |
| the answer to a change is lost, and then there is no token to look for it | the change was sent, so `unknown` is right | `unknown`, and the reason why it could not be looked for |

- **`Reply::stop`** is new: not empty means "nothing more can be sent, and this is why". It stands beside the kind and is not `DEAD`. With `DEAD` an outage of the token endpoint would be reported as `Jira no longer accepts the login`, and a missing scope as well.
  An answer that is not clear is `unknown` before `stop` is looked at. On a read after the changes, `stop` ends the looking, with its reason.
- **What COMMIT says then**, after today's `The outcome of ... is unknown`, which stays first. The reason is one of L21 to L25, L27 and L29, without `jira: ` and the last full stop:
  - at the start: `Nothing was sent to Jira: <reason>. <what to correct>, then run the transaction again. Of 3 changes, 3 were skipped (not sent). See jira_last_commit()`
  - in the middle: `The COMMIT stopped: <reason>. <what to correct>, then send only the skipped changes again. Of 3 changes, 1 was applied and stays applied (Jira has no rollback) and 2 were skipped (not sent). See jira_last_commit()`

  Today's `COMMIT could not reach Jira` would be wrong for a missing scope. Each reason is tested with its full text in both places.
- **`Reply::uncounted`** is new: with `look_again` what was read may be 1 s old at most (`LOOK_AGAIN_WAIT`). If fetching the token took longer, or it was fetched after a 401, the change is not sent: `NOT_SENT`, look again, at once.
  Today's `PutOff` would count that round against `jira_max_retries` and wait 1 to 32 s (code); with `jira_max_retries = 0` the change would be skipped. At most two such rounds for one change, then they count.
- **A token that was refused and replaced, and whose successor no answer has accepted yet, is not replaced again:** the second 401 is `DEAD`. So there is no loop.
- **"Never unknown"** is a property of `test_flush_random.cpp`: whatever the order of replies, a change for which only `NOT_SENT` was reported ends as `skipped` or `rejected`.
- A token that ends during a long create does not matter: it is checked when the request arrives (open), and it had 60 s left.
- `Site::ForCommit` reads no secret, and that stays. `SiteLogin` reads the stored login over a connection of its own, which works in a COMMIT (seen).

### Mirror run

`jira_sync` runs on an internal connection of the same instance, and its scans use the same `SiteLogin`. Tokens are written at once, not in the run's transaction, so a run that fails keeps its login. If no token can be had: the run ends with the text of L20 to L24 or L29 as it is, the target is as before, and the next run goes
on. Nothing is removed without the two proofs, and both need a token. A missing scope is an error (401), not a shorter list, so it cannot look like deleted issues; M-14 checks that for `read:jira-user` and for fields.

## 6. Two processes with one secret

**Atlassian keeps one grant per app and account** (doc): a second consent of the same person for the same app adds sites to it, and taking it back in the account ends all of them. What a second login does to the refresh token of the first is not documented (M-14m).
So "one login" and "two logins" below say what this extension does, not what Atlassian guarantees.

One persistent secret for several processes is allowed, and **only one of them renews at a time**: from the last look at the stored login until the new one is stored it holds a lock (`RenewalLock`).

| Case | Result |
|---|---|
| A renews; B's token ends or is refused | B reads A's access token from the file; no renewal |
| both need a token at the same moment | one gets the lock and renews, the other waits, looks again and uses what that one got: one token request, not two |
| no lock can be had, or it took too long | as without one: both answers are good (doc), the first one that writes wins and the other process takes its tokens over (§2, step 3). If the refreshes end each other's access token, one statement can end with L28 |
| B signs in again as the same person | A goes on until it needs a token. Then it reads the new login into DuckDB's copy and says L22; the next statement uses it, and an attached catalog goes on |
| B signs in as another person | the same, but the next statement on the catalog says `... is for another site, user or provider than when it was attached. DETACH and ATTACH again` |
| the secret was dropped by B | A goes on in memory and stores nothing: no file is left that an old token could stand in |
| the secret was replaced by B, without a login | at A's next renewal: `... was changed ... Run the statement again`, then L20 |
| the file cannot be written (read-only folder, full disk) | no renewal; L29 when the access token ends, after an hour at most. For such a computer `connect.md` names a service account |
| two temporary secrets, or two persistent ones, of the same person with the same app | two `login_id`s, and nothing is shared here. **At Atlassian it is one grant**: whether they disturb each other is M-14m |
| **the file of a secret was copied to another computer** | a second user of one token chain without a common file. Each renewal of one makes the other's token old, and after 10 minutes it is refused there (measured, J-174). Not supported: sign in on each computer, or use a service account. In the README |

### The lock

Without it, two CLI processes that met at a renewal while they scanned failed with L28 in 238 of 240 tests, though the login was good; a COMMIT and a mirror run failed as well. If a refresh ends the old access token, each refresh ended what the other process had just got; if not, both
stored theirs, and later one took a token from the file that the site no longer knew. Two nightly jobs that start in the same second are a normal case, so this does not wait for M-14.

- **The file** is `<file of the secret>.lock`, empty, `0600`, beside the secret's: that one itself is replaced with each write, so a lock on it would be on a file that is no longer there. DuckDB reads only names that end in `.duckdb_secret`.
  **It stays**, also after `DROP SECRET`: whoever removes it lets one process lock the old file and the next one a new file. It holds nothing.
- **`flock` on Linux and macOS, `LockFileEx` on Windows**, not DuckDB's `FileSystem` with `WRITE_LOCK`. On POSIX that one is `fcntl` (code, both lines): the lock belongs to the process, so a second DuckDB instance in it gets it as well, and closing any descriptor
  of the file drops it for both. `TokenStore` only covers one identity: an instance that still has the login before a new `jira_login` is another one with the same file. It also follows a symbolic link; closing what that names would drop DuckDB's own lock
  on a database. And each failed try looks for the holder's name in `/proc`.
- **What has its name but is not ours does no harm:** a symbolic link is not followed, and a pipe, a folder or the file of another user is not locked. Nothing is ever written.
- **Who takes it:** a renewal, only if the token in the file will not do; the repeated storing of a login that is only in memory (at the start of a statement without waiting: it is put off if the lock is taken); and `jira_login` around its two writes, `TakeOver` and
  `SignIn`. It needs it there because between the last look and the write of a renewal a new login could be covered by the old one, and `TakeOver` could put a used token back over a new one. It does not hold it while the user is in the browser. Before any mutex, never under one.
- **The wait** ends with Ctrl-C, at the statement's deadline and after 20 s: a renewal takes 30 s at most, and 10 s must be left for one's own. Then it goes on **without the lock**, as it does where none can be had. There is no error text for it. `jira_login` stores a login that worked in any case.
- **The system frees it** when its holder ends, also by SIGKILL. A program that is started does not inherit it.

**Limits:** network drives: `flock` on NFS works between computers only if the server supports it, and one secret for several computers is not supported anyway. All processes must use a version of the extension that has the lock.

### `self` addresses in a mirror

A mirror that began with an API token and goes on with a login gets other `self` addresses in its JSON columns (`issue_links`, `subtasks`, fields of unknown types), as the gateway names its own. The first full refresh counts those issues as `updated`, once; until then rows have both
kinds. Accepted: no value but the address differs.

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
- **What a missing scope looks like:** 401 with `{"code":401,"message":"Unauthorized; scope does not match"}` (forum, many reports). `KindOf401` says `SCOPE`: `scope does not match` in the message, ignoring case. `ParseError` already reads this shape (code).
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
| **never logged or shown** | tokens, code, client secret, `Authorization`, bodies of token requests and answers, the pasted address. The HTTP log has method, address without the values of parameters, status and time | same |
| the printed address | it holds client id, scopes, redirect and `state`. It goes to stderr and into `url`, as the user has to open it. Where stderr is a file, as in a notebook server, it is in that file; DuckDB's log does not get it. The `state` is good for one login, and only while that one waits | mock SQL |
| the client secret goes elsewhere | only to the token address, which is fixed (§4), over TLS; redirects are not followed | second mock sees nothing |
| the access token goes elsewhere | only to the gateway's origin, and only under the prefix of the cloud id | Catch2, two sites in the mock |
| consent for a site other than `SITE` | L12, nothing stored. If an earlier consent already covers `SITE`, the login works: Atlassian adds sites to one grant (doc), and only the entry of `SITE` counts | two sites, one after the other |
| a second login asks for less | the grant may keep the wider scopes (open, M-14m). `granted_scope` is what `accessible-resources` says, so what is shown is what the token can do | mock switch |
| the pasted address stays in the shell's history or in a query log | it holds a code that works once and only with the client secret | `connect.md` |
| a program started through a setting | `jira_login_browser_command`: absolute path, `SET GLOBAL` only, `execv` without a shell, not without external access | as ServiceNow |
| tokens in bodies | a site that echoes a renewed token into an answer: the redactor for bodies learns each new token (§3) | mock echo after a renewal |
| tokens on disk | DuckDB writes persistent secrets **unencrypted**, with rights for the owner only. The README says so and recommends a temporary secret where that matters | docs |
| a token lives on after `DROP SECRET` | it is forgotten when the last catalog and statement that use it are gone (§3); a revocation is done by the user in the Atlassian account, and ends every login of that person with this app. The README names the place. *Rejected:* a `jira_logout`: no documented address revokes a token | docs |

## 9. What the mock needs

One module `mock/mock_jira/oauth.py`, on the mock's own origin. A second site with its own cloud id, so that a wrong prefix is seen. Numbers continue at J-170.

| Id | Behaviour | Known from |
|---|---|---|
| J-170 | `GET /authorize`: `audience`, `client_id`, `scope`, `redirect_uri`, `state`, `response_type=code`, `prompt=consent` are all required; answers with a redirect with `code` and `state` | doc; what an error looks like: open |
| J-171 | `redirect_uri` must equal the app's callback URL; `http://localhost:<port>/` is allowed | doc; localhost: open |
| J-172 | `POST /oauth/token` takes JSON with `client_id` and `client_secret`; answers `access_token`, `expires_in`, `scope`, and `refresh_token` only with `offline_access` | doc |
| J-173 | a code works once and for a short time | open (OAuth standard) |
| J-174 | a refresh gives a new refresh token; the used one works for 10 minutes more, then it is refused | measured (§12) |
| J-175 | a bad refresh token: **403** `{"error": "invalid_grant", "error_description": "Unknown or invalid refresh token."}` | doc; also seen by users: `unauthorized_client` with `refresh_token is invalid` (forum), which becomes L21 as well (§5) |
| J-176 | a refresh ends the access token before it; a switch, as the mock must be able to do both | forum |
| J-177 | `GET /oauth/token/accessible-resources`: a list of `id`, `url`, `name`, `scopes`; several sites are possible | doc; one grant per app and account, to which a second consent adds sites: doc; that `url` is the plain `https` address of the site: open |
| J-178 | `/ex/jira/<cloud id>/rest/...` serves the REST API with Bearer; an unknown cloud id is 404 | doc; the 404: open |
| J-179 | an expired or unknown access token at the gateway is a 401 with a JSON body | open; J-13 saw 403 for a made-up Bearer **at the site's own address** |
| J-180 | a missing scope: 401 with the text of §7 | forum |
| J-181 | the gateway passes `X-AACCOUNTID` on; a switch for without | open |
| J-182 | `GET /_edge/tenant_info` gives `{"cloudId": ...}` without a login | forum |
| J-183 | client credentials: `grant_type=client_credentials` at the same token address, 3600 s, no refresh token; JSON is taken as well as a form | doc; which of the two formats: open, M-13 |
| J-184 | a service account's API token is a Bearer for the gateway and is refused at the site's address | doc; how it is refused: open |
| J-185 | a `nextPageToken` goes on with a new access token | open |
| J-186 | a second consent leaves the first login's refresh token alone; a switch to end it, and one for whether the grant keeps the wider scopes | open, M-14m |

The controls are part of the interface between the packages; package 5M builds them as written here:

| Control | Meaning |
|---|---|
| `POST /__mock/config {"oauth": {...}}` | `token_ttl` (3600), `leeway` (600), `refresh_ends_access` (false), `second_consent_ends_first` (false), `keeps_wider_scopes` (true), `account_header` (true), `app_scopes` (all of §7), `form_only` (false), `missing_token` (`json`, `text` or `html`: how a refused Bearer is answered) |
| the same, `"consent"` | `{"as": "admin@example.com", "deny": false, "sites": ["one"]}`: who answers the next `/authorize`, and how |
| `POST /__mock/oauth/login {"as", "sites", "scope"}` | a login without a browser: answers `refresh_token`, `access_token`, `expires_at`, `cloud_id`, `account_id`. For tests that need no `jira_login` |
| `POST /__mock/oauth/revoke {"as"}` | takes the consent back |
| `GET /__mock/requests` | an entry for a token request has `grant`, `token` (first 8 digits of its SHA-256) and `reused`, never a token |
| faults on `/oauth/token` | the ones of today: `drop` before or after, `status`, `html`, `delay_ms` |

Fixed names: app `mock-app` with `mock-app-secret`; service account token `mock-service-token`; its credential `mock-service-client` with `mock-service-secret`; the mock's address is site `one`, `JIRA_MOCK_URL2` is site `two`, each with its own cloud id.
Scopes are checked per path from one table; an unknown path is an error in strict mode.

## 10. Tests, stories first

1. **`test/sql/stories/my_own_login.test`** (slice 5): secret, ATTACH before the login (L20), `jira_login`, `jira_ping` names the user, an open issue of `currentUser()` is read, the write ATTACH is refused for its scope (L26), the secret is replaced with
   `write:jira-work` and signed in again, one UPDATE and one comment, read back, a mirror is loaded and brought up to date, and another person's login does not go on with it.
2. **`test/sql/stories/service_job.test`**: `service_account` and `oauth_client_credentials` read and mirror without a browser; a board without its scope (L25).

Everything else belongs to the package that builds it (§11). Renewal and COMMIT are tested in C++ (`test/duckdb`), where a login can be stored without a browser; what needs two processes or a kill runs in the stock CLI (`mock/e2e`).

## 11. Work packages

**The interfaces are in the repository**, with stubs that compile and throw `... not built yet (package X)`; `jira_login` is not registered until it is built. The headers are the contract; this section does not repeat them. Whoever must change one says so before
doing it, as others build against it.

| Header | Built by | Used by |
|---|---|---|
| `jira_gateway.hpp`: `SiteBase`, `AtlassianHosts`, `AtlassianProvider`, `GrantedSite`, `Unauthorized` | 5A | 5S, 5L-a, 5L-b, 5B, 5C |
| `jira_login_text.hpp`: L20 to L29 | 5A | 5L-a, 5L-b, 5C |
| `jira_site_api.hpp`, `jira_write_api.hpp`: `CloudApi(SiteBase)`, `CloudWriteApi(SiteBase)`; an `Origin` converts by itself | 5A | 5L-a |
| `jira_flush.hpp`: `Reply::stop`, `Reply::uncounted` | 5F reads them | 5L-b writes them |
| `jira_stored_login.hpp`: `StoredLogin` | 5W | 5L-b, 5B |
| `jira_site.hpp`: the new members of `Credentials` | 5S fills them | 5L-a, 5L-b, 5B |
| `jira_site_login.hpp`: `LoginHttp`, `SiteLogin` | 5L-a, then 5L-b | 5B |
| `jira_register.hpp`: `RegisterLogin` | 5B | – |

In `datazoo-http`, `struct Policy`, for L-4:

```cpp
//! Asked about an answer 401 before the login is asked for a better one: false keeps the answer. Empty: always asked.
std::function<bool(const Attempt &answered)> renew;
```

**Rules for each package:** red first, and the red line in the commit message; both DuckDB lines; only the files named; `check_no_credentials.sh` clean; a deviation from this document is reported, not decided alone.

### Order, three implementers at most

| Step | First | Second | Third |
|---|---|---|---|
| 1 | **5M** mock | **5A** pure | **5W** stored login **[S]** |
| 2 | **5T-1** stories, then **5R** probe | **5S** secrets, then **5L-a** gateway **[S]** | **L-4** library, then **5F** flush |
| 3 | **5B** browser | **5L-b** login, renewal, COMMIT **[S]** | **5R** measurement, with the user |
| 4 | **5C** ATTACH and ping, then **5T-2** end to end | **5D** documents | – |

**[S]**: needs the stronger reviewer. 5L-a and 5L-b change the same files and come one after the other. The measurement (§12) should be there **before 5L-b ends**: it can change three constants (`refresh_tokens_rotate`, `pkce`, how a login is proven) and, if J-185 is wrong, the scan.

### 5M: the mock

- **Files:** `mock/mock_jira/oauth.py` (new), `auth.py`, `app.py`, `control.py`, `mock/tests/test_oauth.py` (new). Python only.
- **Builds:** §9 with its controls. The gateway is the same Flask app under `/ex/jira/<cloud id>`.
- **Waits for:** nothing.
- **Red:** `test_oauth.py`, one test per row J-170 to J-186, first `test_authorize_redirects_with_code_and_state`: 404 instead of 302. `test_a_used_refresh_token_ends_the_login_after_the_leeway`. `test_gateway_serves_the_site`: the bodies of `/myself`, `/field` and a search are the same as at the site itself, but
  for `self`. `test_tokens_are_not_in_the_request_log`.
- **Done:** the whole `make mock_test`, with nothing changed for Basic logins.

### 5A: pure code

- **Files:** `src/pure/jira_gateway.cpp`, `src/pure/jira_login_text.cpp`, `src/pure/jira_site_api.cpp`, `src/pure/jira_write_api.cpp`, their headers, `test/cpp/test_gateway.cpp`, `test/cpp/test_login_text.cpp` (new), `test_site_api.cpp`, `test_write_api.cpp`.
- **Waits for:** nothing.
- **Red** (each fails with `... not built yet (package 5A)`):
  - every request of both APIs with a prefix: the target is the one without it, behind the prefix; `Raw` as well.
  - `Covers`: another cloud id, the prefix with one more character, `/../`, `%2e%2e`, another port: all false.
  - `GatewayOf` with `x/../y`, an empty id, a UUID in capitals. `HostsOf` for a real site and for loopback with a port.
  - `KindOf401`: `{"code":401,"message":"Unauthorized; scope does not match"}` is `SCOPE`; `{"code":401,"message":"Unauthorized"}` and `{"errorMessages":["..."]}` are `TOKEN`; HTML, HTML labelled as JSON, `[]`, an empty body and plain text are `UNCLEAR`; 403 is `NONE`. `ReadWantsNewToken`: plain text yes, HTML no.
  - `FindSite`: two entries of which the second is ours, with its own scopes; `https://acme.atlassian.net.evil.example.com` is not `acme.atlassian.net`.
  - each text of L20 to L29 in full, for every `LoginKind` it can have; `unauthorized_client` is L21 for `BROWSER` and L24 for `CLIENT_CREDENTIALS`; both forms of L23; a secret named `it's`.
- **Done:** `make unit_test`, `make sanitize`.

### 5W: the stored login [S]

- **Files:** `src/ext/jira_stored_login.cpp`, its header, `test/duckdb/test_stored_login.cpp` (new).
- **Builds:** §2, all steps. The steps together were never run: this package is their proof.
- **Waits for:** nothing. Its tests make a `KeyValueSecret` of TYPE jira with the members of §1 through `SecretManager::RegisterSecret`, so the provider need not exist.
- **Red** (each fails with `... not built yet (package 5W)`), on both lines, for a secret in memory and in a file where both apply:
  - `Keep` from a foreign thread during a scan and inside the COMMIT of another transaction; afterwards `Look` and a new `DuckDB` on the same folder see the tokens.
  - **our write fails and the file is gone (1.5.6):** `setrlimit(RLIMIT_FSIZE, 0)` with `SIGXFSZ` ignored lets DuckDB delete and create files but not fill them. `Keep` is `FAILED` while the limit holds, and the file is back, with the new tokens, if the limit is lifted between two tries. On 2.0.1 the old file must still be there.
  - the file was missing before: `DROPPED`, and none is made.
  - the file holds a token that `sent_here` does not know: `NEWER` with that token, the file unchanged. One that it knows: `STORED`. **An old token written back over ours: `STORED`, not `NEWER`.**
  - another `login_id`, and none: `REPLACED`. The user's replacement in an open transaction: `REPLACED`, and the file keeps it.
  - `CheckWritable`: a folder without the right to write, and the size limit: throws, the file has the same bytes and no other file is left. A successful one leaves no file either.
  - `SignIn` after a replaced secret, and after another login: L16; after a renewal by another process: works. `TakeOver`: a new connection sees the login of the file.
  - a secret in the storage `connection` (2.0.1): L30. The database is closed: `FAILED`, no crash.
- **Done:** ThreadSanitizer over the file; two processes that write 1,000 times each on 1.5.6 lose no file for good.

### 5T-1: the stories

- **Files:** the two stories of §10, `test/sql/stories` only. `test/sql/SLICE` stays as it is.
- **Waits for:** nothing.
- **Red:** with slice 5 switched on by hand, the first line fails with DuckDB's message that the provider does not exist.

### 5R: the probe, then the measurement

- **Files:** `mock/contract/oauth_probe.py` (new), `mock/contract/proxy.py`, `guard.py`, `mock/tests/test_contract_guard.py`.
- **Waits for:** 5M for the probe, which first runs against the mock; the user for the measurement (§13, 4).
- **Red:** the guard lets a token request pass whose host is not Atlassian's; the probe prints a token that the mock knows.

### 5S: the secrets

- **Files:** `src/ext/jira_secret.cpp`, `test/sql/mock/secrets_oauth.test` (new).
- **Builds:** the three new providers with the options of §1; `ReadSecret` fills the new members of `Credentials`, all but the tokens. It sets the seven written ones when they are there.
- **Waits for:** 5A (`HostsOf`).
- **Red:** L1 to L4 in full; `duckdb_secrets()` shows `redacted` for `client_secret`; `LOGIN_ID` and `SCOPE` as an option of ours are refused; a persistent secret of each provider can be read after a restart.
- **Done:** `secrets.test` unchanged.

### L-4: the library

- **Files:** in `datazoo-http`: `src/include/datazoo/http/exchange.hpp`, `src/http/exchange.cpp`, `test/test_http_exchange.cpp`.
- **Waits for:** nothing. It is another repository with its own pull request; the pin moves here once it is merged there, and before 5L-b is pushed.
- **Red:** with a `renew` that says no, a 401 is the last answer after **one** request and the login was not asked for a better one; without `renew` as today.

### 5F: the flush

- **Files:** `src/pure/jira_flush.cpp`, `jira_flush.hpp`, `test_flush.cpp`, `test_flush_random.cpp`.
- **Builds:** `stop` and `uncounted`, §5.
- **Waits for:** nothing.
- **Red:**
  - `NOT_SENT` with `stop` on LOGIN, on the first and on the second of three changes: the full texts of §5, for L21, L23, L25 and L29. Today: `COMMIT could not reach Jira ...`, and in the middle `1 of 3 changes ...`.
  - `ANSWERED` 401 with `stop` (scope): `skipped` with status 401, and no `Jira no longer accepts`.
  - HTML 401 with `stop` set by mistake: still `unknown`.
  - `uncounted` with `max_retries = 0` and `look_again`: READ, then SEND again, without a pause. The third such round counts.
  - `stop` while a lost change is looked for: `unknown`, with that reason.
  - property: a change for which only `NOT_SENT` was reported never ends `unknown`, whatever the order of `stop`, `uncounted` and `login`.

### 5L-a: base, gateway, service account [S]

- **Files:** `src/ext/jira_site_login.cpp`, its header, `jira_site.{hpp,cpp}`, `jira_site_write.{hpp,cpp}`, the callers of `CloudWriteApi`: `jira_commit.cpp`, `jira_write_children.cpp` (two), `jira_issue_change.cpp`, `jira_issue_fetch.cpp`; `test/duckdb/test_site_login.cpp` (new), `test_site.cpp`, `test_site_write.cpp`, `test/sql/mock/gateway.test` (new).
- **Builds:** §4; `Site::Base()`; `LoginHttp` whole; `SiteLogin` for `api_token` and `service_account`, with the two identities of §3 and both redactors; the cloud id by `tenant_info`. For the two OAuth providers `SiteLogin::Of` keeps throwing, now with `(package 5L-b)`.
- **Waits for:** 5A, 5S, 5M.
- **Red:** `gateway.test`: `jira_ping` of a service account, today `not built yet`; ATTACH, a scan, one UPDATE through the gateway; errors without the prefix, the log with it; L25 for a board, L27, L28. C++: a request to site `two` with the login of site `one` is refused before it is sent; a 429 of one site does not hold up the other;
  names and own changes are shared by two secrets of one login, as today.
- **Done:** every test with an API token passes **unchanged**.

### 5L-b: login, renewal, COMMIT [S]

- **Files:** those of 5L-a after its merge, but not the four callers; `test/duckdb/test_login_renewal.cpp`, `test/duckdb/test_login_commit.cpp` (new).
- **Builds:** §3 and §5 for `oauth_authorization_code` and `oauth_client_credentials`.
- **Waits for:** 5L-a, 5W, 5F, L-4, 5M. **Not for 5B:** its tests get a login from `/__mock/oauth/login` and store it with `StoredLogin::SignIn`.
- **Red, `test_login_renewal.cpp`:**
  - a scan over three token lives brings the rows that an API token brings; 16 streams, one renewal at a time; the same after a dropped token answer.
  - the file cannot be written: L29, and the mock saw **no** token request. After it can be written again the statement works.
  - another process's token in the file: no token request. Another login in the file: L22, the next statement works; as another person: `... DETACH and ATTACH again`. A replaced secret without a login: L20, not "another user".
  - `unauthorized_client`: L21; with a newer token in the file by then: works. A lost answer: L23 with the 10 minutes; not connected: L23 without.
  - a 401 for a scope, and an HTML 401 on a read: no token request.
  - the last catalog is detached: `TokenStore::Logins()` goes down; not if the tokens could not be stored.
  - own changes are still found after a new login of the same person. A temporary secret renews in memory. The instance is closed during a renewal: no crash. Ctrl-C during one keeps the login.
- **Red, `test_login_commit.cpp`:**
  - **HTML 401 on a create: one request, no token request, `unknown`.** JSON 401 on a create: one token request, two requests, `applied`, one issue. A second JSON 401: `skipped`, two requests.
  - token endpoint down before, between and after the changes: `not sent`, never `unknown`, the mock saw no change; the full texts of §5.
  - `look_again` with a token request that takes 2 s and `jira_max_retries = 0`: the issue is read again, the change is `applied`.
  - an answer lost, then no token: `unknown` with that reason. A renewed token that the site echoes in a body is not in `jira_last_commit()`.
- **Done:** both files under ThreadSanitizer and AddressSanitizer.

### 5B: the browser login

- **Files:** `src/ext/jira_login.cpp`, `scripts/test_browser.sh` (new), `scripts/with_mock.sh`, `test/sql/mock/login.test` (new).
- **Builds:** §1, `jira_login`, with `LoginHttp`, `ExchangeCode` and `StoredLogin::SignIn`. It does not need `SiteLogin`: `/myself` goes through `LoginHttp::Get`.
- **Waits for:** 5L-a, 5W, 5S, 5M. What follows a login (a query) is tested in 5C and 5T-2.
- **Red:** `login.test` with every text L5 to L16; first: `jira_login` does not exist. `granted_scope` is that of the site's entry, also if another site was consented to before. The folder cannot be written: L15 **before** the browser starts. The page echoes nothing; a wrong, a missing and a repeated `state`; a sandboxed session starts no program.

### 5C: ATTACH and ping

- **Files:** `src/ext/jira_catalog.cpp`, `src/ext/jira_ping.cpp`, `test/sql/mock/login_scopes.test` (new).
- **Waits for:** 5L-b, 5B.
- **Red:** ATTACH before the login: L20; `READ_ONLY false` with reading scopes: L26; after `CREATE OR REPLACE` with the scope and `jira_login` it works; `jira_ping` raises L20 to L24.

### 5T-2: end to end

- **Files:** `mock/e2e/test_login.py`, `test/sql/mock/login_sync.test` (new), `test/sql/SLICE`.
- **Waits for:** 5C.
- **Red:** the two stories, with `5` in `SLICE`. In the stock CLI, both lines: a second process works without a login and without a token request; two processes that need a new token at the same moment, scanning, in a COMMIT and in a mirror run: one token request, no error (not a `token_ttl` of 2 s: a stored token must be good for 60 s more); killed after the token answer, then a new process; Ctrl-C while waiting frees the port; a port in use on either
  address; no secret of the mock in any output or log. `login_sync.test`: the token goes in mid-run: target unchanged, the text has no `jira_sync: jira:`; a mirror started with an API token goes on after a login of the same person.

### 5D: the documents

- **Files:** `README.md`, `docs/connect.md`, `docs/errors.md`, `docs/reference.md`, `docs/decisions.md`, `docs/assumptions.md`, the skills.
- **Waits for:** 5B for the examples, 5R for the assumptions.
- **The README says** that a copied secret file is a second user of one login, and that 1.5.6 can lose the file of a secret if the process is killed while it writes.
- **`connect.md` must say:** how to make the app; **how long things last**: access token 60 minutes, renewed by itself; the login ends after 90 days without use (doc) and after 365 days in any case (forum); that the secret's folder must be writable; what the pasted address in the history means; where a consent is taken back.
- **Red:** the examples of the README run (`make test_readme`).

## 12. What a real sign-in must show

By hand, with one consent in the browser, on the test site, through `oauth_probe.py`. It prints status, names of members and yes or no, never a value. Client id and secret come from `.env` (`JIRA_TEST_CLIENT_ID`, `JIRA_TEST_CLIENT_SECRET`), the service account's from `JIRA_TEST_SERVICE_TOKEN`.

`cd mock && uv run python contract/oauth_probe.py` asks for four sign-ins in the browser; `--long` adds what needs an hour. The probe talks to the contract proxy only, and so can the extension. The proxy alone has the app's secret and the tokens, and gives placeholders for them. Besides the test site it asks two servers: `auth.atlassian.com` for tokens, and `api.atlassian.com` for the list of sites and for requests under the test site's cloud id. The API token of the test user never goes there, a user's token never to the site itself, and the rules for the test project hold for both. M-14k, M-14l and M-13 are not in the probe. M-14l has a run of its own, `contract/login_run.py`: the extension with one consent for about 75 minutes, with a transaction that is open while its access token ends, and two processes that need a new one at once.

**Run on 2026-12-26:** M-14a to M-14j, M-14l and M-14m are answered, with the results in [assumptions.md](../assumptions.md), J-171 to J-192. As assumed, but for these points:

- `/priority/search` is refused, as it needs the permission of an administrator. Behind the gateway the extension reads the deprecated `/priority`, whose permission every login has (J-192). If Atlassian removes it, a filter on `priority` by name or id needs another way there.
- A made-up access token gets plain text and no JSON. A read renews for it, a write does not (section 5). An *expired* token gets the JSON `{"code": 401, "message": "Unauthorized"}`, for which a write renews too, so the write path stays as it is.
- A wrong client secret is `access_denied` and not `invalid_client`. The text L24 has the right advice for both.
- A refresh token that is used 11 minutes after its first use is refused with `unauthorized_client`, and the login goes on with its newer tokens. The forum's report that the whole login ends is not confirmed.
- Boards and sprints need the granular scopes, all else works with the three classic ones.

`login_run.py` ran on the same day for longer than an access token lives (M-14l): two processes that needed a new token at once, a COMMIT of a transaction from before, a mirror, and two refreshes at the same moment all worked. The two processes renewed once between them, and the COMMIT took their token; that a COMMIT renews by itself is shown by the mock only.

Open: consent for a second site, M-14k and M-13.

| # | Question | If not as assumed |
|---|---|---|
| M-14a | Is `http://localhost:65000/` accepted as a callback URL and matched exactly? | another default for `REDIRECT_URI`, or pasting only |
| M-14b | Shape of the token answer: `expires_in`, a refresh token; are the `scopes` in `accessible-resources` those that were asked for? | L26 falls away |
| M-14c | Is a login with PKCE accepted? With a wrong verifier refused? | `pkce` stays off |
| M-14d | Two refreshes with one token within a minute: does each work, and do both *new* refresh tokens work afterwards? | `refresh_tokens_rotate = true` |
| M-14e | Does a refresh end the older access token? | the stored access token stays, for fewer renewals |
| M-14f | Gateway: an expired, a revoked and a made-up token, and a missing scope: status, body, `X-AACCOUNTID`, `X-Seraph-LoginReason` on 200, 204, 401, 404 | `KindOf401`, `Policy::renew`, the proof of a login |
| M-14g | Does a page token go on with a new access token? | the scan starts ranges again |
| M-14h | Which scope does each request of the extension need: all of `SiteApi` and `WriteApi`, once with the classic scopes only, once with the granular ones added | §7, the README's line for `OAUTH_SCOPE` |
| M-14i | Without `read:jira-user`: errors, or issues with missing members? | an extra check at the login |
| M-14j | `accessible-resources`: does `url` equal the site? With consent for a second site? | the comparison in step 4 |
| M-14m | One grant per app and account: does a second consent of the same person end the refresh token of the first login? After a second login with fewer scopes: which scopes does `accessible-resources` list, and what may each of the two tokens do? | two logins of one person exclude each other: a sentence in `connect.md`, and L21 names it |
| M-14k | After the consent is taken back in the account: status and body of a refresh and of a request | L21 |
| M-14l | The stories with this login through the proxy, one COMMIT and one mirror run longer than an access token lives | – |
| M-13 | Service account: `tenant_info`, Bearer, `/myself`, search, one write, `/board`; the same with client credentials: is the token request JSON or a form, and does `scope` in it matter? | an option `CLOUD_ID`; `OAUTH_SCOPE`; the `format` of the `Provider` |


## 13. Decisions for the user

1. **Who makes the app?** Each user or company makes its own in Atlassian's developer console and enters id and secret (as designed). An app of ours for everybody would need our client secret in a public binary. *Recommended: their own*, with a guide in `connect.md`.
2. **The access token is stored in the secret as well** (§5). *Recommended: yes.*
3. **Default scopes only read** (§1). The other choice is `write:jira-work` in the default, so that the first login can write; it asks every reader for more than needed. *Recommended: reading only.*
4. **For the measurement:** an app with the callback `http://localhost:65000/` and the scopes of §7, about ten minutes at the browser, and if possible a service account.
