#include "jira_transitions.hpp"

#include <stdexcept>

namespace duckdb {
namespace jira {

namespace {

//! Until its package is built (docs/design/writes.md, 5): nothing calls it yet.
[[noreturn]] void NotBuilt() {
	throw std::logic_error("jira: not built yet: package 4");
}

} // namespace

bool ReadWaysOfIssues(const std::string &, std::map<std::string, std::vector<TransitionWay>> &, std::string &) {
	NotBuilt();
}

bool ReadWays(const std::string &, std::vector<TransitionWay> &, std::string &) {
	NotBuilt();
}

Choice ChooseWay(const std::vector<TransitionWay> &, const Wish &) {
	NotBuilt();
}

SplitFields Split(const std::vector<SentField> &, const TransitionWay *) {
	NotBuilt();
}

} // namespace jira
} // namespace duckdb
