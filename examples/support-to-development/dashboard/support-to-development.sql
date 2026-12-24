-- @title Which complaints wait for which bug?
-- @nav Support to development
-- @description Customer complaints in Jira, the bugs they wait for and the releases that bring the fixes.
-- @owner Support and development
-- @tags jira, support, releases
--
-- Reader: the support lead and the development lead in their weekly meeting. Data: the Parquet files that
-- 07_dashboard_data.sql writes from a run of examples/support-to-development. The committed ones are from the mock's
-- invented data.

SELECT 'Which complaints wait for which bug?'::DASHBOARD_TITLE;
SELECT 'light'::THEME;
SELECT 'en-GB'::LOCALE;

CREATE OR REPLACE TEMP TABLE run AS SELECT * FROM read_parquet(getvariable('anofox_data') || '/run.parquet');
CREATE OR REPLACE TEMP TABLE waiting AS SELECT * FROM read_parquet(getvariable('anofox_data') || '/waiting.parquet');
CREATE OR REPLACE TEMP TABLE bugs AS SELECT * FROM read_parquet(getvariable('anofox_data') || '/bugs.parquet');
CREATE OR REPLACE TEMP TABLE open_complaints AS SELECT * FROM read_parquet(getvariable('anofox_data') || '/open.parquet');
CREATE OR REPLACE TEMP TABLE journey AS SELECT * FROM read_parquet(getvariable('anofox_data') || '/journey.parquet');

SELECT as_of::ASOF FROM run;

-- ───────────────────────────────────────────── Waiting
SELECT 'Waiting'::TAB;

SELECT 'Open complaints'::GROUP;
SELECT count(*)::METRIC, 'Open'::LABEL FROM open_complaints;
SELECT count(DISTINCT complaint)::METRIC, 'Linked to a bug'::LABEL FROM waiting;
SELECT count(*) FILTER (stage LIKE '0%')::METRIC, 'Without a bug'::LABEL FROM open_complaints;
SELECT count(*) FILTER (stage LIKE '3%' OR stage LIKE '4%')::METRIC, 'Bug closed: tell the customer'::LABEL,
       'Every bug the complaint waits for is closed, and the complaint is still open.'::INFO
FROM open_complaints;
SELECT 1::ENDGROUP;

SELECT 12::COL; SELECT 320::HEIGHT;
SELECT release || ' (' || state || ')'::XAXIS,
       CASE WHEN bug_closed THEN 'bug closed' ELSE 'bug still open' END::CATEGORY,
       count(DISTINCT complaint)::BARCHART_STACKED,
       'bug closed:#2a7f62; bug still open:#c2410c'::COLORS, 'bottom'::LEGEND, ''::DATALABELS,
       'Most open complaints wait for release ' || (SELECT release FROM waiting GROUP BY release
           ORDER BY count(DISTINCT complaint) DESC, release LIMIT 1)::TITLE,
       'Open complaints by the release that brings the fix'::SUBTITLE
FROM waiting GROUP BY release, state, bug_closed, release_date
ORDER BY release_date NULLS LAST, release, bug_closed DESC;

SELECT 12::COL;
SELECT o.complaint AS "Complaint" ::TABLE, o.customer AS "Customer", o.priority AS "Priority",
       string_agg(DISTINCT w.bug || ' (' || w.release || ', ' || w.state || ')', ', ') AS "Bug (release)",
       o.days_open AS "Days open", o.assignee AS "Who",
       'Tell these customers: the bug is closed'::TITLE, 'The ten oldest complaints'::SUBTITLE
FROM open_complaints o JOIN waiting w ON w.complaint = o.complaint
WHERE o.stage LIKE '3%' OR o.stage LIKE '4%'
GROUP BY ALL ORDER BY "Days open" DESC, "Complaint" LIMIT 10;

-- ───────────────────────────────────────────── Bugs
SELECT 'Bugs'::TAB;

SELECT 12::COL; SELECT 340::HEIGHT;
SELECT bug || ' ' || CASE WHEN length(summary) > 34 THEN rtrim(left(summary, 34)) || '…' ELSE summary END::XAXIS, customers::BARCHART, ''::DATALABELS, 1::FLIP,
       CASE WHEN levels_below >= 2 THEN 'rated two levels or more below the complaints' ELSE 'other' END::CATEGORY,
       'rated two levels or more below the complaints:#c2410c; other:#9ca3af'::COLORS, 'bottom'::LEGEND,
       (SELECT bug FROM bugs ORDER BY customers DESC, complaint_days DESC, bug LIMIT 1) || ' keeps the most customers waiting'::TITLE,
       'Customers with an open complaint, per bug (the eight worst)'::SUBTITLE
FROM bugs ORDER BY customers DESC, complaint_days DESC, bug LIMIT 8;

SELECT 12::COL;
SELECT bug AS "Bug" ::TABLE, summary AS "Summary", customers AS "Customers", asked AS "Support asks",
       rated AS "Development rates", status AS "Status", release AS "Release", oldest_days AS "Oldest, days",
       'Support''s priority against development''s'::TITLE, 'The ten bugs with the most customers'::SUBTITLE
FROM bugs ORDER BY customers DESC, complaint_days DESC, bug LIMIT 10;

-- ───────────────────────────────────────────── Late release
SELECT 'Late release'::TAB;

SELECT release::BUTTONS, 'What if this release is late?'::LABEL
FROM (SELECT DISTINCT release, release_date FROM waiting WHERE state IN ('late', 'planned'))
ORDER BY release_date, release;

SELECT 'Affected'::GROUP;
SELECT count(DISTINCT customer)::METRIC, 'Customers'::LABEL FROM waiting WHERE release = getvariable('release');
SELECT count(DISTINCT complaint)::METRIC, 'Open complaints'::LABEL FROM waiting WHERE release = getvariable('release');
SELECT count(DISTINCT complaint) FILTER (bug_closed)::METRIC, 'Fixed in code already'::LABEL,
       'A patch release could bring these fixes now.'::INFO
FROM waiting WHERE release = getvariable('release');
SELECT 1::ENDGROUP;

SELECT 12::COL; SELECT 300::HEIGHT;
SELECT bug || ' ' || CASE WHEN length(bug_summary) > 34 THEN rtrim(left(bug_summary, 34)) || '…' ELSE bug_summary END::XAXIS, count(DISTINCT complaint)::BARCHART, ''::DATALABELS, 1::FLIP,
       CASE WHEN bug_closed THEN 'bug closed' ELSE 'bug still open' END::CATEGORY,
       'bug closed:#2a7f62; bug still open:#c2410c'::COLORS, 'bottom'::LEGEND,
       'Release ' || getvariable('release') || ': what it holds back'::TITLE,
       'Open complaints per bug of the release'::SUBTITLE
FROM waiting WHERE release = getvariable('release')
GROUP BY bug, bug_summary, bug_closed
ORDER BY count(DISTINCT complaint) DESC, bug;

SELECT 12::COL;
SELECT customer AS "Customer" ::TABLE, count(DISTINCT complaint) AS "Complaints",
       arg_min(priority, list_position(['Highest', 'High', 'Medium', 'Low', 'Lowest'], priority)) AS "Highest priority",
       max(days_open) AS "Oldest, days", string_agg(DISTINCT bug, ', ' ORDER BY bug) AS "Bugs",
       'Whom to call first'::TITLE, 'The ten customers with the highest priority'::SUBTITLE
FROM waiting WHERE release = getvariable('release')
GROUP BY customer
ORDER BY min(list_position(['Highest', 'High', 'Medium', 'Low', 'Lowest'], priority)), max(days_open) DESC, customer
LIMIT 10;

-- ───────────────────────────────────────────── Time
SELECT 'Time'::TAB;

SELECT 6::COL; SELECT 340::HEIGHT;
-- the stages are in their order in time, not by size
-- @lint_allow design/unsorted-bars
WITH done AS (
    SELECT unnest([{'no': 1, 'stage': 'link to bug', 'days': link_days},
                   {'no': 2, 'stage': 'wait for development', 'days': queue_days},
                   {'no': 3, 'stage': 'development', 'days': work_days},
                   {'no': 4, 'stage': 'wait for release', 'days': release_days},
                   {'no': 5, 'stage': 'tell customer', 'days': tell_days}], recursive := true)
    FROM journey
    WHERE told AND link_days IS NOT NULL AND queue_days IS NOT NULL AND work_days IS NOT NULL
)
SELECT stage::XAXIS, round(median(days), 1)::BARCHART, ''::DATALABELS, 1::FLIP,
       'Closed complaints: where the days went'::TITLE,
       'Median days per stage, ' || (SELECT count(*) FROM journey WHERE told AND link_days IS NOT NULL
           AND queue_days IS NOT NULL AND work_days IS NOT NULL) || ' complaints'::SUBTITLE
FROM done GROUP BY no, stage ORDER BY no;

SELECT 6::COL; SELECT 340::HEIGHT;
-- @lint_allow design/unsorted-bars
SELECT CASE left(stage, 1) WHEN '0' THEN 'no bug linked' WHEN '1' THEN 'wait for development'
            WHEN '2' THEN 'development' WHEN '3' THEN 'wait for release' ELSE 'tell customer' END::XAXIS,
       count(*)::BARCHART, ''::DATALABELS, 1::FLIP,
       'Open complaints: where they stand now'::TITLE, 'Number of complaints per stage'::SUBTITLE
FROM open_complaints GROUP BY stage ORDER BY stage;

SELECT 12::COL;
SELECT CASE left(stage, 1) WHEN '0' THEN 'no bug linked' WHEN '1' THEN 'wait for development'
            WHEN '2' THEN 'development' WHEN '3' THEN 'wait for release' ELSE 'tell customer' END AS "Stage" ::TABLE,
       count(*) AS "Open complaints", round(median(days_in_stage), 1) AS "Median days in this stage",
       max(days_in_stage) AS "Longest",
       'How long they have been there'::TITLE
FROM open_complaints GROUP BY open_complaints.stage ORDER BY open_complaints.stage;
