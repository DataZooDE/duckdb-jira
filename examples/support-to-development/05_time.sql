-- Where does the time go between a complaint and its fix? From the history of status changes and links.

-- When work on a bug began (first change into an "in progress" status) and when it was closed (last change into a
-- "done" status).
CREATE OR REPLACE TABLE bug_times AS
SELECT b.key AS bug,
       min(h.created) FILTER (s.category = 'indeterminate') AS started,
       max(h.created) FILTER (s.category = 'done' AND b.category = 'done') AS closed
FROM bugs b
LEFT JOIN changes h ON h.issue_key = b.key AND h.field = 'status'
LEFT JOIN statuses s ON s.id = h.to_id
GROUP BY ALL;

-- The moments of each complaint that waits for a bug: created, linked, work started, bug closed, fix released, and
-- the complaint closed, which is taken as "the customer was told". A moment cannot be earlier than the one before
-- it: a complaint about a bug that was already being worked on waits zero days for development. "Released" is the
-- release date of the version, once it is marked as released.
CREATE OR REPLACE TABLE journey AS
WITH linked AS (
    SELECT w.complaint, min(h.created) AS linked_at
    FROM waits w
    JOIN changes h ON h.issue_key = w.complaint AND h.field = 'Link'
                  AND coalesce(h.to_id, regexp_extract(h.to_text, '[A-Z][A-Z0-9_]*-[0-9]+$')) = coalesce(w.via, w.bug)
    GROUP BY ALL
), work AS (
    SELECT w.complaint, min(t.started) AS started,
           CASE WHEN bool_and(t.closed IS NOT NULL) THEN max(t.closed) END AS bug_closed,
           bool_or(b.release IS NOT NULL AND NOT b.released) AS release_open,
           max(b.release_date)::TIMESTAMPTZ AS release_date
    FROM waits w JOIN bug_times t USING (bug) JOIN bugs b ON b.key = w.bug
    GROUP BY ALL
), moments AS (
SELECT c.key AS complaint, c.category = 'done' AS told, c.created,
       greatest(l.linked_at, c.created) AS linked_at,
       CASE WHEN w.started IS NOT NULL THEN greatest(w.started, l.linked_at, c.created) END AS started_at,
       CASE WHEN w.bug_closed IS NOT NULL THEN greatest(w.bug_closed, l.linked_at, c.created) END AS fixed_at,
       CASE WHEN c.category = 'done' THEN c.resolved END AS told_at,
       w.release_open, w.release_date
FROM complaints c
JOIN work w ON w.complaint = c.key
LEFT JOIN linked l ON l.complaint = c.key
)
SELECT complaint, told, created, linked_at, started_at, fixed_at,
       CASE WHEN fixed_at IS NULL THEN NULL
            WHEN release_open THEN told_at      -- told before the release is out; NULL while the complaint is open
            ELSE greatest(fixed_at, least(release_date, told_at)) END AS released_at,
       told_at
FROM moments;

-- Complaints that went the whole way: how long each stage took.
SELECT stage, count(*) AS complaints, round(median(days), 1) AS median_days, round(avg(days), 1) AS mean_days,
       round(max(days), 1) AS longest_days
FROM (
    SELECT unnest([
        {'no': 1, 'stage': 'until linked to the bug', 'days': date_diff('hour', created, linked_at) / 24},
        {'no': 2, 'stage': 'waiting for development', 'days': date_diff('hour', linked_at, started_at) / 24},
        {'no': 3, 'stage': 'development at work', 'days': date_diff('hour', started_at, fixed_at) / 24},
        {'no': 4, 'stage': 'waiting for the release', 'days': date_diff('hour', fixed_at, released_at) / 24},
        {'no': 5, 'stage': 'released, customer not yet told', 'days': date_diff('hour', released_at, told_at) / 24}
    ], recursive := true)
    FROM journey
    WHERE told AND linked_at IS NOT NULL AND started_at IS NOT NULL AND fixed_at IS NOT NULL
)
GROUP BY no, stage ORDER BY no;

-- Open complaints: where each one stands, and since when.
CREATE OR REPLACE TABLE stuck AS
SELECT c.key AS complaint,
       CASE WHEN w.complaint IS NULL THEN '0 not linked to a bug'
            WHEN j.released_at IS NOT NULL THEN '4 nothing to wait for, not told'
            WHEN j.fixed_at IS NOT NULL THEN '3 fixed, waiting for the release'
            WHEN j.started_at IS NOT NULL THEN '2 development at work'
            ELSE '1 waiting for development' END AS stage,
       date_diff('day', coalesce(j.released_at, j.fixed_at, j.started_at, j.linked_at, c.created),
                 getvariable('as_of')) AS days_in_stage
FROM complaints c
LEFT JOIN journey j ON j.complaint = c.key
LEFT JOIN (SELECT DISTINCT complaint FROM waits) w ON w.complaint = c.key
WHERE c.category <> 'done';

SELECT stage, count(*) AS open_complaints, round(median(days_in_stage), 1) AS median_days,
       max(days_in_stage) AS longest_days
FROM stuck GROUP BY ALL ORDER BY stage;

-- How long support takes to find the bug.
SELECT CASE WHEN days <= 2 THEN '1: up to 2 days' WHEN days <= 7 THEN '2: 3 to 7 days'
            ELSE '3: more than a week' END AS linked_after, count(*) AS complaints
FROM (SELECT date_diff('hour', created, linked_at) / 24 AS days FROM journey WHERE linked_at IS NOT NULL)
GROUP BY ALL ORDER BY ALL;
