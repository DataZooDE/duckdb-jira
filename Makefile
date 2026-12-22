# At most 6 compile jobs: other builds share the machine.
JOBS ?= 6
# Where find_package looks for Catch2 3, e.g. a vcpkg_installed/<triplet> directory.
CMAKE_PREFIX_PATH ?= $(firstword $(wildcard ../vcpkg/packages/catch2_x64-linux vcpkg_installed/x64-linux))
CONFIGURE = cmake -S . -G Ninja -DCMAKE_PREFIX_PATH=$(abspath $(CMAKE_PREFIX_PATH))

.PHONY: test unit_test sanitize fuzz mock_test check_scripts format
test: check_scripts unit_test mock_test mock_contract

unit_test:
	$(CONFIGURE) -B build/unit
	cmake --build build/unit -j $(JOBS)
	build/unit/jira_unit_tests

sanitize:
	$(CONFIGURE) -B build/sanitize -DJIRA_SANITIZE=ON
	cmake --build build/sanitize -j $(JOBS)
	ASAN_OPTIONS=detect_leaks=1:detect_stack_use_after_return=1 UBSAN_OPTIONS=print_stacktrace=1 build/sanitize/jira_unit_tests

# Random inputs with a new seed and more rounds; the seed of a failure is printed.
fuzz:
	$(CONFIGURE) -B build/sanitize -DJIRA_SANITIZE=ON
	cmake --build build/sanitize -j $(JOBS)
	JIRA_FUZZ_SEED=random JIRA_FUZZ_ROUNDS=20 build/sanitize/jira_unit_tests "[property]"

mock_test:
	cd mock && uv run --locked pytest -q -n 4

check_scripts:
	scripts/test_no_credentials.sh
	scripts/check_no_credentials.sh

format:
	clang-format -i src/include/*.hpp src/pure/*.cpp test/cpp/*.[ch]pp

# The API assumptions (docs/assumptions.md) as executable tests: against the mock, and against the real site of .env.
.PHONY: mock_contract cloud_contract
mock_contract:
	cd mock && uv run --locked pytest contract -q -rs --target=mock
cloud_contract:
	cd mock && uv run --locked pytest contract -q -rs --target=cloud
