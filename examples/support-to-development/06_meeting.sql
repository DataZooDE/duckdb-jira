-- The list for the weekly meeting: what to do, about which issue, for how many customers.

CREATE OR REPLACE TABLE meeting AS
WITH bug_rows AS (
    -- each bug once, under the first action that fits
    SELECT CASE WHEN category = 'done' THEN '1 tell the customers'
                WHEN levels_below >= 2 THEN '2 raise the priority'
                WHEN bug IN (SELECT bug FROM affected) THEN '3 late release: patch or new date'
                WHEN release = '-' THEN '4 give it a release' END AS action,
           bug AS issue, summary, customers, complaints, oldest_days, release
    FROM bug_pain
), unlinked AS (
    SELECT '5 find the bug' AS action, complaint AS issue, summary, 1 AS customers, 1 AS complaints,
           days_open AS oldest_days, '-' AS release
    FROM no_bug
    WHERE days_open > 7 AND linked_to IS NULL
)
SELECT * FROM bug_rows WHERE action IS NOT NULL
UNION ALL
SELECT * FROM unlinked
ORDER BY action, customers DESC, oldest_days DESC, issue;

SELECT action, issue, left(summary, 46) AS summary, customers, complaints, oldest_days, release FROM meeting;

COPY meeting TO 'out/meeting.csv' (HEADER);
COPY meeting TO 'out/meeting.parquet';
