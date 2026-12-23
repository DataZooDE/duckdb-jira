#include "jira_request_rules.hpp"

#include <stdexcept>

namespace duckdb {
namespace jira {

std::string PathMistake(const std::string &) {
	throw std::logic_error("jira: not implemented yet (package 1F)");
}

bool MaySend(Access, const std::string &, const std::string &) {
	throw std::logic_error("jira: not implemented yet (package 1F)");
}

} // namespace jira
} // namespace duckdb
