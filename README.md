<h1 align="center">DuckDB Jira</h1>
<p align="center"><strong>Query and change Jira Cloud with SQL</strong></p>

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-BSL%201.1-blue.svg" alt="License: BSL 1.1"></a>
  <img src="https://img.shields.io/badge/DuckDB-2.0.1%20%7C%201.5.6-green.svg" alt="DuckDB 2.0.1 | 1.5.6">
  <a href="https://github.com/DataZooDE/duckdb-jira/actions/workflows/Checks.yml"><img src="https://github.com/DataZooDE/duckdb-jira/actions/workflows/Checks.yml/badge.svg?branch=main" alt="Checks"></a>
</p>

A DuckDB extension that attaches a Jira Cloud site as a SQL catalog: issues, projects, users, versions, components,
boards, sprints, statuses, comments, worklogs, attachments, links and the history of changes are tables. You filter, join
and aggregate them with DuckDB, and filters are sent to Jira where that cannot lose rows. You change issues with `INSERT`,
`UPDATE` and `DELETE`, and `jira_sync` keeps a copy of issues, comments, worklogs, links and history in your own database.

[Quick start](#quick-start), [Change issues](#change-issues), [Attachments](#attachments),
[Claude Code plugin](#claude-code-plugin), [What it does not do yet](#what-it-does-not-do-yet),
[Key features](#key-features), [Install](#install), [Connect](#connect), [Examples](#examples), [Guides](#guides),
[Limits](#limits), [Build and test](#build-and-test), [Telemetry](#telemetry), [License](#license)

## Quick start

You need the [DuckDB CLI](https://duckdb.org/docs/installation/), version 2.0.1 or 1.5.6 (`duckdb --version`), and an
[API token](#connect). Put the token into the environment variable `JIRA_TOKEN`, in a way that leaves it in no history: run
this line, then paste the token and press Enter. Nothing is shown. On Linux and macOS, in bash or zsh:

```bash
read -rs JIRA_TOKEN && export JIRA_TOKEN
```

On Windows, in PowerShell:

```powershell
$env:JIRA_TOKEN = [Net.NetworkCredential]::new('', (Read-Host 'Token' -AsSecureString)).Password
```

Start DuckDB in the same terminal. `-unsigned` is needed because the files are [not signed](#install):

```bash
duckdb -unsigned
```

Install the extension once:

<!-- not run: installs from a repository -->
```sql
INSTALL jira FROM 'https://get.erpl.io';
```

Then load it and log in. Replace `acme.atlassian.net`, the e-mail address and, further down, the project keys `DEV` and
`SUP` with yours. The results shown here are invented: they are of a pump maker. (`getenv` is a function of the CLI; for
Python see [connect](docs/connect.md#the-api-token).)

<!-- runs -->
```sql
LOAD jira;
CREATE SECRET acme (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', API_TOKEN getenv('JIRA_TOKEN'));
```

```sql
SELECT ok, user_name, time_zone FROM jira_ping('acme');   -- checks the login
```

```text
┌──────┬────────────────┬───────────────┐
│  ok  │   user_name    │   time_zone   │
├──────┼────────────────┼───────────────┤
│ true │ Mara Lindqvist │ Europe/Berlin │
└──────┴────────────────┴───────────────┘
```

<!-- runs -->
```sql
ATTACH 'acme.atlassian.net' AS j (TYPE jira, PROJECTS ['DEV', 'SUP']);
```

How many issues are where:

```sql
SELECT project.key AS project, status.category AS category, count(*) AS issues
FROM j.issues
GROUP BY ALL
ORDER BY ALL;
```

```text
┌─────────┬───────────────┬────────┐
│ project │   category    │ issues │
├─────────┼───────────────┼────────┤
│ DEV     │ done          │ 11     │
│ DEV     │ indeterminate │ 8      │
│ DEV     │ new           │ 20     │
│ SUP     │ done          │ 12     │
│ SUP     │ indeterminate │ 11     │
│ SUP     │ new           │ 17     │
└─────────┴───────────────┴────────┘
```

`status.category` is `new`, `indeterminate` (in progress) or `done`, in every language.

## Change issues

**This changes a real issue: take a test project and an issue of your own.** Jira may send mails about it. New issues,
comments, new statuses, links, files and deletes cannot be sent silently, and edits only if you administer the project.

An `ATTACH` is read-only until it says `READ_ONLY false`. This one writes to the project `DEV` only:

<!-- runs -->
```sql
ATTACH 'acme.atlassian.net' AS w (TYPE jira, PROJECTS ['DEV'], READ_ONLY false);
BEGIN;
UPDATE w.issues SET due_date = DATE '2026-03-31' WHERE key = 'DEV-4';
COMMIT;
```

`jira_last_commit()` says what became of each change:

```sql
SELECT key, status, verification, error_message FROM jira_last_commit();
```

```text
┌───────┬─────────┬──────────────┬───────────────┐
│  key  │ status  │ verification │ error_message │
├───────┼─────────┼──────────────┼───────────────┤
│ DEV-4 │ applied │ matched      │ NULL          │
└───────┴─────────┴──────────────┴───────────────┘
```

Nothing is sent before `COMMIT`, and `ROLLBACK` drops it. What Jira took cannot be rolled back. An `UPDATE` without
`WHERE` changes every issue in `PROJECTS`, so run the `WHERE` as a `SELECT` first. New issues, deletes,
comments and the values of each column: [writing](docs/reference.md#writing).

## Attachments

`attachments` lists the files of issues:

```sql
SELECT issue_key, filename, size FROM j.attachments WHERE issue_key = 'SUP-2' ORDER BY id;
```

```text
┌───────────┬───────────────┬──────┐
│ issue_key │   filename    │ size │
├───────────┼───────────────┼──────┤
│ SUP-2     │ pressures.csv │ 51   │
│ SUP-2     │ invoice.xml   │ 141  │
└───────────┴───────────────┴──────┘
```

`jira_attachment_content` reads their bytes, of one issue or a list of issues:

```sql
SELECT filename, decode(content) AS text
FROM jira_attachment_content('j', 'SUP-5') ORDER BY id;
```

```text
┌──────────┬──────────────┐
│ filename │     text     │
├──────────┼──────────────┤
│ log.txt  │ first run\n  │
│ log.txt  │ second run\n │
└──────────┴──────────────┘
```

Each row that you insert into `uploads` is a new file, sent at `COMMIT`. `content` takes text and bytes:

<!-- runs -->
```sql
INSERT INTO w.uploads (issue_key, filename, content) VALUES ('DEV-4', 'note.txt', 'Seals are on their way');
```

```sql
SELECT key, summary AS filename, status, verification FROM jira_last_commit();
```

```text
┌───────┬──────────┬─────────┬──────────────┐
│  key  │ filename │ status  │ verification │
├───────┼──────────┼─────────┼──────────────┤
│ DEV-4 │ note.txt │ applied │ matched      │
└───────┴──────────┴─────────┴──────────────┘
```

More on [reading](docs/reference.md#files-of-issues) and [uploading](docs/reference.md#uploading-files) files.

## Claude Code plugin

The repository is also a plugin marketplace for [Claude Code](https://claude.com/claude-code):

```text
/plugin marketplace add DataZooDE/duckdb-jira
/plugin install jira@duckdb-jira
```

It adds four skills: connecting, querying, writing and mirroring. Their SQL and names are tested against the extension.

## What it does not do yet

- **Jira Cloud only**, not Jira Server or Data Center.
- **Service accounts only tested against a simulation.** Their logins have run against a simulated Atlassian, not yet a
  real one. The browser sign-in has been tried on one real site, but not for attachments.
- **No signed files.** DuckDB has to be started with `-unsigned`.

## Key features

**Read**
- Every field of your site is a column of `issues`, custom fields under their labels (`story_points`)
- Filters run in Jira where that cannot lose rows, and `EXPLAIN` shows the JQL
- Your own JQL with `jira_query`; the rest of the REST API with `jira_request`
- Large results are read in parallel, and the extension waits when Jira asks it to

**Write**
- `INSERT`, `UPDATE` and `DELETE` of issues, a new status included; `INSERT` of comments, worklogs, links and files
- An `ATTACH` is read-only until you say `READ_ONLY false`; deleting needs `ALLOW_DELETE true` too
- Nothing is sent before `COMMIT`, and `jira_last_commit()` says what became of each change. Jira has no rollback: what it
  took stays ([writing](docs/reference.md#writing))

**Keep a copy**
- `jira_sync` brings a table of any attached DuckDB database, also a DuckLake, up to date: it reads what changed, removes
  what was deleted, and stops before a mass deletion ([guide](docs/mirror.md))

**History**
- `changelog` has one row for each changed field, for time in status and other flow questions
- Comments, worklogs, attachments and the links between issues are tables; `jira_attachment_content` reads the bytes of files

**Safety**
- Read-only until an `ATTACH` says `READ_ONLY false`; tokens and client secrets are redacted in `duckdb_secrets()` and are
  sent only to the site of the secret or to Atlassian, over `https`
- A value that does not fit its column is read as NULL and listed by `jira_conversion_failures()`

**Tested**
- DuckDB 2.0.1 and 1.5.6
- Every test runs against a mock Jira and a mock of Atlassian's sign-in; the user stories that fit any site also ran on a
  real Jira Cloud site. What the mock takes for granted is in [docs/assumptions.md](docs/assumptions.md)
- The SQL examples of this page and the guides run as tests

## Install

Releases are at get.erpl.io, for DuckDB 2.0.1 and 1.5.6 on Linux (x86-64 and ARM), macOS on ARM and Windows on x86-64:

<!-- not run: installs from a repository -->
```sql
INSTALL jira FROM 'https://get.erpl.io';
LOAD jira;
```

These files are not signed, so start DuckDB with `duckdb -unsigned`, which turns off the signature check for every
extension that the process loads. In Python: `duckdb.connect(config={'allow_unsigned_extensions': 'true'})`. A newer
release comes with `FORCE INSTALL` instead of `INSTALL`; `SELECT jira_version();` says which one is loaded.

### Build it yourself

It needs a C++ toolchain, CMake, Ninja and [vcpkg](https://github.com/microsoft/vcpkg) for OpenSSL and zlib. The build is
for DuckDB 2.0.1; the code is also tested with DuckDB 1.5.6 (`scripts/test_on_1.5.6.sh`).

```bash
git clone --recurse-submodules https://github.com/DataZooDE/duckdb-jira
cd duckdb-jira
VCPKG_TOOLCHAIN_PATH=/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake GEN=ninja make release
duckdb -unsigned     # a DuckDB CLI of the same version; your own build is not signed either
```

Load it with its path instead of `LOAD jira;`: `LOAD 'build/release/extension/jira/jira.duckdb_extension';`.

## Connect

Four ways to log in, chosen with the `PROVIDER` of the secret:

| `PROVIDER` | Who it is |
|---|---|
| `api_token` (the default) | you, with your e-mail address and an API token |
| `oauth_authorization_code` | you, signed in in a browser through your own OAuth app |
| `service_account` | a service account, with its API token |
| `oauth_client_credentials` | a service account, with its OAuth credential |

How to set each up: [docs/connect.md](docs/connect.md#four-ways-to-log-in).

The simplest is an API token:

1. Open <https://id.atlassian.com/manage-profile/security/api-tokens>.
2. Choose **Create API token**, not the one with scopes. A token with scopes does not work at the site's own address.
3. Name it, choose an expiry date and copy it. Atlassian shows it only once.

Do not type the token into the CLI: the CLI saves its history. Set `JIRA_TOKEN` before you start DuckDB and read it with
`getenv`, as in the [quick start](#quick-start). `ATTACH` asks Jira who you are, so a wrong token fails there.
`PROJECTS` keeps scans small; leave it out to see all you may see. Python, the other `ATTACH` options, proxies and
certificates: [docs/connect.md](docs/connect.md).

### Sign in with a browser

[Make an app](docs/connect.md#make-an-app) in Atlassian's developer console, then:

<!-- runs -->
```sql
CREATE PERSISTENT SECRET me (TYPE jira, PROVIDER oauth_authorization_code, SITE 'acme.atlassian.net',
  CLIENT_ID 'your-client-id', CLIENT_SECRET getenv('JIRA_CLIENT_SECRET'));
```

```sql
SELECT user_name, granted_scope, stored_in FROM jira_login('me');   -- opens the browser
```

```text
┌────────────────┬───────────────────────────────┬────────────┐
│   user_name    │         granted_scope         │ stored_in  │
├────────────────┼───────────────────────────────┼────────────┤
│ Mara Lindqvist │ read:jira-user read:jira-work │ local_file │
└────────────────┴───────────────────────────────┴────────────┘
```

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

The login is renewed by itself and kept in the secret, **unencrypted** on disk for a `PERSISTENT` one; use a secret
without `PERSISTENT` where that matters. Creating the secret again removes the login. Do not copy the file of the secret to
another computer: the two would end the login for each other. Sign in on each computer instead.

`me` is there in every later session. If you also make a secret `acme` for the same site, name one in each `ATTACH`, as in
`(TYPE jira, SECRET acme)`, or remove the stored one with `DROP PERSISTENT SECRET me`. More on both:
[docs/connect.md](docs/connect.md#sign-in-with-a-browser).

## Examples

These continue the session of the quick start.

### Open support issues, oldest first

```sql
SELECT key, summary, status.name AS status, assignee.name AS assignee
FROM j.issues
WHERE project.key = 'SUP' AND status.category <> 'done'
ORDER BY created
LIMIT 5;
```

```text
┌───────┬────────────────────────────────────┬─────────────┬──────────────┐
│  key  │              summary               │   status    │   assignee   │
├───────┼────────────────────────────────────┼─────────────┼──────────────┤
│ SUP-1 │ Seal leaks above 8 bar (2)         │ In Progress │ NULL         │
│ SUP-2 │ Firmware update hangs at 99 % (3)  │ To Do       │ Jürgen Weiß  │
│ SUP-4 │ Login page shows "null" (5)        │ To Do       │ Jürgen Weiß  │
│ SUP-8 │ Seal leaks above 8 bar (10)        │ To Do       │ Zoë 🚀 Ngata │
│ SUP-9 │ Firmware update hangs at 99 % (11) │ In Progress │ Tomasz Wrona │
└───────┴────────────────────────────────────┴─────────────┴──────────────┘
```

### Story points per sprint

Custom fields are columns named by their label, in snake case.

```sql
SELECT s.name AS sprint, s.state, count(*) AS issues, sum(i.story_points) AS points
FROM (SELECT story_points, unnest(sprint.id) AS sprint_id FROM j.issues) i
JOIN j.sprints s ON s.id = i.sprint_id
GROUP BY ALL
ORDER BY sprint;
```

```text
┌─────────────────┬────────┬────────┬────────┐
│     sprint      │ state  │ issues │ points │
├─────────────────┼────────┼────────┼────────┤
│ DEV Sprint 1    │ closed │ 9      │ 28.0   │
│ DEV Sprint 2    │ active │ 8      │ 29.5   │
│ DEV Sprint 3 🎯 │ future │ 8      │ 20.5   │
└─────────────────┴────────┴────────┴────────┘
```

### Support issues closed per week

`changelog` is the history of changes, one row for each changed field. Count the changes to the status `Done` (its name on
this site; yours may have another):

```sql
SELECT date_trunc('week', created)::DATE AS week, count(*) AS closed
FROM j.changelog
WHERE project_key = 'SUP' AND field_id = 'status' AND to_text = 'Done'
GROUP BY ALL
ORDER BY week;
```

```text
┌────────────┬────────┐
│    week    │ closed │
├────────────┼────────┤
│ 2026-01-05 │ 4      │
│ 2026-01-12 │ 3      │
│ 2026-01-19 │ 1      │
│ 2026-01-26 │ 4      │
└────────────┴────────┘
```

For the time an issue spent in each status, see [time in status](docs/history.md#time-in-status).

### A filter pasted from Jira

`jira_query` takes JQL as you have it in Jira's search, keeps its `ORDER BY`, and returns the columns of `issues`.

```sql
SELECT key, summary, priority.name AS priority, status.name AS status
FROM jira_query('j', 'priority in (Highest, High) AND statusCategory != Done ORDER BY updated DESC')
LIMIT 5;
```

```text
┌────────┬─────────────────────────────────────────────────┬──────────┬─────────────┐
│  key   │                     summary                     │ priority │   status    │
├────────┼─────────────────────────────────────────────────┼──────────┼─────────────┤
│ SUP-39 │ Vibration at 2,900 rpm (47)                     │ Highest  │ In Progress │
│ SUP-35 │ Seal leaks above 8 bar (42)                     │ Highest  │ To Do       │
│ SUP-34 │ Druckanzeige zeigt falschen Wert bei Kälte (41) │ Highest  │ In Progress │
│ SUP-31 │ Dichtung löst sich (38)                         │ High     │ In Progress │
│ SUP-18 │ Dichtung löst sich (22)                         │ Highest  │ To Do       │
└────────┴─────────────────────────────────────────────────┴──────────┴─────────────┘
```

A longer example, with invented data and a dashboard: [which complaint waits for which bug](examples/support-to-development/README.md),
from a support project to development and back.

## Guides

| Guide | What is in it |
|---|---|
| [Connect](docs/connect.md) | the four logins, secrets, `ATTACH` options, proxies and certificates |
| [Tables](docs/tables.md) | the tables, the columns of `issues`, ids, lists and structs, rich text |
| [Filters and JQL](docs/filters.md) | what is sent to Jira, how to read less, `jira_query` |
| [History, comments and worklogs](docs/history.md) | changelog, time in status, comments, worklogs |
| [Files of issues](docs/reference.md#files-of-issues) | list, read and [upload](docs/reference.md#uploading-files) attachments |
| [Keep a copy up to date](docs/mirror.md) | `jira_sync`, the nightly script, what counts as deleted |
| [Reference](docs/reference.md) | functions, writing, settings, logging, limits |
| [Errors](docs/errors.md) | error texts and what to do |

For work on the extension: [architecture](docs/architecture.md), [design](docs/design/duckdb-layer.md),
[decisions](docs/decisions.md), [what is assumed about Jira](docs/assumptions.md).

## Limits

- **You see what your Jira user sees.** Hidden projects, issues and fields are missing without a word.
- **A scan is not a snapshot**, and Jira's search lags behind its data: a filter sent to Jira can miss an issue that was
  just changed.
- Comments, worklogs, attachments, links and history cost requests in proportion to the issues read: filter by project or issue.
- A copy made by `jira_sync` holds what its login may see, without Jira's rights.

The full list is in [the reference](docs/reference.md#limits).

## Build and test

```bash
GEN=ninja make release
make test                      # every suite, against the mock; no Jira site is needed
scripts/run_readme_tests.sh    # the examples of this page and the guides
scripts/test_on_1.5.6.sh       # the same suites with DuckDB 1.5.6
```

`make test` also needs [uv](https://docs.astral.sh/uv/), Python 3 and curl, and runs on Linux on x86-64: it downloads a
stock DuckDB CLI. Clone with the whole history of the submodules, as above: the build takes the DuckDB version from the
tag of the `duckdb` submodule.

## Telemetry

When it loads, the extension tells DataZoo (through PostHog) that it was loaded, and whether it showed the notice below:
its version, the DuckDB version, the operating system and processor architecture, whether it runs in CI or a container, an
id of the session and one that is a hash of the machine's id. No Jira data, SQL or login is in it. Set
`DATAZOO_DISABLE_TELEMETRY=1` before you start DuckDB to prevent it. A database opened with
`enable_external_access = false` sends nothing either.

In a terminal, `LOAD` shows a notice with the address of this project, at most once a day. `DATAZOO_NO_BANNER=1` before the
start turns it off.

## License

[Business Source License 1.1](LICENSE): production use is allowed, except offering the extension to third parties as a
hosted or embedded service. Each version becomes MPL 2.0 after four years at the latest.
