#include "jira_write_api.hpp"

#include <stdexcept>

namespace duckdb {
namespace jira {

namespace {

//! Until its package is built (docs/design/writes.md, 5): nothing calls it yet.
[[noreturn]] void NotBuilt() {
	throw std::logic_error("jira: not built yet: package 5");
}

} // namespace

std::unique_ptr<WriteApi> CloudWriteApi(const Origin &) {
	NotBuilt();
}

} // namespace jira
} // namespace duckdb
