-- Which bugs hurt most, and does development rate them as support does?

-- One row per bug that still has open complaints. "asked" is the highest priority of these complaints, "rated" is
-- the bug's own. levels_below says how many steps the bug is rated below what the complaints ask for.
CREATE OR REPLACE TABLE bug_pain AS
SELECT b.key AS bug, b.summary, b.status, b.category, coalesce(b.release, '-') AS release,
       count(DISTINCT c.customer) AS customers, count(*) AS complaints,
       arg_min(c.priority, list_position(getvariable('priorities'), c.priority)) AS asked,
       b.priority AS rated,
       list_position(getvariable('priorities'), b.priority)
         - min(list_position(getvariable('priorities'), c.priority)) AS levels_below,
       max(c.days_open) AS oldest_days, sum(c.days_open) AS complaint_days,
       coalesce(list_has_any(b.sprints, (SELECT list(name) FROM sprints WHERE state = 'active')), false)
         AS in_sprint
FROM waits w
JOIN complaints c ON c.key = w.complaint AND c.category <> 'done'
JOIN bugs b ON b.key = w.bug
GROUP BY b.key, b.summary, b.status, b.category, b.release, b.priority, b.sprints;

SELECT bug, left(summary, 42) AS summary, customers, complaints, asked, rated, oldest_days, complaint_days,
       status, release, in_sprint
FROM bug_pain
ORDER BY customers DESC, complaint_days DESC, bug
LIMIT 8;

-- Rated two levels or more below what customers ask for, and not yet fixed.
SELECT bug, left(summary, 42) AS summary, customers, asked, rated, oldest_days, release
FROM bug_pain
WHERE levels_below >= 2 AND category <> 'done'
ORDER BY customers DESC, bug;
