-- Copy what the questions need into the local database file. Later steps do not contact Jira.

-- One row per issue of both projects. The customer field is picked by name, see settings.sql.
CREATE OR REPLACE TABLE issues AS
SELECT key, project.key AS project, issue_type.name AS type, summary,
       status.name AS status, status.category AS category, priority.name AS priority, resolution.name AS resolution,
       assignee.name AS assignee, created, updated, resolved,
       fix_versions.name AS fix_versions, sprint.name AS sprints,
       COLUMNS(lambda c: c = getvariable('customer_field')) AS customer
FROM j.issues;

-- A link has a row for each of its issues: "outward" on the source (it blocks the other), "inward" on the target (it is
-- blocked by the other).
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

-- The category of every status, also of those that no issue has today.
CREATE OR REPLACE TABLE statuses AS
SELECT id, name, category FROM j.statuses;

CREATE OR REPLACE TABLE versions AS
SELECT name, released, start_date, release_date FROM j.versions
WHERE project_key = getvariable('dev_project') AND NOT archived;

CREATE OR REPLACE TABLE sprints AS
SELECT name, state, start_date, end_date FROM j.sprints;

SELECT project, count(*) AS issues, count(*) FILTER (category <> 'done') AS open
FROM issues GROUP BY ALL ORDER BY project;

SELECT (SELECT count(*) FROM links) AS links,
       (SELECT count(*) FROM link_ends) AS link_entries_on_issues,
       (SELECT count(*) FROM comments) AS comments, (SELECT count(*) FROM changes) AS changes,
       (SELECT count(*) FROM versions) AS releases, (SELECT count(*) FROM sprints) AS sprints;
