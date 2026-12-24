-- Which complaints wait for which bug, and in which release does it come?

CREATE OR REPLACE TABLE complaints AS
SELECT key, coalesce(customer, '(no customer)') AS customer, summary, priority, status, category, assignee,
       created, resolved, date_diff('day', created, getvariable('as_of')) AS days_open
FROM issues WHERE project = getvariable('support_project');

-- A bug's release is the first of its fix versions.
CREATE OR REPLACE TABLE bugs AS
SELECT i.key, i.summary, i.priority, i.status, i.category, i.resolution, i.resolved, i.sprints,
       i.category = 'done' AND NOT coalesce(list_contains(getvariable('not_fixed'), i.resolution), false) AS fixed,
       v.name AS release, v.release_date, v.released
FROM issues i
LEFT JOIN LATERAL (SELECT name, release_date, released FROM versions
                   WHERE list_contains(i.fix_versions, name)
                   ORDER BY release_date NULLS LAST, name LIMIT 1) v ON true
WHERE i.project = getvariable('dev_project') AND list_contains(getvariable('bug_types'), i.type);

-- One row per complaint and bug. The direction of a link does not matter here, the projects say which end is
-- which; several links between the same two issues count once. A complaint without a bug of its own that
-- duplicates another one waits for that one's bugs: there the direction does matter.
CREATE OR REPLACE TABLE waits AS
WITH direct AS (
    SELECT DISTINCT c.key AS complaint, b.key AS bug
    FROM links l
    JOIN complaints c ON c.key IN (l.source, l.target)
    JOIN bugs b ON b.key IN (l.source, l.target)
    WHERE list_contains(getvariable('link_types'), l.type)
)
SELECT complaint, bug, NULL::VARCHAR AS via FROM direct
UNION ALL
SELECT DISTINCT l.source, d.bug, l.target
FROM links l
JOIN direct d ON d.complaint = l.target
JOIN complaints c ON c.key = l.source
WHERE l.type = getvariable('duplicate_type') AND l.source NOT IN (SELECT complaint FROM direct);

-- Open complaints by the release that brings their fix. A release is late if its date has passed.
SELECT coalesce(b.release, '(no fix version)') AS release, b.release_date,
       CASE WHEN b.release IS NULL THEN 'not planned' WHEN b.released THEN 'released'
            WHEN b.release_date < getvariable('as_of')::DATE THEN 'late' ELSE 'planned' END AS state,
       count(DISTINCT b.key) AS bugs, count(DISTINCT c.key) AS open_complaints,
       count(DISTINCT c.customer) AS customers
FROM waits w
JOIN complaints c ON c.key = w.complaint AND c.category <> 'done'
JOIN bugs b ON b.key = w.bug
GROUP BY ALL
ORDER BY b.release_date NULLS LAST, release;

-- Open complaints without a bug. Some are linked to something else in development, such as a wish to a story;
-- of the others development does not know.
CREATE OR REPLACE TABLE no_bug AS
SELECT c.key AS complaint, c.customer, c.priority, c.days_open, c.summary,
       string_agg(DISTINCT d.key || ' (' || d.type || ')', ', ') AS linked_to
FROM complaints c
LEFT JOIN links l ON c.key IN (l.source, l.target)
LEFT JOIN issues d ON d.key IN (l.source, l.target) AND d.project = getvariable('dev_project')
WHERE c.category <> 'done' AND c.key NOT IN (SELECT complaint FROM waits)
GROUP BY ALL;

SELECT complaint, customer, priority, days_open, linked_to, left(summary, 46) AS summary
FROM no_bug
ORDER BY list_position(getvariable('priorities'), priority), days_open DESC, complaint;

-- Tell the customer: every bug the complaint waits for is closed, and the complaint is still open.
CREATE OR REPLACE TABLE to_tell AS
SELECT c.key AS complaint, c.customer, c.assignee,
       string_agg(b.key, ', ' ORDER BY b.key) AS bugs,
       date_diff('day', max(b.resolved), getvariable('as_of')) AS days_since_closed,
       CASE WHEN bool_or(NOT b.fixed) THEN 'closed without a fix'
            WHEN bool_and(coalesce(b.released, false)) THEN 'fixed, released in ' || max(b.release)
            WHEN bool_and(b.release IS NOT NULL) THEN 'fixed, comes with ' || max(b.release) FILTER (NOT b.released)
            ELSE 'fixed, no release named' END AS news
FROM waits w
JOIN complaints c ON c.key = w.complaint AND c.category <> 'done'
JOIN bugs b ON b.key = w.bug
GROUP BY ALL
HAVING bool_and(b.category = 'done');

SELECT news, count(*) AS complaints, count(DISTINCT customer) AS customers, max(days_since_closed) AS longest_days
FROM to_tell GROUP BY ALL ORDER BY complaints DESC, news;

-- The longest waiting first, with the days since anybody last wrote on the complaint.
SELECT t.complaint, t.customer, t.bugs, t.days_since_closed,
       date_diff('day', max(m.created), getvariable('as_of')) AS days_silent, t.news
FROM to_tell t LEFT JOIN comments m ON m.issue_key = t.complaint
GROUP BY ALL
ORDER BY days_since_closed DESC, complaint
LIMIT 8;
