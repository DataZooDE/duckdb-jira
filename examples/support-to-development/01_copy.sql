-- Copy what the questions need into the local database file. Later steps do not contact Jira.

-- One row per issue of both projects. The customer field is picked by name, see settings.sql.
CREATE OR REPLACE TABLE issues AS
SELECT key, project.key AS project, issue_type.name AS type, summary,
       status.name AS status, status.category AS category, priority.name AS priority, resolution.name AS resolution,
       assignee.name AS assignee, created, updated, resolved,
       fix_versions.name AS fix_versions, sprint.name AS sprints, issue_links,
       COLUMNS(lambda c: c = getvariable('customer_field')) AS customer
FROM j.issues;

-- A link appears on both of its issues, each time with the other end only: "outwardIssue" on the source
-- (it blocks the other), "inwardIssue" on the target (it is blocked by the other). One row per link id,
-- turned so that it always reads: source <type> target.
CREATE OR REPLACE TABLE links AS
WITH ends AS (SELECT key, unnest(issue_links::JSON[]) AS l FROM issues)
SELECT DISTINCT l->>'id' AS link_id, l->>'$.type.name' AS type,
       coalesce(l->>'$.inwardIssue.key', key) AS source,
       coalesce(l->>'$.outwardIssue.key', key) AS target
FROM ends;

CREATE OR REPLACE TABLE comments AS
SELECT issue_key, author.name AS author, created, body
FROM j.comments
WHERE project_key = getvariable('support_project');

-- When a status changed or a link was added, in both projects.
CREATE OR REPLACE TABLE changes AS
SELECT issue_key, created, field, from_id, to_id, to_text
FROM j.changelog
WHERE project_key IN (getvariable('support_project'), getvariable('dev_project'))
  AND field IN ('status', 'Link');

-- The category of every status, also of those that no issue has today. There is no table for statuses,
-- so this asks Jira's API directly.
CREATE OR REPLACE TABLE statuses AS
SELECT s->>'id' AS id, s->>'name' AS name, s->>'$.statusCategory.key' AS category
FROM (SELECT unnest(body::JSON::JSON[]) AS s FROM jira_request('j', 'GET', '/rest/api/3/status'));

CREATE OR REPLACE TABLE versions AS
SELECT name, released, start_date, release_date FROM j.versions
WHERE project_key = getvariable('dev_project') AND NOT archived;

CREATE OR REPLACE TABLE sprints AS
SELECT name, state, start_date, end_date FROM j.sprints;

SELECT project, count(*) AS issues, count(*) FILTER (category <> 'done') AS open
FROM issues GROUP BY ALL ORDER BY project;

SELECT (SELECT count(*) FROM links) AS links,
       (SELECT sum(len(issue_links::JSON[])) FROM issues) AS link_entries_on_issues,
       (SELECT count(*) FROM comments) AS comments, (SELECT count(*) FROM changes) AS changes,
       (SELECT count(*) FROM versions) AS releases, (SELECT count(*) FROM sprints) AS sprints;
