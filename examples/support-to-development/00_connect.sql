-- Log in and attach the two projects. The extension only reads; nothing here or later writes to Jira.
CREATE SECRET jira_example (TYPE jira, SITE getenv('JIRA_SITE'), EMAIL getenv('JIRA_EMAIL'),
                            API_TOKEN getenv('JIRA_TOKEN'));

ATTACH '' AS j (TYPE jira, SECRET jira_example,
                PROJECTS [getvariable('support_project'), getvariable('dev_project')]);
