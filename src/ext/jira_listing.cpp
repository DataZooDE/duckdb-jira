#include "jira_listing.hpp"

namespace duckdb {
namespace jira {

static constexpr const char *NOT_YET = "jira: not implemented yet (package 1E)";

struct IssueListing::State {};

IssueListing::IssueListing(shared_ptr<Site>, SearchRequest, ProjectScope, BlockRule, MakeRange) {
	throw NotImplementedException(NOT_YET);
}

IssueListing::~IssueListing() = default;

Request IssueListing::Next() {
	throw NotImplementedException(NOT_YET);
}

PageStep IssueListing::Accept(Response &, std::vector<std::unique_ptr<PageSource>> &) {
	throw NotImplementedException(NOT_YET);
}

PageStep IssueListing::Failed(const Outcome &) {
	throw NotImplementedException(NOT_YET);
}

bool IssueListing::SawEmptyPage() const {
	throw NotImplementedException(NOT_YET);
}

} // namespace jira
} // namespace duckdb
