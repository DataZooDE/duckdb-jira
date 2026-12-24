-- The dashboard's data: small Parquet files made from the local tables, one per thing it shows.

SET VARIABLE out = getenv('DASHBOARD_DATA');

COPY (SELECT getvariable('as_of') AS as_of, getvariable('late_release') AS late_release)
TO (getvariable('out') || '/run.parquet');

COPY (SELECT coalesce(b.release, 'no fix version') AS release, b.release_date,
             CASE WHEN b.release IS NULL THEN 'not planned' WHEN b.released THEN 'released'
                  WHEN b.release_date < getvariable('as_of')::DATE THEN 'late' ELSE 'planned' END AS state,
             c.key AS complaint, c.customer, c.priority, c.days_open, b.key AS bug, b.summary AS bug_summary,
             b.status AS bug_status, b.category = 'done' AS bug_closed
      FROM waits w JOIN complaints c ON c.key = w.complaint AND c.category <> 'done' JOIN bugs b ON b.key = w.bug
      ORDER BY complaint, bug)
TO (getvariable('out') || '/waiting.parquet');

COPY (SELECT * FROM bug_pain ORDER BY bug) TO (getvariable('out') || '/bugs.parquet');

COPY (SELECT s.complaint, c.customer, c.priority, c.assignee, s.stage, s.days_in_stage, c.days_open, c.summary
      FROM stuck s JOIN complaints c ON c.key = s.complaint ORDER BY s.complaint)
TO (getvariable('out') || '/open.parquet');

COPY (SELECT complaint, date_diff('hour', created, linked_at) / 24 AS link_days,
             date_diff('hour', linked_at, started_at) / 24 AS queue_days,
             date_diff('hour', started_at, fixed_at) / 24 AS work_days,
             date_diff('hour', fixed_at, released_at) / 24 AS release_days,
             date_diff('hour', released_at, told_at) / 24 AS tell_days, told
      FROM journey ORDER BY complaint)
TO (getvariable('out') || '/journey.parquet');

SELECT 'written' AS dashboard_data;
