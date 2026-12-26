PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

EXT_NAME=jira
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

# DuckDB 2.0 stamps a commit hash unless DUCKDB_VERSION names the release, and no stock DuckDB then loads the artifact
# (pitfall inherited from duckdb-sharepoint). Take it from the submodule's exact tag.
ifeq ($(strip $(DUCKDB_VERSION)),)
DUCKDB_VERSION := $(shell git -C $(PROJ_DIR)duckdb describe --tags --exact-match HEAD 2>/dev/null)
export DUCKDB_VERSION
endif

# One compilation per 3 GB of memory: GitHub's small runners were killed half-way with one per core and two more.
ifeq ($(shell uname -s),Linux)
export CMAKE_BUILD_PARALLEL_LEVEL ?= $(shell python3 $(PROJ_DIR)scripts/build_jobs.py 2>/dev/null || echo 2)
endif

# The test runs of this repository send no telemetry.
ifneq ($(filter test%,$(MAKECMDGOALS))$(filter %_test %_stories smoke_loadable,$(MAKECMDGOALS)),)
export DATAZOO_DISABLE_TELEMETRY := 1
endif

include extension-ci-tools/makefiles/duckdb_extension.Makefile

# `make test` must run every offline layer, not just the SQL suite; `make test_duckdb` is the part that needs the DuckDB
# build (CI runs the rest in a job without one). Both build first (on 1.5 the ci-tools put their SQL suite before our
# prerequisites). `make test_release` alone must not build: the distribution pipeline runs it outside
# the build container.
ifneq ($(filter test test_duckdb,$(MAKECMDGOALS)),)
test_release test_release_internal: release
endif
# The ci-tools' default is every file under test/. Set after the include: those of DuckDB 1.5 assign it with `=`, and know
# no T.
TESTS_BASE_DIRECTORY = test/sql/mock/

.PHONY: test test_duckdb
test: release check_scripts unit_test test_duckdb mock_test mock_contract
test_duckdb: release test_release decode_test site_test test_mock test_stories test_readme test_skills test_examples \
  smoke_loadable test_e2e test_ducklake test_login_terminal

# Catch2: pure logic, no DuckDB build, no network (test/cpp/CMakeLists.txt).
# At most 6 compile jobs: other builds share the machine.
JOBS ?= 6
# Where find_package looks for Catch2 3, e.g. a vcpkg_installed/<triplet> directory.
CMAKE_PREFIX_PATH ?= $(firstword $(wildcard ../vcpkg/packages/catch2_x64-linux vcpkg_installed/x64-linux \
	build/release/vcpkg_installed/x64-linux))
UNIT_CONFIGURE = cmake -S test/cpp -G Ninja -DCMAKE_PREFIX_PATH=$(abspath $(CMAKE_PREFIX_PATH))

.PHONY: unit_test sanitize fuzz mock_test check_scripts
unit_test:
	$(UNIT_CONFIGURE) -B build/unit
	cmake --build build/unit -j $(JOBS)
	build/unit/jira_unit_tests

# The decoding into DuckDB vectors, linked with the libduckdb of the release build.
.PHONY: decode_test
decode_test: release
	cmake -S test/cpp/decode -G Ninja -B build/decode -DCMAKE_PREFIX_PATH=$(abspath $(CMAKE_PREFIX_PATH))
	cmake --build build/decode -j $(JOBS)
	build/decode/jira_decode_tests

# What a Site promises, in a real DuckDB and against the mock: threads, lifetime, changed secrets, interrupts.
.PHONY: site_test site_sanitize
SITE_TEST = JOBS=$(JOBS) test/duckdb/run.sh
site_test: release
	$(SITE_TEST) build/site -DCMAKE_PREFIX_PATH=$(abspath $(CMAKE_PREFIX_PATH))

site_sanitize: release
	$(SITE_TEST) build/site-sanitize -DCMAKE_PREFIX_PATH=$(abspath $(CMAKE_PREFIX_PATH)) -DSANITIZE=address,undefined

# DuckDB, the extension and all tests that use DuckDB, with a sanitizer: builds of their own (build/asan, build/tsan).
SANITIZED_BUILD = cmake $(GENERATOR) $(BUILD_FLAGS) $(EXT_RELEASE_FLAGS) $(VCPKG_MANIFEST_FLAGS) -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_FLAGS="-g1" -S $(DUCKDB_SRCDIR)
SANITIZED_TESTS = JOBS=$(JOBS) scripts/run_sanitized_tests.sh
.PHONY: asan asan_build tsan tsan_build
asan_build:
	mkdir -p build/asan
	$(SANITIZED_BUILD) -B build/asan -DFORCE_ASSERT=1 -DDISABLE_VPTR_SANITIZER=1
	cmake --build build/asan --config Release
asan: asan_build
	$(SANITIZED_TESTS) address,undefined build/asan -DCMAKE_PREFIX_PATH=$(abspath $(CMAKE_PREFIX_PATH))
tsan_build:
	mkdir -p build/tsan
	$(SANITIZED_BUILD) -B build/tsan -DENABLE_THREAD_SANITIZER=1 -DENABLE_SANITIZER=0 -DENABLE_UBSAN=0
	cmake --build build/tsan --config Release
tsan: tsan_build
	$(SANITIZED_TESTS) thread build/tsan -DCMAKE_PREFIX_PATH=$(abspath $(CMAKE_PREFIX_PATH))

sanitize:
	$(UNIT_CONFIGURE) -B build/sanitize -DJIRA_SANITIZE=ON
	cmake --build build/sanitize -j $(JOBS)
	ASAN_OPTIONS=detect_leaks=1:detect_stack_use_after_return=1 UBSAN_OPTIONS=print_stacktrace=1 build/sanitize/jira_unit_tests

# Random inputs with a new seed and more rounds; the seed of a failure is printed.
fuzz:
	$(UNIT_CONFIGURE) -B build/sanitize -DJIRA_SANITIZE=ON
	cmake --build build/sanitize -j $(JOBS)
	JIRA_FUZZ_SEED=random JIRA_FUZZ_ROUNDS=20 build/sanitize/jira_unit_tests "[property]"

mock_test:
	cd mock && uv run --locked pytest -q -n 4

check_scripts:
	scripts/test_no_credentials.sh
	scripts/check_no_credentials.sh
	scripts/check_duckdb_pin.sh
	python3 scripts/test_description.py

# SQL tests against a mock instance started on a free loopback port; a skipped test is a failure.
.PHONY: test_mock
test_mock: release
	scripts/run_mock_sql_tests.sh

# The end users' stories of the present slice, in DuckDB's test runner and in a stock CLI: against the mock, and against the
# real site of .env, through the guard. The latter creates issues in the test project and removes them.
.PHONY: test_stories cloud_stories
test_stories: release
	scripts/run_story_tests.sh
	INDEX_LAG=60 ONLY_LINKED=1 scripts/run_story_tests.sh
cloud_stories: release
	cd mock && uv run --locked python contract/proxy.py -- ../scripts/run_story_tests.sh --any-site

# The examples of the README and the guides in a stock CLI against the mock, with their shown results (and the runner's own tests).
.PHONY: test_readme
test_readme: release
	scripts/run_readme_tests.sh

# The Claude Code plugin (plugins/jira): its names and rules against the build, its SQL in a stock CLI against the mock.
.PHONY: test_skills
test_skills: release
	scripts/run_skills_tests.sh

# examples/: every step against the mock, the results against the data set, the README's blocks against the run.
.PHONY: test_examples
test_examples: release
	scripts/run_example_tests.sh

# What SQL tests cannot express, through a stock CLI (mock/e2e): a signal and a closed sandbox.
.PHONY: test_e2e
test_e2e: release
	CLI="$$(scripts/stock_duckdb.sh "$$(git -C duckdb describe --tags --exact-match HEAD)")" && \
	  cd mock && CLI="$$CLI" EXT="$(PROJ_DIR)build/release/extension/jira/jira.duckdb_extension" uv run --locked pytest e2e -q

# What jira_login shows at a terminal: the CLI runs in a pseudo-terminal, against the mock.
.PHONY: test_login_terminal
test_login_terminal: release
	CLI="$$(scripts/stock_duckdb.sh "$$(git -C duckdb describe --tags --exact-match HEAD)")" && \
	  CLI="$$CLI" EXT="$(PROJ_DIR)build/release/extension/jira/jira.duckdb_extension" \
	  scripts/with_mock.sh python3 scripts/test_login_terminal.py

# jira_sync into a DuckLake, with the loadable extension in a stock CLI.
.PHONY: test_ducklake
test_ducklake: release
	scripts/stock_ducklake.sh

# The shipped artifact in a stock DuckDB CLI of the same version.
.PHONY: smoke_loadable
smoke_loadable: release
	scripts/smoke_loadable.sh

# The API assumptions (docs/assumptions.md) as executable tests: against the mock, and against the real site of .env.
.PHONY: mock_contract cloud_contract
mock_contract:
	cd mock && uv run --locked pytest contract -q -rs --target=mock
cloud_contract:
	cd mock && uv run --locked pytest contract -q -rs --target=cloud
