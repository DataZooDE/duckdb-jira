// The issues that the scans of one query asked for by their ids and that did not come: neither the issue, nor an error
// that names it. A scan of comments shows no row for them, as for an issue without comments; jira_sync must know the
// difference. Only a connection that listens has a report: a user's scan does not even count.
#pragma once

#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "datazoo/http_duckdb/paged_scan.hpp"
#include "duckdb.hpp"
#include "duckdb/main/client_context_state.hpp"

namespace duckdb {
namespace jira {

struct UnreadReport {
	//! False: `ids` can lack some, so nothing follows from an id that is not in it. It is true only if the query
	//! succeeded, and each of its scans (at least one) asked by id, to its end, and handed out every row. Not after an
	//! error or an interrupt, nor after a LIMIT that stopped the scan; nor for a scan by key, for one that a search alone answers (count(*), a small
	//! LIMIT), and for a changelog of issues that a search listed.
	bool complete = false;
	//! How many issues the scans asked for. Fewer than the query names: a filter was not sent, or an id is none.
	size_t asked = 0;
	//! Not in the answer, or moved out of PROJECTS. Some rows of such an issue can have come, if it went while its
	//! comments were read. An issue that Jira names in issueErrors is never here: it is asked for again, and if it
	//! does not come at last, the query fails.
	//! Of `changelog`: missing in issue/bulkfetch. That changelog/bulkfetch left out an issue cannot be seen (J-79):
	//! it looks like one without changes.
	std::set<std::string> ids;
};

//! What one scan adds to the report of its query. Any thread.
class UnreadScan {
public:
	void Unread(const std::vector<std::string> &ids);
	//! The scan will read so many blocks (more), which ask for so many issues.
	void Expect(size_t blocks, size_t issues);
	//! All blocks are known. A scan that never says so is not complete.
	void ExpectNoMore();
	//! Something can be missing without a trace.
	void CannotTell();
	//! One of the blocks expected, which counts as read when its last row was handed out.
	static std::unique_ptr<datazoo::http::PageSource> Follow(shared_ptr<UnreadScan> scan,
	                                                         std::unique_ptr<datazoo::http::PageSource> block);

	void AddTo(UnreadReport &report);

private:
	class Followed;

	std::mutex lock;
	std::set<std::string> ids;
	size_t blocks = 0, issues = 0; //!< blocks: still to be read
	bool all_known = false, cannot_tell = false;
};

//! Of one connection.
class UnreadIssues : public ClientContextState {
public:
	//! From the next query on. For connections of our own (jira_internal.hpp), never for a user's.
	static shared_ptr<UnreadIssues> Listen(ClientContext &context);
	//! For a scan that starts; null if nobody listens.
	static shared_ptr<UnreadScan> Begin(ClientContext &context);

	//! The report of the last query, which must be over. Once: then it is empty and not complete until the next one.
	UnreadReport Take();

	using ClientContextState::QueryEnd;
	void QueryBegin(ClientContext &context) override;
	void QueryEnd(ClientContext &context, optional_ptr<ErrorData> error) override;

private:
	struct Query {
		std::vector<shared_ptr<UnreadScan>> scans;
		bool succeeded = false;
	};
	std::mutex lock;
	std::unique_ptr<Query> query; //!< null: none was heard from its beginning
};

} // namespace jira
} // namespace duckdb
