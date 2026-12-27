# Releasing

The first release reads, writes and keeps copies. A release is a tag `vYYYY.MM.DD` on `main`; the date is chosen then.

## Once, before the first release

- [ ] The repository `DataZooDE/duckdb-jira` is public, with `main` pushed.
- [ ] Repository variables: `DEPLOY_S3_BUCKET` (the bucket behind get.erpl.io) and `DEPLOY_ROLE_ARN` (the AWS role the
      deploy assumes through OIDC). Both are those of the sibling extensions, whose workflows name the role. The role's
      trust policy must accept this repository: check it before the tag, a refusal shows only in the deploy job. No
      repository secret is needed.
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

Change it only when the thing it says is true: after "Check the published files", and again after the descriptor is
merged. `make test_readme` accepts the `INSTALL` blocks: they are marked as not run.

- [ ] "Install": replace the paragraph that begins "The extension is not in an extension repository yet" with the text
      below, and keep what follows it (the build) under its heading "Build it yourself".
- [ ] "Quick start": replace the first sentence (it begins "The extension is not in an extension repository
      yet, so first build it") with the `INSTALL` block that applies, followed by "The `LOAD` line below is for your own
      build; after `INSTALL` write `LOAD jira;`." Keep the block with the `LOAD` of the build: the tests run it. Say that
      `-unsigned` is needed for get.erpl.io or a build only.
- [ ] "What it does not do yet": remove "No ready-made download".
- [ ] `plugins/jira/skills/jira-connect/SKILL.md`, step 1, says that the extension is built from source: name the
      installed extension there too.
- [ ] The guides in `docs/` say "You need a build of the extension" above their first block: name the installed extension
      there too.
- [ ] Badges: add the community extension and release badges once their targets exist.

Until the community pull request is merged, leave out the first block and its sentence.

````markdown
The extension is in DuckDB's community repository, for DuckDB 2.0.1 and 1.5.6:

<!-- not run: installs from a repository -->
```sql
INSTALL jira FROM community;
LOAD jira;
```

A release is there first at get.erpl.io, for Linux (x86-64 and ARM), macOS on ARM and Windows on x86-64. These files are
not signed, so start DuckDB with `duckdb -unsigned`, which turns off the signature check for every extension that the
process loads:

<!-- not run: installs from a repository -->
```sql
INSTALL jira FROM 'https://get.erpl.io';
LOAD jira;
```

### Build it yourself

It needs a C++ toolchain, CMake, Ninja and [vcpkg](https://github.com/microsoft/vcpkg) for OpenSSL and zlib. The build is
for DuckDB 2.0.1; the code is also tested with DuckDB 1.5.6 (`scripts/test_on_1.5.6.sh`).
````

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
