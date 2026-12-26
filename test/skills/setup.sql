LOAD 'build/release/extension/jira/jira.duckdb_extension';
CREATE SECRET acme (TYPE jira, SITE 'acme.atlassian.net', EMAIL 'you@example.com', API_TOKEN getenv('JIRA_TOKEN'));
ATTACH 'acme.atlassian.net' AS j (TYPE jira, PROJECTS ['DEV', 'SUP']);
ATTACH 'acme.atlassian.net' AS jw (TYPE jira, READ_ONLY false, PROJECTS ['DEV', 'SUP']);
