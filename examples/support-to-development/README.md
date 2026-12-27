# Support to development: which complaint waits for which bug

A pump maker has two Jira projects. Customers complain in `SUP`; development keeps its bugs in `DEV`; a complaint is
linked to the bug that fixes it. Jira shows the link on one issue at a time. This example copies both projects into a
DuckDB file and answers, for all of them at once, what the two teams ask in their weekly meeting.

**All data here is invented**: the companies, the people, the pumps, the dates. It comes from the mock of this
repository, so you can run everything without a Jira account. The extension only reads, and so does the example.

| Step | Question |
|---|---|
| `00_connect.sql`, `01_copy.sql` | copy issues, links, comments, history, releases and sprints into `support.duckdb` |
| `02_waiting.sql` | which complaints wait for which bug, and in which release does it come? |
| `03_bugs.sql` | which bugs hurt most, and does development rate them as support does? |
| `04_late_release.sql` | what if a release is late? |
| `05_time.sql` | where does the time go between complaint and fix? |
| `06_meeting.sql` | the list for the weekly meeting, as CSV and Parquet |
| `07_dashboard_data.sql` | the files of the dashboard |

Run the steps in this order: a step uses the tables of the steps before it.

## Run it

You need a clone of this repository (no build, no submodules), a DuckDB CLI 2.0.1 or 1.5.6, `curl`, and for the mock
`python3` and [uv](https://docs.astral.sh/uv/). Install the extension once, then run the steps:

```bash
duckdb -unsigned -c "INSTALL jira FROM 'https://get.erpl.io'"
export DUCKDB=/path/to/duckdb          # if "duckdb" on the PATH is another version
examples/support-to-development/run.sh          # all steps, against the mock
examples/support-to-development/run.sh 03 04    # single steps; they read support.duckdb
```

`run.sh` starts DuckDB with `-unsigned`, as the extension's files are not signed. It takes the extension from
`build/release` if you built one, else the installed one; `JIRA_EXTENSION` names another file. The results below are from the mock with
"now" fixed at 30 June 2026 (`AS_OF`).

### Against your own site

```bash
export JIRA_SITE=yourname JIRA_EMAIL=you@example.com
read -rs JIRA_TOKEN && export JIRA_TOKEN
```

Paste the token and press Enter; nothing is shown, and it stays out of your shell history. Then:

```bash
examples/support-to-development/run.sh
```

Before you start `run.sh`, set these in `settings.sql`:

- the two project keys, and the column of `j.issues` that names the customer. The example reads a text field called
  "Customer". With the three variables above set, this lists what your site has:

  ```bash
  cd examples/support-to-development
  duckdb -unsigned -c "LOAD jira" -c ".read settings.sql" -c ".read 00_connect.sql" \
    -c "SELECT column_name, duckdb_type FROM jira_describe('j', 'issues') WHERE custom"
  ```

  If the type is a `STRUCT` (a select list), write `(COLUMNS(...)).name AS customer` in `01_copy.sql`. The error
  `resulted in an empty set of columns` means that no column has the name you set.
- the names of your bug issue types, link types, priorities and resolutions. Jira translates these names into the
  language of the account that logs in. Statuses need no setting: the queries use their category (`new`,
  `indeterminate`, `done`).

`support.duckdb` and `out/` then hold your site's content. They are ignored by git.

## 01: copy

```text
┌─────────┬────────┬──────┐
│ project │ issues │ open │
├─────────┼────────┼──────┤
│ DEV     │ 28     │ 16   │
│ SUP     │ 60     │ 46   │
└─────────┴────────┴──────┘
```

```text
┌───────┬────────────────────────┬──────────┬─────────┬──────────┬─────────┐
│ links │ link_entries_on_issues │ comments │ changes │ releases │ sprints │
├───────┼────────────────────────┼──────────┼─────────┼──────────┼─────────┤
│ 55    │ 110                    │ 134      │ 274     │ 3        │ 14      │
└───────┴────────────────────────┴──────────┴─────────┴──────────┴─────────┘
```

Jira puts a link on both of its issues, and `j.links` has a row for each: `outward` on the source ("blocks"), `inward` on
the target ("is blocked by"). Here 55 links appear as 110 rows. The step turns them into one row per link that always
reads source, type, target:

```sql
CREATE OR REPLACE TABLE link_ends AS
SELECT id, type.name AS type, direction, issue_key, linked_issue_key
FROM j.links
WHERE project_key IN (getvariable('support_project'), getvariable('dev_project'));

-- One row per link id, turned so that it always reads: source <type> target.
CREATE OR REPLACE TABLE links AS
SELECT DISTINCT id AS link_id, type,
       CASE direction WHEN 'outward' THEN issue_key ELSE linked_issue_key END AS source,
       CASE direction WHEN 'outward' THEN linked_issue_key ELSE issue_key END AS target
FROM link_ends
WHERE direction IS NOT NULL;
```

## 02: which complaints wait for which bug

A complaint waits for a bug if a link of one of the types in `settings.sql` joins them, in either direction. Which end
is the complaint follows from the project. Two links between the same two issues count once. A complaint without a bug
of its own that *duplicates* another complaint waits for that one's bug; here the direction matters.

```text
┌──────────────────┬──────────────┬─────────────┬──────┬─────────────────┬───────────┐
│     release      │ release_date │    state    │ bugs │ open_complaints │ customers │
├──────────────────┼──────────────┼─────────────┼──────┼─────────────────┼───────────┤
│ 4.1              │ 2026-03-27   │ released    │ 2    │ 4               │ 4         │
│ 4.2              │ 2026-06-12   │ late        │ 7    │ 25              │ 20        │
│ 4.3              │ 2026-09-25   │ planned     │ 4    │ 5               │ 5         │
│ (no fix version) │ NULL         │ not planned │ 2    │ 7               │ 4         │
└──────────────────┴──────────────┴─────────────┴──────┴─────────────────┴───────────┘
```

25 of the open complaints wait for release 4.2, whose date has passed.

```text
┌───────────┬───────────────────────────┬──────────┬───────────┬────────────────┬────────────────────────────────────────────────┐
│ complaint │         customer          │ priority │ days_open │   linked_to    │                    summary                     │
├───────────┼───────────────────────────┼──────────┼───────────┼────────────────┼────────────────────────────────────────────────┤
│ SUP-60    │ Luftschloss Gewächshäuser │ Highest  │ 6         │ NULL           │ Controller display stays dark                  │
│ SUP-49    │ Musterbräu Nordfeld GmbH  │ High     │ 37        │ NULL           │ Pump makes a knocking noise since installation │
│ SUP-58    │ Exemple Frères Irrigation │ High     │ 14        │ NULL           │ Leckage am Saugflansch nach Montage            │
│ SUP-53    │ Simulacra Brewing Ltd     │ Medium   │ 28        │ NULL           │ Flow is 10 % below the pump curve              │
│ SUP-14    │ Placeholder Dairy Co-op   │ Low      │ 124       │ DEV-10 (Story) │ Wish: show the remaining life of the seal      │
│ SUP-24    │ Fantasia Papier KG        │ Low      │ 102       │ DEV-14 (Story) │ Wish: alarm by push message                    │
└───────────┴───────────────────────────┴──────────┴───────────┴────────────────┴────────────────────────────────────────────────┘
```

Six open complaints have no bug. Four of them may be bugs that development does not know; the two wishes are linked to
a story.

```text
┌────────────────────────┬────────────┬───────────┬──────────────┐
│          news          │ complaints │ customers │ longest_days │
├────────────────────────┼────────────┼───────────┼──────────────┤
│ fixed, comes with 4.2  │ 12         │ 11        │ 66           │
│ fixed, released in 4.1 │ 4          │ 4         │ 121          │
│ closed without a fix   │ 2          │ 2         │ 101          │
└────────────────────────┴────────────┴───────────┴──────────────┘
```

```text
┌───────────┬──────────────────────────┬────────┬───────────────────┬─────────────┬────────────────────────┐
│ complaint │         customer         │  bugs  │ days_since_closed │ days_silent │          news          │
├───────────┼──────────────────────────┼────────┼───────────────────┼─────────────┼────────────────────────┤
│ SUP-16    │ Simulacra Brewing Ltd    │ DEV-1  │ 121               │ 98          │ fixed, released in 4.1 │
│ SUP-30    │ Fantasia Papier KG       │ DEV-1  │ 121               │ 92          │ fixed, released in 4.1 │
│ SUP-4     │ Ficticia Aguas S.A.      │ DEV-1  │ 121               │ 151         │ fixed, released in 4.1 │
│ SUP-29    │ Dummy Foods Südwest AG   │ DEV-7  │ 114               │ 92          │ fixed, released in 4.1 │
│ SUP-20    │ Probewasser Verbund GmbH │ DEV-11 │ 101               │ 112         │ closed without a fix   │
│ SUP-28    │ Testwerk Kühlanlagen AG  │ DEV-11 │ 101               │ 92          │ closed without a fix   │
│ SUP-36    │ Planspiel Pharma GmbH    │ DEV-20 │ 66                │ 71          │ fixed, comes with 4.2  │
│ SUP-48    │ Fantasia Papier KG       │ DEV-20 │ 66                │ 36          │ fixed, comes with 4.2  │
└───────────┴──────────────────────────┴────────┴───────────────────┴─────────────┴────────────────────────┘
```

**What it means.** 18 complaints wait for no bug any more. For six of them nothing else is missing: four are fixed in a
released version and two bugs were closed without a fix. Those customers can be told today, some of them for more than
three months. The other twelve can be told that the fix comes with 4.2.

## 03: which bugs hurt most

```text
┌────────┬────────────────────────────────────────────┬───────────┬────────────┬─────────┬─────────┬─────────────┬────────────────┬─────────────┬─────────┬───────────┐
│  bug   │                  summary                   │ customers │ complaints │  asked  │  rated  │ oldest_days │ complaint_days │   status    │ release │ in_sprint │
├────────┼────────────────────────────────────────────┼───────────┼────────────┼─────────┼─────────┼─────────────┼────────────────┼─────────────┼─────────┼───────────┤
│ DEV-2  │ Mechanical seal leaks below 0 °C           │ 9         │ 9          │ Highest │ Medium  │ 167         │ 816            │ In Progress │ 4.2     │ true      │
│ DEV-13 │ Controller does not restart after a power  │ 5         │ 5          │ Highest │ Highest │ 115         │ 326            │ Done        │ 4.2     │ false     │
│ DEV-5  │ Vibration around 2,900 rpm                 │ 4         │ 5          │ Highest │ Low     │ 144         │ 486            │ Backlog     │ -       │ false     │
│ DEV-1  │ Pressure reading is wrong at low temperatu │ 3         │ 3          │ High    │ High    │ 152         │ 364            │ Done        │ 4.1     │ false     │
│ DEV-12 │ Modbus drops the connection after some hou │ 3         │ 3          │ High    │ Medium  │ 108         │ 219            │ In Progress │ 4.2     │ true      │
│ DEV-16 │ Alarm mail is sent twice                   │ 3         │ 3          │ Low     │ Medium  │ 98          │ 193            │ Done        │ 4.2     │ false     │
│ DEV-11 │ Noise from the bearing after standstill    │ 2         │ 2          │ Medium  │ Low     │ 115         │ 210            │ Done        │ -       │ false     │
│ DEV-19 │ Weekly timer ignores daylight saving time  │ 2         │ 2          │ Medium  │ Medium  │ 81          │ 122            │ Done        │ 4.2     │ false     │
└────────┴────────────────────────────────────────────┴───────────┴────────────┴─────────┴─────────┴─────────────┴────────────────┴─────────────┴─────────┴───────────┘
```

```text
┌───────┬──────────────────────────────────┬───────────┬─────────┬────────┬─────────────┬─────────┐
│  bug  │             summary              │ customers │  asked  │ rated  │ oldest_days │ release │
├───────┼──────────────────────────────────┼───────────┼─────────┼────────┼─────────────┼─────────┤
│ DEV-2 │ Mechanical seal leaks below 0 °C │ 9         │ Highest │ Medium │ 167         │ 4.2     │
│ DEV-5 │ Vibration around 2,900 rpm       │ 4         │ Highest │ Low    │ 144         │ -       │
└───────┴──────────────────────────────────┴───────────┴─────────┴────────┴─────────────┴─────────┘
```

**What it means.** The leaking seal (DEV-2) keeps nine customers waiting, up to 167 days. Support has rated complaints
about it Highest, development rates the bug Medium. The vibration (DEV-5) is rated Low and has no release.

## 04: what if a release is late

The step takes the oldest release that is not released; `LATE_RELEASE=4.3 examples/support-to-development/run.sh 04`
asks about another. Step 06 reads its result, so run 04 again without it before you go on.

```text
┌─────────┬──────────────┬────────────────────┐
│ release │ release_date │ days_past_its_date │
├─────────┼──────────────┼────────────────────┤
│ 4.2     │ 2026-06-12   │ 18                 │
└─────────┴──────────────┴────────────────────┘
```

```text
┌───────────┬────────────┬──────┬────────────────────────────────┬─────────────────────┐
│ customers │ complaints │ bugs │ complaints_whose_bug_is_closed │ all_open_complaints │
├───────────┼────────────┼──────┼────────────────────────────────┼─────────────────────┤
│ 20        │ 25         │ 7    │ 12                             │ 46                  │
└───────────┴────────────┴──────┴────────────────────────────────┴─────────────────────┘
```

```text
┌────────┬────────────────────────────────────────────────────┬─────────────┬───────────┬────────────┐
│  bug   │                      summary                       │   status    │ customers │ complaints │
├────────┼────────────────────────────────────────────────────┼─────────────┼───────────┼────────────┤
│ DEV-2  │ Mechanical seal leaks below 0 °C                   │ In Progress │ 9         │ 9          │
│ DEV-13 │ Controller does not restart after a power failure  │ Done        │ 5         │ 5          │
│ DEV-12 │ Modbus drops the connection after some hours       │ In Progress │ 3         │ 3          │
│ DEV-16 │ Alarm mail is sent twice                           │ Done        │ 3         │ 3          │
│ DEV-19 │ Weekly timer ignores daylight saving time          │ Done        │ 2         │ 2          │
│ DEV-20 │ Web login fails with special characters in the pas │ Done        │ 2         │ 2          │
│ DEV-23 │ Dry-run protection trips too early                 │ In Progress │ 1         │ 1          │
└────────┴────────────────────────────────────────────────────┴─────────────┴───────────┴────────────┘
```

```text
┌──────────────────────────────┬────────────┬─────────┬─────────────┬────────────────┐
│           customer           │ complaints │ highest │ oldest_days │      bugs      │
├──────────────────────────────┼────────────┼─────────┼─────────────┼────────────────┤
│ Probewasser Verbund GmbH     │ 1          │ Highest │ 167         │ DEV-2          │
│ Testwerk Kühlanlagen AG      │ 1          │ Highest │ 143         │ DEV-2          │
│ Attrappen Chemie SE          │ 1          │ Highest │ 115         │ DEV-13         │
│ Beispiel Molkerei Grüntal eG │ 1          │ Highest │ 111         │ DEV-2          │
│ Märchenwald Sägewerk         │ 2          │ Highest │ 108         │ DEV-12, DEV-2  │
│ Modellstadt Fernwärme        │ 2          │ Highest │ 98          │ DEV-13, DEV-16 │
│ Erfunden & Söhne Metallbau   │ 1          │ Highest │ 89          │ DEV-13         │
│ Schablonen Textil KG         │ 2          │ Highest │ 55          │ DEV-12, DEV-2  │
│ Dummy Foods Südwest AG       │ 1          │ Highest │ 39          │ DEV-13         │
│ Nirgendwo Getränke GmbH      │ 1          │ Highest │ 35          │ DEV-2          │
└──────────────────────────────┴────────────┴─────────┴─────────────┴────────────────┘
```

**What it means.** Every one of the 20 customers waits for something in 4.2. For 12 of the 25 complaints the bug is
already closed: a patch release with those fixes would not have to wait for the seal.

## 05: where the time goes

The moments come from the history: when the link was added, when work on the bug began, when it was closed. "The
customer was told" is when the complaint was closed. The release date is the version's.

```text
┌─────────────────────────────────┬────────────┬─────────────┬───────────┬──────────────┐
│              stage              │ complaints │ median_days │ mean_days │ longest_days │
├─────────────────────────────────┼────────────┼─────────────┼───────────┼──────────────┤
│ until linked to the bug         │ 10         │ 2.5         │ 4.7       │ 21.7         │
│ waiting for development         │ 10         │ 0.0         │ 0.4       │ 4.3          │
│ development at work             │ 10         │ 4.4         │ 7.8       │ 26.0         │
│ waiting for the release         │ 10         │ 25.5        │ 24.9      │ 41.5         │
│ released, customer not yet told │ 10         │ 6.0         │ 5.2       │ 9.0          │
└─────────────────────────────────┴────────────┴─────────────┴───────────┴──────────────┘
```

```text
┌──────────────────────────────────┬─────────────────┬─────────────┬──────────────┐
│              stage               │ open_complaints │ median_days │ longest_days │
├──────────────────────────────────┼─────────────────┼─────────────┼──────────────┤
│ 0 not linked to a bug            │ 6               │ 32.5        │ 124          │
│ 1 waiting for development        │ 8               │ 57.0        │ 138          │
│ 2 development at work            │ 14              │ 16.0        │ 56           │
│ 3 fixed, waiting for the release │ 12              │ 29.5        │ 66           │
│ 4 nothing to wait for, not told  │ 6               │ 93.5        │ 101          │
└──────────────────────────────────┴─────────────────┴─────────────┴──────────────┘
```

```text
┌─────────────────────┬────────────┐
│    linked_after     │ complaints │
├─────────────────────┼────────────┤
│ 1: up to 2 days     │ 14         │
│ 2: 3 to 7 days      │ 26         │
│ 3: more than a week │ 10         │
└─────────────────────┴────────────┘
```

**What it means.** For the complaints that went the whole way, development was not the slow part: a median of 4.4 days at
work, but 25.5 days between the closed bug and the release. Only 10 complaints have gone the whole way, so read these
medians as a hint. Among the open ones, eight still wait for development to start, half of them for more than 57 days.
Support took more than a week to link 10 of 50 complaints.

## 06: the list for the meeting

```text
┌───────────────────────────────────┬────────┬────────────────────────────────────────────────┬───────────┬────────────┬─────────────┬─────────┐
│              action               │ issue  │                    summary                     │ customers │ complaints │ oldest_days │ release │
├───────────────────────────────────┼────────┼────────────────────────────────────────────────┼───────────┼────────────┼─────────────┼─────────┤
│ 1 tell the customers              │ DEV-13 │ Controller does not restart after a power fail │ 5         │ 5          │ 115         │ 4.2     │
│ 1 tell the customers              │ DEV-1  │ Pressure reading is wrong at low temperature   │ 3         │ 3          │ 152         │ 4.1     │
│ 1 tell the customers              │ DEV-16 │ Alarm mail is sent twice                       │ 3         │ 3          │ 98          │ 4.2     │
│ 1 tell the customers              │ DEV-11 │ Noise from the bearing after standstill        │ 2         │ 2          │ 115         │ -       │
│ 1 tell the customers              │ DEV-19 │ Weekly timer ignores daylight saving time      │ 2         │ 2          │ 81          │ 4.2     │
│ 1 tell the customers              │ DEV-20 │ Web login fails with special characters in the │ 2         │ 2          │ 73          │ 4.2     │
│ 1 tell the customers              │ DEV-7  │ Firmware update hangs at 99 %                  │ 1         │ 1          │ 95          │ 4.1     │
│ 2 raise the priority              │ DEV-2  │ Mechanical seal leaks below 0 °C               │ 9         │ 9          │ 167         │ 4.2     │
│ 2 raise the priority              │ DEV-5  │ Vibration around 2,900 rpm                     │ 4         │ 5          │ 144         │ -       │
│ 3 late release: patch or new date │ DEV-12 │ Modbus drops the connection after some hours   │ 3         │ 3          │ 108         │ 4.2     │
│ 3 late release: patch or new date │ DEV-23 │ Dry-run protection trips too early             │ 1         │ 1          │ 46          │ 4.2     │
│ 5 find the bug                    │ SUP-49 │ Pump makes a knocking noise since installation │ 1         │ 1          │ 37          │ -       │
│ 5 find the bug                    │ SUP-53 │ Flow is 10 % below the pump curve              │ 1         │ 1          │ 28          │ -       │
│ 5 find the bug                    │ SUP-58 │ Leckage am Saugflansch nach Montage            │ 1         │ 1          │ 14          │ -       │
└───────────────────────────────────┴────────┴────────────────────────────────────────────────┴───────────┴────────────┴─────────────┴─────────┘
```

Each bug appears once, under the first action that fits. The list is written to `out/meeting.csv` and
`out/meeting.parquet`. "Find the bug" lists complaints older than a week that are linked to nothing in development.

## Dashboard

`dashboard/support-to-development.sql` shows the same for a meeting, built with
[anofox-visualization](https://github.com/DataZooDE/anofox-visualization), one question per tab: who waits, which bugs,
what a late release holds back, where the time goes. It reads only the small Parquet files in `dashboard/data`, which
are committed, so it builds without Jira. With the `dashboard` CLI of its release:

```sh
cd examples/support-to-development/dashboard
dashboard --check support-to-development.sql --data data --strict
dashboard support-to-development.sql dashboard.html --data data    # one HTML file, open it in a browser
```

To show your own site's data there, run
`DASHBOARD_DATA="$PWD/examples/support-to-development/dashboard/data" examples/support-to-development/run.sh`.
Do not commit those files.

## Limits

- The example as a whole was run against the mock only. What it relies on was measured on a real Jira Cloud site: the shape
  of an issue's links, and how the history records a new link (assumptions J-53 and J-63). Where the history has no entry for
  a link, the time to link is empty.
- A link does not say when it was added: hence the history.
- Links to issues outside the two projects are not used.
- A complaint that duplicates a duplicate is not followed further.
- A release's date in Jira is the planned or recorded date; if the release went out on another day, step 05 is off by
  that much.
