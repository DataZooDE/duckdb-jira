# Connect

[DuckDB Jira](../README.md) / Connect

The token, the secret, `ATTACH` and its options, and the network.

The examples run top to bottom as one session and are tested against a mock Jira. The data is invented: a pump maker with
the projects `DEV` and `SUP`. You need a [build of the extension](../README.md#install) and your API token in the
environment variable `JIRA_TOKEN` ([how to make one](#the-api-token)). The session starts with:

<!-- runs -->
```sql
LOAD 'build/release/extension/jira/jira.duckdb_extension';
CREATE SECRET acme (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', API_TOKEN getenv('JIRA_TOKEN'));
ATTACH 'acme.atlassian.net' AS j (TYPE jira, PROJECTS ['DEV', 'SUP']);
```

## The API token

The login is the e-mail address of your Atlassian account and an API token. To make one:

1. Open <https://id.atlassian.com/manage-profile/security/api-tokens>.
2. Choose **Create API token**, not the one with scopes. A token with scopes does not work at the site's own address.
3. Name it, choose an expiry date and copy it. Atlassian shows it only once.

Do not type the token into the CLI: the CLI saves its history. Set the environment variable `JIRA_TOKEN` before you start
DuckDB and read it with `getenv`, a function of the CLI. In Python, pass it as a parameter, so that it
is not in the text of the statement:

```python
con.execute("CREATE SECRET acme (TYPE jira, SITE 'acme', EMAIL 'you@example.com', API_TOKEN ?)", [os.environ["JIRA_TOKEN"]])
```

## The secret

`SITE` takes a name (`acme`), a host or an `https://` address, without a path. The secret `acme` of the block above is all
that is needed. `CREATE OR REPLACE SECRET` replaces one, for example with a new token.

A secret lasts as long as the DuckDB process. `CREATE PERSISTENT SECRET` writes the token **unencrypted** to disk: prefer a
secret for each session, read with `getenv`.

`jira_ping` checks the login:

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

## Attach the site

`ATTACH 'acme.atlassian.net' AS j (TYPE jira, ...)` attaches the site; the block above does it for two projects.

`ATTACH` finds the secret for the site. It asks Jira who you are, so a wrong token fails here.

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

The extension connects to the site itself. It does not use `HTTPS_PROXY` or DuckDB's `http_proxy` setting, so a site that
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

The token is not shown:

```sql
SELECT name, regexp_extract(secret_string, 'api_token=[^;]*') AS token FROM duckdb_secrets();
```

```text
┌──────┬────────────────────┐
│ name │       token        │
├──────┼────────────────────┤
│ acme │ api_token=redacted │
└──────┴────────────────────┘
```

The site and the e-mail address are shown there.

The login goes only to the site of the secret, over `https`, and redirects are not followed.

[Logging](reference.md#logging) says what DuckDB's HTTP log holds, and [errors](errors.md) what a wrong login says.
