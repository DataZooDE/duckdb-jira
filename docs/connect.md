# Connect

[DuckDB Jira](../README.md) / Connect

The ways to log in, their secrets, `ATTACH` and its options, and the network.

The examples run top to bottom as one session and are tested against a mock Jira. The data is invented: a pump maker with
the projects `DEV` and `SUP`. You need the [extension installed](../README.md#install) and your API token in the
environment variable `JIRA_TOKEN` ([how to make one](#the-api-token)). The session starts with:

<!-- runs -->
```sql
LOAD jira;
CREATE SECRET acme (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', API_TOKEN getenv('JIRA_TOKEN'));
ATTACH 'acme.atlassian.net' AS j (TYPE jira, PROJECTS ['DEV', 'SUP']);
```

## Four ways to log in

The `PROVIDER` of the secret says how the extension logs in.

| `PROVIDER` | Who it is | For | What you need |
|---|---|---|---|
| `api_token` (the default) | you | your own work, simplest to set up | your e-mail address and an [API token](#the-api-token) |
| `oauth_authorization_code` | you, signed in at Atlassian | your own work without a token of your account | [an app and a browser](#sign-in-with-a-browser) |
| `service_account` | a service account | jobs that run alone | [its API token](#service-accounts) |
| `oauth_client_credentials` | a service account | jobs that run alone | [its OAuth credential](#service-accounts) |

All but `api_token` send their requests to Atlassian's gateway, `https://api.atlassian.com`, not to the site itself. The
`SITE` of the secret stays the address of your site.

**The service account logins are tested against a simulated Atlassian, not yet against a real one.** The sign-in with a
browser has been tried on one real site, but not for attachments. How long something lasts is in part only what
Atlassian's documentation and forum say; [assumptions](assumptions.md) has what was measured.

## The API token

The login is the e-mail address of your Atlassian account and an API token. To make one:

1. Open <https://id.atlassian.com/manage-profile/security/api-tokens>.
2. Choose **Create API token**, not the one with scopes. A token with scopes does not work at the site's own address.
3. Name it, choose an expiry date and copy it. Atlassian shows it only once.

Do not type the token into the CLI: the CLI saves its history. Set the environment variable `JIRA_TOKEN` before you start
DuckDB, in a way that [leaves it in no history](../README.md#quick-start), and read it with `getenv`, a function of the CLI. In Python, pass it as a parameter, so that it
is not in the text of the statement:

```text
con.execute("CREATE SECRET acme (TYPE jira, SITE 'acme', EMAIL 'you@example.com', API_TOKEN ?)", [os.environ["JIRA_TOKEN"]])
```

## The secret

`SITE` takes a name (`acme`), a host or an `https://` address, without a path. The secret `acme` of the block above is all
that is needed. `CREATE OR REPLACE SECRET` replaces one, for example with a new token.

A secret lasts as long as the DuckDB process. `CREATE PERSISTENT SECRET` writes the token **unencrypted** to disk: prefer a
secret for each session, read with `getenv`.

`jira_ping` checks the login. If `ok` is false, `ATTACH` with the secret says why:

```sql
SELECT ok, user_name, time_zone FROM jira_ping('acme');
```

```text
┌──────┬────────────────┬───────────────┐
│  ok  │   user_name    │   time_zone   │
├──────┼────────────────┼───────────────┤
│ true │ Mara Lindqvist │ Europe/Berlin │
└──────┴────────────────┴───────────────┘
```

## Sign in with a browser

### Make an app

The extension signs you in through an OAuth app of your own (or of your company). Make it once:

1. Open the [developer console](https://developer.atlassian.com/console/myapps/) and create an app with OAuth 2.0 (3LO).
2. Under **Permissions**, add the Jira API and its scopes: `read:jira-work` and `read:jira-user`, and `write:jira-work` if
   you want to change issues.
3. Under **Authorization**, set the callback URL to `http://localhost:65000/`.
4. Under **Settings**, copy the client id and the secret. Set the environment variable `JIRA_CLIENT_SECRET` to the secret.

### The secret and the sign-in

<!-- runs -->
```sql
CREATE PERSISTENT SECRET me (TYPE jira, PROVIDER oauth_authorization_code, SITE 'acme.atlassian.net',
  CLIENT_ID 'your-client-id', CLIENT_SECRET getenv('JIRA_CLIENT_SECRET'),
  OAUTH_SCOPE 'read:jira-work read:jira-user write:jira-work');
```

Creating the secret again, with `CREATE OR REPLACE`, removes its login: then sign in again. `jira_login` opens your
browser. Sign in, choose the site of the secret and accept:

```sql
SELECT user_name, granted_scope, stored_in FROM jira_login('me');
```

```text
┌────────────────┬───────────────────────────────────────────────┬────────────┐
│   user_name    │                 granted_scope                 │ stored_in  │
├────────────────┼───────────────────────────────────────────────┼────────────┤
│ Mara Lindqvist │ read:jira-user read:jira-work write:jira-work │ local_file │
└────────────────┴───────────────────────────────────────────────┴────────────┘
```

The login is kept in the secret. Then attach with it:

<!-- runs -->
```sql
ATTACH 'acme.atlassian.net' AS mine (TYPE jira, SECRET me);
```

```sql
SELECT key FROM mine.issues WHERE key = 'DEV-1';
```

```text
┌───────┐
│  key  │
├───────┤
│ DEV-1 │
└───────┘
```

Before the first `jira_login`, `ATTACH` fails and tells you to run it.

A `PERSISTENT` secret is there in every later session. If there is a second secret for the site, such as the `acme` that the
guides make, name one in each `ATTACH`: `(TYPE jira, SECRET acme)`. `DROP PERSISTENT SECRET me` removes the stored one.

| Option of the secret | Default | Meaning |
|---|---|---|
| `SITE` | required | your site |
| `CLIENT_ID`, `CLIENT_SECRET` | required | of your app |
| `REDIRECT_URI` | `http://localhost:65000/` | the callback URL of your app, exactly; `http://` on this computer, with a port |
| `OAUTH_SCOPE` | `read:jira-work read:jira-user` | what the login asks for; `offline_access` is added by itself |

Boards and sprints need scopes of Jira Software as well, also for a browser login
([which](reference.md#secrets-and-signing-in)).

The default only reads. To change the scopes, `CREATE OR REPLACE` the secret and call `jira_login` again: DuckDB cannot
alter a secret, and a replaced secret has no login.

`jira_login` does not run inside `BEGIN`. `jira_login_timeout` (300 seconds) is how long it waits for the browser.

### Without a browser on this computer

If DuckDB runs on another computer than your browser, take two steps in the same DuckDB process:

<!-- runs -->
```sql
CALL jira_login('me', open_browser := false);
```

Open the address in any browser and sign in. In a terminal it is printed above the result. If it is not, type `.mode line`
and run the call again, because the table of the CLI cuts long values (`.mode duckbox` switches back). The browser then
goes to `http://localhost:65000/...`, which does not load there. Copy that whole address from the address bar and give it back within `jira_login_timeout`:

<!-- not run: needs the address that your browser ended on -->
```sql
CALL jira_login('me', redirect_url := 'http://localhost:65000/?code=...&state=...');
```

The pasted address is part of your statement, so it can stay in the history of the CLI. It holds a code that works once,
and only together with the client secret of your app.

A program of your own can open the browser:
`SET GLOBAL jira_login_browser_command = '/absolute/path'`. It gets the address as its only argument, and the address is
then printed only to a terminal. Not on Windows.

### How long a login lasts

| What | Lasts |
|---|---|
| the access token | 60 minutes; the extension renews it by itself |
| the login | ends after 90 days without use (J-190, Atlassian's documentation) |
| the login, however much it is used | ends after 365 days (J-191, reports in Atlassian's forum) |

When it has ended, the error says `CALL jira_login('me')`.

### Where the login is stored

A secret made with `CREATE SECRET` keeps the login until DuckDB ends. A `CREATE PERSISTENT SECRET` keeps it in a file, so
you sign in once.

- The file is in DuckDB's folder of secrets, `~/.duckdb/stored_secrets`, or the one of the setting `secret_directory`.
- The file is **not encrypted**; only your user can read it. It holds the client secret and the tokens.
- The folder of the secret must be writable: every renewal stores new tokens. Without that the extension does not renew,
  and the statement fails when the access token ends. For a computer where that cannot be, use a service account.
- **Do not copy the file** to another computer. Two computers would use one login, and each renewal of one shuts the
  other out after 10 minutes. Sign in on each computer instead: two sign-ins of one person do not disturb each other.
- With DuckDB 1.5.6, a process that is killed while it writes can lose the file. Then make the secret again and sign in.
- Beside the secret there can be an empty file `<secret>.duckdb_secret.lock`. With it, processes that share a login
  renew it one after the other. Leave it there; it holds nothing.
- A process that is killed while it writes can also leave a file `<secret>.duckdb_secret.tmp-<uuid>` with tokens in the
  secrets folder. `DROP SECRET` does not remove it: delete it yourself.

Several DuckDB processes on one computer may use the same persistent secret.

### Take the consent back

In your [Atlassian account](https://id.atlassian.com/manage-profile/apps), under **Connected apps**, remove your app (the
place is not checked here). That should end every login of yours with this app, on every computer; this is not measured.
`DROP SECRET` only forgets the login on this computer.

## Service accounts

A service account is made in [Atlassian Administration](https://admin.atlassian.com). Give it access to the site and the
projects. It has no browser login: create either an API token with scopes or an OAuth credential for it, with the scopes
`read:jira-work` and `read:jira-user`, and `write:jira-work` to change issues. (Where to click in Atlassian Administration
is not checked here.) Take `service_account` with the API token, unless a policy of yours asks for OAuth credentials.

A service account is a user of its own. A mirror that your login made is not continued by it, see
[keep a copy](mirror.md#the-nightly-script).

<!-- runs -->
```sql
CREATE SECRET robot (TYPE jira, PROVIDER service_account, SITE 'acme.atlassian.net',
  API_TOKEN getenv('JIRA_SERVICE_TOKEN'));
CREATE SECRET job (TYPE jira, PROVIDER oauth_client_credentials, SITE 'acme.atlassian.net',
  CLIENT_ID 'your-credential-id', CLIENT_SECRET getenv('JIRA_CREDENTIAL_SECRET'));
```

```sql
SELECT ok, user_name FROM jira_ping('robot');
```

```text
┌──────┬───────────────┐
│  ok  │   user_name   │
├──────┼───────────────┤
│ true │ Nightly Robot │
└──────┴───────────────┘
```

```sql
SELECT ok, user_name FROM jira_ping('job');
```

```text
┌──────┬───────────────┐
│  ok  │   user_name   │
├──────┼───────────────┤
│ true │ Nightly Robot │
└──────┴───────────────┘
```

The scopes are those of the token or credential; the secret has no `OAUTH_SCOPE`. The extension asks the site for its
cloud id once, without a login. Boards and sprints need scopes of Jira Software; whether a service account gets them is
not checked.

## Attach the site

`ATTACH 'acme.atlassian.net' AS j (TYPE jira, ...)` attaches the site; the block above does it for two projects.

`ATTACH` finds the secret for the site; with several secrets for one site, name one with `SECRET`. It asks Jira who you are, so a wrong token fails here.

| Option | Default | Meaning |
|---|---|---|
| `SECRET` | found by the host | the secret to use; needed if several fit |
| `READ_ONLY` | `true` | `false` allows [writing](reference.md#writing) |
| `ALLOW_DELETE` | `false` | `true` allows `DELETE` too, together with `READ_ONLY false` |
| `PROJECTS` | all you can see | a list of project keys; an unknown one is an error |
| `RICH_TEXT` | `'text'` | `'adf'`: rich text columns are JSON documents |

`PROJECTS` keeps scans small. It limits every table except `users`, and `jira_query` and `jira_approximate_count`. It
does not limit `jira_request`. It is a guard rail, not a permission. An archived project cannot be named in it.

It limits `INSERT`, `UPDATE` and `DELETE` too, and an issue that left these projects before `COMMIT` is not changed. One
exception: a `parent` may lie outside of `PROJECTS`. Its key or id is sent as written, and the parent itself is not checked.

## Proxies and certificates

For a firewall: the extension talks to your site, and for all logins but `api_token` to `api.atlassian.com`; the
sign-in and client credentials also to `auth.atlassian.com`. Service accounts ask the site for `/_edge/tenant_info`,
without a login.

The extension connects to them itself. It does not use `HTTPS_PROXY` or DuckDB's `http_proxy` setting, so a site that
can only be reached through an explicit proxy is out of reach. A transparent proxy that intercepts TLS works, with its
certificate authority (below).

The certificate authorities are those of the file in the setting `jira_ca_cert_file`; if it is empty, those of the file in
`SSL_CERT_FILE`, else the system's store.

If a proxy of your company has its own certificate authority, name its file:

<!-- not run: needs a certificate file of your own -->
```sql
SET jira_ca_cert_file = '/etc/ssl/certs/company-ca.pem';
```

## What is shown of a secret

Tokens and client secrets are not shown:

```sql
SELECT name, regexp_extract(secret_string, 'api_token=[^;]*') AS token FROM duckdb_secrets() WHERE name = 'acme';
```

```text
┌──────┬────────────────────┐
│ name │       token        │
├──────┼────────────────────┤
│ acme │ api_token=redacted │
└──────┴────────────────────┘
```

The site and the e-mail address are shown there.

An API token of your account goes only to the site of the secret. The other three logins send their access token only to
`api.atlassian.com`, and their client secret only to `auth.atlassian.com`. All of it over `https`; redirects are not
followed.

[Logging](reference.md#logging) says what DuckDB's HTTP log holds, and [errors](errors.md) what a wrong login says.
