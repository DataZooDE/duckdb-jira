#include "jira_verify.hpp"

#include <stdexcept>

namespace duckdb {
namespace jira {

namespace {

//! Until its package is built (docs/design/writes.md, 5): nothing calls it yet.
[[noreturn]] void NotBuilt() {
	throw std::logic_error("jira: not built yet: package 2");
}

} // namespace

Comparison CompareStored(const std::vector<SentField> &, const std::string &) {
	NotBuilt();
}

} // namespace jira
} // namespace duckdb
