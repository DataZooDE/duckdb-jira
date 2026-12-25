// The issues that scans asked for by their ids and that did not come: neither the issue, nor an error that names it. A
// scan of comments shows no row for them, as for an issue without comments; jira_sync must know the difference.
#pragma once

#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/main/client_context_state.hpp"

namespace duckdb {
namespace jira {

//! One per connection. Any thread.
class UnreadIssues : public ClientContextState {
public:
	static shared_ptr<UnreadIssues> Of(ClientContext &context);

	//! Gone, or moved out of PROJECTS since they were listed.
	void Add(const std::vector<std::string> &ids);
	//! All since the last call.
	std::set<std::string> Take();

private:
	std::mutex lock;
	std::set<std::string> ids;
};

} // namespace jira
} // namespace duckdb
