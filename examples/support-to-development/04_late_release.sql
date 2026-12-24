-- What if a release is late (or later still): which customers and open complaints are affected?

SET VARIABLE late_release = coalesce(getvariable('late_release'),
    (SELECT name FROM versions WHERE NOT released ORDER BY release_date NULLS LAST, name LIMIT 1));

SELECT name AS release, release_date, date_diff('day', release_date, getvariable('as_of')::DATE) AS days_past_its_date
FROM versions WHERE name = getvariable('late_release');

-- The open complaints that wait for a bug of this release, fixed in the code or not.
CREATE OR REPLACE TABLE affected AS
SELECT c.key AS complaint, c.customer, c.priority, c.days_open, b.key AS bug, b.category = 'done' AS bug_closed
FROM waits w
JOIN complaints c ON c.key = w.complaint AND c.category <> 'done'
JOIN bugs b ON b.key = w.bug
WHERE b.release = getvariable('late_release');

SELECT count(DISTINCT customer) AS customers, count(DISTINCT complaint) AS complaints,
       count(DISTINCT bug) AS bugs,
       count(DISTINCT complaint) FILTER (bug_closed) AS complaints_whose_bug_is_closed,
       (SELECT count(*) FROM complaints WHERE category <> 'done') AS all_open_complaints
FROM affected;

-- Per bug: what a patch release could ship now, and what is still being worked on.
SELECT a.bug, left(b.summary, 50) AS summary, b.status, count(DISTINCT a.customer) AS customers,
       count(DISTINCT a.complaint) AS complaints
FROM affected a JOIN bugs b ON b.key = a.bug
GROUP BY ALL ORDER BY customers DESC, a.bug;

-- Per customer: whom to call first.
SELECT customer, count(DISTINCT complaint) AS complaints,
       arg_min(priority, list_position(getvariable('priorities'), priority)) AS highest,
       max(days_open) AS oldest_days, string_agg(DISTINCT bug, ', ' ORDER BY bug) AS bugs
FROM affected
GROUP BY ALL
ORDER BY list_position(getvariable('priorities'), highest), oldest_days DESC, customer
LIMIT 10;
