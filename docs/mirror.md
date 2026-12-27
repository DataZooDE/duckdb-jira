# Keep a copy up to date

[DuckDB Jira](../README.md) / Keep a copy

`jira_sync` keeps a table of your own database equal to what Jira has: issues, comments, worklogs, the history of changes
or links. Run it every night, and your reports read the copy instead of waiting for Jira. It only reads from Jira.

The examples run top to bottom as one session and are tested against a mock Jira. The data is invented: a pump maker with
the projects `DEV` and `SUP`. You need the [extension installed](../README.md#install) and your API token in the
environment variable `JIRA_TOKEN` ([connect](connect.md)). The session starts with:

<!-- runs -->
```sql
LOAD jira;
CREATE SECRET acme (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', API_TOKEN getenv('JIRA_TOKEN'));
ATTACH 'acme.atlassian.net' AS j (TYPE jira, PROJECTS ['DEV', 'SUP']);
ATTACH 'jira.duckdb' AS lake;
```

The copy goes into any attached DuckDB database, here the file `jira.duckdb`.

## The first run

```sql
SELECT mode, rows_read, inserted, updated, deleted, note
FROM jira_sync('j', 'issues', target := 'lake.main.issues');
```

```text
┌──────┬───────────┬──────────┬─────────┬─────────┬──────┐
│ mode │ rows_read │ inserted │ updated │ deleted │ note │
├──────┼───────────┼──────────┼─────────┼─────────┼──────┤
│ full │ 79        │ 79       │ 0       │ 0       │ NULL │
└──────┴───────────┴──────────┴─────────┴─────────┴──────┘
```

The next run reads only what changed since the last one (and the hour before it), compares the ids, and leaves the rest
alone:

```sql
SELECT mode, inserted, updated, deleted, note
FROM jira_sync('j', 'issues', target := 'lake.main.issues');
```

```text
┌─────────────┬──────────┬─────────┬─────────┬──────┐
│    mode     │ inserted │ updated │ deleted │ note │
├─────────────┼──────────┼─────────┼─────────┼──────┤
│ incremental │ 0        │ 0       │ 0       │ NULL │
└─────────────┴──────────┴─────────┴─────────┴──────┘
```

Every run is one transaction: if it fails, or you press Ctrl-C, the copy stays as it was. It commits on its own, so it is
refused inside `BEGIN`:

```sql
BEGIN;
SELECT * FROM jira_sync('j', 'issues', target := 'lake.main.issues');
```

```text
Invalid Input Error: jira_sync: jira_sync commits on its own; run it outside BEGIN ... COMMIT
```

What the runs did is beside the copy, in the schema `_jira`:

```sql
SELECT target, mode, committed, error FROM lake._jira.sync_runs ORDER BY started LIMIT 2;
```

```text
┌─────────────┬─────────────┬───────────┬───────┐
│   target    │    mode     │ committed │ error │
├─────────────┼─────────────┼───────────┼───────┤
│ main.issues │ full        │ true      │ NULL  │
│ main.issues │ incremental │ true      │ NULL  │
└─────────────┴─────────────┴───────────┴───────┘
```

## The nightly script

The script logs in as a [service account](connect.md#service-accounts). A mirror belongs to one user, the one whose login
made it, so the script has a database of its own, `nightly.duckdb`, and not the copy made above. Each table has its own
call. Save this as `nightly.sql`:

<!-- nightly -->
<!-- not run: a file of its own, in a session of its own; the tests run it twice -->
```sql
LOAD jira;
CREATE SECRET robot (TYPE jira, PROVIDER service_account, SITE 'acme.atlassian.net',
  API_TOKEN getenv('JIRA_SERVICE_TOKEN'));
ATTACH 'acme.atlassian.net' AS j (TYPE jira, SECRET robot, PROJECTS ['DEV', 'SUP']);
ATTACH 'nightly.duckdb' AS lake;
CALL jira_sync('j', 'issues', target := 'lake.main.issues');
CALL jira_sync('j', 'comments', target := 'lake.main.comments');
CALL jira_sync('j', 'worklogs', target := 'lake.main.worklogs');
CALL jira_sync('j', 'changelog', target := 'lake.main.changelog');
CALL jira_sync('j', 'links', target := 'lake.main.links');
```

and run it from cron, with the token of the service account in `JIRA_SERVICE_TOKEN`:

```bash
duckdb -unsigned -bail < nightly.sql
```

With `-bail` the first failure stops the script and the exit code is not zero. The tables after it keep what they had, so
they can be older than the ones before it.

- Install the extension once as the user that cron runs as: `INSTALL jira FROM 'https://get.erpl.io';`.
- Cron does not know the variables of your shell. Let the job read the token from a file that only this user can read.
- Cron starts in the home directory: change to the folder of the database first, or write its whole path in the script.
- The logins of service accounts are not yet tried on a real site. With your own API token, use the secret of the
  [quick start](../README.md#quick-start) in the script.

A run with another login than the one that made the mirror is refused:
`... mirrors <then>, not <now>; use another target, or full := true to load it anew`.

## Comments, worklogs, history and links

They are mirrored like issues. `query` and `PROJECTS` choose the issues whose rows are copied. When an issue changes, all
its comments, worklogs or links are replaced, so a comment that was deleted goes. The history of changes only grows.

<!-- runs -->
```sql
CALL jira_sync('j', 'comments', target := 'lake.main.comments');
CALL jira_sync('j', 'changelog', target := 'lake.main.changelog');
```

```sql
SELECT (SELECT count(*) FROM lake.main.comments) = (SELECT count(*) FROM j.comments) AS comments,
       (SELECT count(*) FROM lake.main.changelog) = (SELECT count(*) FROM j.changelog) AS changes;
```

```text
┌──────────┬─────────┐
│ comments │ changes │
├──────────┼─────────┤
│ true     │ true    │
└──────────┴─────────┘
```

If your user may not see some comments of an issue, the table `comments` is an [error](history.md#comments-and-worklogs),
and so is its copy. Leave that issue out: `query := 'project = SUP AND key != SUP-7'`.

The other tables (`projects`, `users`, `statuses`, `sprints`, ...) are short and read whole. Copy them with one line:
`CREATE OR REPLACE TABLE lake.main.sprints AS FROM j.sprints`. `attachments` cannot be mirrored: the same line works for
it, but it reads every issue each time, and it copies the list of files, not their bytes.

## What you can choose

| Option | Default | Meaning |
|---|---|---|
| `target` | required | `database.schema.table`, `database.table` or `table` |
| `query` | all issues | JQL without `ORDER BY`; Jira checks it before anything is touched |
| `fields` | all | column names to copy; `id` comes anyway, with `key` and `updated` for issues, `issue_id` for the others, and `linked_issue_id` for links |
| `deletes` | `'auto'` | `'none'` keeps deleted issues |
| `overlap` | 1 hour | how far before the last change a run reads again |
| `reconcile_every` | 0 | how often the ids are compared; 0: every run; NULL: only with a refresh |
| `refresh_every` | 7 days | how often everything is read again; NULL: never |
| `full` | `false` | drop the copy and load it anew |
| `max_delete` | see below | how many gone issues a run may remove |
| `accept_missing_projects` | none | projects whose issues may be removed |
| `accept_empty` | `false` | the copy may end empty |

A copy is bound to the site, the user, the table, `query`, `fields`, `PROJECTS` and `RICH_TEXT`. A call with other ones is
an error that says what differs; use another target, or `full := true`.

## What counts as deleted

Each run that compares ids removes rows of two kinds. They are not the same:

- **Left the query**: the issue is still in Jira but does not match `query` or lies in no project of `PROJECTS`. It is
  removed without asking and counted in `left_query`.
- **Gone**: Jira has it neither by its id nor in a search. It was deleted, or your user may no longer see it (Jira does
  not say which). It is removed and counted in `deleted`, unless the [guard](#the-guard-against-mass-deletion) stops it.

No issue is removed because a list did not name it: Jira is asked for it again, by its id and in a search. One about
which Jira's answers disagree, or are missing, stays; the next run reads it again, and the column `note` says so. An archived issue, and the issues of an archived project, stay as they are. In the other tables the rows of an issue go
with it, and so do, in `links`, the rows of the copied issues that pointed to a deleted one.

`deletes := 'none'` keeps what is gone; it still removes what left the query.

## The guard against mass deletion

A lost permission looks like a deletion. A run therefore removes at most 5 % of the copy or 20 issues, whichever is more,
as gone, counted in issues also in the other tables; `max_delete` sets another number. If more are gone, the run stops and nothing is changed:

<!-- message: guard -->
```text
Invalid Input Error: jira_sync: 21 of the 79 issues in lake.main.issues are gone from Jira: deleted, or hidden from the user of secret 'acme' (SUP: 21). A run removes up to 20 by itself. Check what the user may see; if they were deleted: max_delete := 21
```

Look at Jira first: did someone delete these issues, or did your user lose a right? If they were deleted, agree by
running the call once with the number of the message:

<!-- consent: guard -->
<!-- not run: needs issues that were deleted in Jira; the tests run it -->
```sql
CALL jira_sync('j', 'issues', target := 'lake.main.issues', max_delete := 21);
```

Do not leave a large `max_delete` in a script: it switches the guard off. If **all** issues are gone, or the copy would end
empty because of a loss, no number helps; agree with `accept_empty := true`.

## Projects that vanish

If a project that your `ATTACH` names in `PROJECTS` was **deleted**, or your user may not see it any more, `ATTACH` itself
fails, and with it the script:

<!-- message: attach -->
```text
Binder Error: ATTACH: project 'SUP' does not exist, or secret 'acme' may not see it. Projects it can see: DEV, HR. If it was deleted, leave it out of PROJECTS; a mirror then asks for accept_missing_projects
```

Take it out of `PROJECTS`. The copy then asks before it removes that project's issues:

```sql
ATTACH 'acme.atlassian.net' AS dev (TYPE jira, PROJECTS ['DEV']);
SELECT * FROM jira_sync('dev', 'issues', target := 'lake.main.issues');
```

```text
Invalid Input Error: jira_sync: lake.main.issues also mirrors project SUP, which is not in PROJECTS any more. Put it back, or remove its issues from the mirror: accept_missing_projects := ['SUP']
```

<!-- consent: project -->
<!-- not run: removes the issues of SUP; the tests run it -->
```sql
CALL jira_sync('dev', 'issues', target := 'lake.main.issues', accept_missing_projects := ['SUP']);
```

A copy of all projects (an `ATTACH` without `PROJECTS`) says this instead:

<!-- message: project -->
```text
Invalid Input Error: jira_sync: the user of secret 'acme' does not see project SUP any more, which has 40 issues in lake.main.issues. If the project was deleted: accept_missing_projects := ['SUP']
```

The names in `accept_missing_projects` are project keys. No `max_delete` replaces them. Take the consent out of your
script again: a project that later gets the same key would be excused too.

## A run that was killed

Only one run at a time works on a target. A run holds a claim and renews it while it works. Ctrl-C and errors give it
back. A process that is killed, or a machine that stops, leaves it behind, and the next run says:

<!-- message: claim -->
```text
Invalid Input Error: jira_sync: another run on lake.main.issues is in progress (run 5f0c1e2a9b7d4c11, since 2027-01-05 02:00:00+00). If it was killed, it is given up 3 hours after its last sign of life, or now: UPDATE lake._jira.sync_state SET running_since = NULL WHERE target = 'main.issues'
```

After 3 hours without a sign of life the next run takes over by itself. If you are sure that the other run is dead, run the
`UPDATE` of the message. If it is alive after all, it fails at the end and changes nothing.

## What a refresh is for

Every run reads what has a new `updated`. Jira changes some things without moving it. Every 7 days (`refresh_every`) a run
reads every row again and applies the differences:

| Only after a refresh | |
|---|---|
| names of statuses, sprints, versions, users and projects | and the project part of `key` after a project was renamed |
| `parent`, `subtasks`, `issue_links` | they show *other* issues |
| the key of a link's other end (`linked_issue_key` in `links`) | it changes when that issue moves |
| `votes`, `watches`, sums over sub-tasks | |
| links to a deleted issue that the copy does not cover | |

It is also the safety net for a search that was far behind: Jira's search lags behind its data, mostly by minutes. A copy
whose row count is not the one that the last run left (you deleted rows by hand) is read again too, and `note` says so.

**History that Jira left out.** Jira does not say when it leaves an issue out of an answer about the history. A run asks
again for an issue that came with no changes, or with fewer than the copy has. If some are still missing, the copy keeps
them, the next run reads the issue again, and `note` says:

```text
Jira brought less of the history of 1 issue (10007) than the mirror has; the changes stay, and the next run reads it again
```

One case cannot be seen: Jira leaves an issue out twice and the copy had no change of it. Its history arrives when the
issue changes again, or with the refresh.

If fields are renamed in Jira while a run reads them, it fails with
`jira_sync: fields were renamed in Jira while they were read. Run the statement again`. The copy is as it was.

## Who sees what

The copy holds what the login of the secret may see, without any of Jira's rights: whoever can read your database reads
all of it.

Whoever can write into the target database can change the state in `_jira` too, and so what the next run reads and
deletes in the copy.

`jira_sync` does not run after `SET lock_configuration = true`: a run copies the settings of your session to a connection of
its own. Run it before you lock.

## DuckLake

A DuckLake is a database like any other: `ATTACH 'ducklake:...' AS lake` and `target := 'lake.main.issues'`. Each run adds
two snapshots (one more for each hour that it runs, more on the first run), so you can look at the copy of last Monday with
`FROM lake.main.issues AT (VERSION => 5)`. Two copies in one DuckLake can be run at the same time if the lake's catalog can
be opened by two processes (PostgreSQL, SQLite); the one that collides repeats its changes. Make
a new lake with one `ATTACH` before two processes use it: with a SQLite catalog, two that make it at once fail with
`database is locked`.
