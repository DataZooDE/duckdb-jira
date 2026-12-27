# Releasing

The first release reads, writes and keeps copies. A release is a tag `vYYYY.MM.DD` on `main`; the date is chosen then.

## Once, before the first release

- [ ] The repository `DataZooDE/duckdb-jira` is public, with `main` pushed.
- [ ] Repository variables: `DEPLOY_S3_BUCKET` (the bucket behind get.erpl.io) and `DEPLOY_ROLE_ARN` (the AWS role the
      deploy assumes through OIDC), the same as in the sibling extensions. The role accepts every repository of the
      organisation. No repository secret is needed.
- [ ] Only maintainers can push tags `v*`: a tag publishes.

## The version

- [ ] Set `JIRA_VERSION` in `src/ext/jira_extension.cpp` (it is `jira_version()`, the metadata of the built file and the
      telemetry) and `extension.version` in `docs/community/description.yml`. `make check_scripts` fails if they differ.
- [ ] Give the Claude Code plugin the same version: `plugins/jira/.claude-plugin/plugin.json` and the frontmatter and text
      of `plugins/jira/skills/*/SKILL.md`. `make test_skills` fails if the manifest or a frontmatter differ.
- [ ] DuckDB versions are not set here: the build takes the tag of the `duckdb` submodule, the workflows name v2.0.1 and
      v1.5.6 (`scripts/check_duckdb_pin.sh`).

## Before the tag

- [ ] `make test` (DuckDB 2.0.1) and `scripts/test_on_1.5.6.sh` pass.
- [ ] `make asan`, `make tsan`, `make sanitize` and `make fuzz` pass. CI has no sanitizers.
- [ ] The stories and the contract pass on a real site: `make cloud_stories`, `make cloud_contract`.
- [ ] Both workflows are green on the commit. The distribution pipeline does not run on a push to `main`: start it by
      hand (workflow_dispatch) on `main`. It publishes nothing there, and it is the only run that builds on macOS and
      Windows.

## Tag

```bash
git tag v2026.MM.DD && git push origin v2026.MM.DD
```

The tag run stops before publishing if the tag does not name `JIRA_VERSION`. Each DuckDB line is published when all four
of its files have loaded in a stock CLI; one line can be published while the other fails.

## What is published where

For `linux_amd64`, `linux_arm64`, `osx_arm64` and `windows_amd64`, unsigned, gzipped:

| Path in the bucket | |
|---|---|
| `jira/<tag>/<duckdb version>/<platform>/jira.duckdb_extension.gz` | this release, kept |
| `<duckdb version>/<platform>/jira.duckdb_extension.gz` | what `INSTALL jira FROM 'https://get.erpl.io'` gets; the next release overwrites it |

Nothing for Intel macOS, MinGW, musl, Windows on ARM or WebAssembly. No GitHub release is created by the workflows.

## Check the published files

With a DuckDB CLI of each version (2.0.1 and 1.5.6), started with `-unsigned` and an empty home directory, on as many of
the four platforms as are at hand:

```sql
FORCE INSTALL jira FROM 'https://get.erpl.io';
LOAD jira;
SELECT version(), jira_version(), extension_version FROM duckdb_extensions() WHERE extension_name = 'jira';
FROM jira_ping('<your secret>');
```

Both versions must be the tag without its `v`. Then run the README's first queries against a real site.

## Community extensions

- [ ] Copy `docs/community/description.yml` to `extensions/jira/description.yml` in a fork of
      `duckdb/community-extensions`, put the full commit of the tag into `repo.ref` and `repo.variegata`, and open the
      pull request.
- [ ] Their build runs `make test_release` without the mock: the tests that need it are skipped there.
- [ ] After the merge, `INSTALL jira FROM community` works on both versions without `-unsigned`. Check it as above.

## The README

The pages install from get.erpl.io. In the tests `LOAD jira;` loads the build under test, and the `INSTALL` blocks are
marked as not run. After the community pull request is merged, and `INSTALL jira FROM community` works:

- [ ] README, "Quick start" and "Install": put this first, and keep get.erpl.io as the place where a release is first:

````markdown
<!-- not run: installs from a repository -->
```sql
INSTALL jira FROM community;
LOAD jira;
```
````

- [ ] Say that `-unsigned` is needed for get.erpl.io or a build only, and remove "No signed files" from "What it does not
      do yet".
- [ ] `plugins/jira/skills/jira-connect/SKILL.md`, step 1, and `jira-mirror/SKILL.md`: the same.
- [ ] Badges: the community extension.

## What stays unverified

Say so in the release notes; none of it has been tried on a real site.

- A second user with few rights: what such a user sees and which errors appear (`test/sql/stories/limited_user.test` runs
  against the mock only).
- Archived projects.
- Jira Data Center and Server: not supported.
- The service account logins (M-13); a consent that is taken back (M-14k); one consent for several sites.
- Attachments with a browser sign-in, and a project that hides the attachment field.

Of writing, in particular:

- A user who does not administer the project: what Jira does with the request not to send mails (J-128), and a delete
  that it refuses.
- Workflows with screens, required fields or several ways to a status (J-140 to J-142).
- Company-managed projects.
- Comments in service desk projects (J-129); the extension refuses them.
- Lost answers, and a 5xx to a write, and whether a 429 can follow a write that was made (J-144, J-145).

What else was not seen on a real site is marked **not checked** in [assumptions.md](assumptions.md).
