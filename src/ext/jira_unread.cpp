// jira_unread.hpp: package S9 of docs/design/sync.md.
#include "jira_unread.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/main/client_context.hpp"

namespace duckdb {
namespace jira {

namespace http = datazoo::http;

namespace {
constexpr const char *STATE = "jira_unread_issues";
} // namespace

//! Passes everything on.
class UnreadScan::Followed : public http::PageSource {
public:
	Followed(shared_ptr<UnreadScan> scan, std::unique_ptr<http::PageSource> block)
	    : scan(std::move(scan)), block(std::move(block)) {
	}

	http::Request Next() override {
		return block->Next();
	}
	http::PageStep Accept(http::Response &answer) override {
		const auto step = block->Accept(answer);
		last = step == http::PageStep::DONE;
		return step;
	}
	http::PageStep Failed(const http::Outcome &outcome) override {
		return block->Failed(outcome);
	}
	void Decode(DataChunk &output) override {
		block->Decode(output);
		if (last && output.size() == 0) { // a LIMIT does not ask so far
			last = false;
			std::lock_guard<std::mutex> guard(scan->lock);
			scan->blocks--;
		}
	}

private:
	const shared_ptr<UnreadScan> scan;
	const std::unique_ptr<http::PageSource> block;
	bool last = false; //!< the page accepted last
};

std::unique_ptr<http::PageSource> UnreadScan::Follow(shared_ptr<UnreadScan> scan,
                                                     std::unique_ptr<http::PageSource> block) {
	return std::unique_ptr<http::PageSource>(new Followed(std::move(scan), std::move(block)));
}

void UnreadScan::Unread(const std::vector<std::string> &more) {
	std::lock_guard<std::mutex> guard(lock);
	ids.insert(more.begin(), more.end());
}

void UnreadScan::Expect(size_t more_blocks, size_t more_issues) {
	std::lock_guard<std::mutex> guard(lock);
	blocks += more_blocks;
	issues += more_issues;
}

void UnreadScan::ExpectNoMore() {
	std::lock_guard<std::mutex> guard(lock);
	all_known = true;
}

void UnreadScan::CannotTell() {
	std::lock_guard<std::mutex> guard(lock);
	cannot_tell = true;
}

void UnreadScan::AddTo(UnreadReport &report) {
	std::lock_guard<std::mutex> guard(lock);
	report.complete = report.complete && all_known && blocks == 0 && !cannot_tell;
	report.asked += issues;
	report.ids.insert(ids.begin(), ids.end());
}

shared_ptr<UnreadIssues> UnreadIssues::Listen(ClientContext &context) {
	return context.registered_state->GetOrCreate<UnreadIssues>(STATE);
}

shared_ptr<UnreadScan> UnreadIssues::Begin(ClientContext &context) {
	const auto state = context.registered_state->Get<UnreadIssues>(STATE);
	if (!state) {
		return nullptr;
	}
	std::lock_guard<std::mutex> guard(state->lock);
	if (!state->query) {
		return nullptr;
	}
	state->query->scans.push_back(make_shared_ptr<UnreadScan>());
	return state->query->scans.back();
}

UnreadReport UnreadIssues::Take() {
	std::unique_ptr<Query> last;
	{
		std::lock_guard<std::mutex> guard(lock);
		last = std::move(query);
	}
	UnreadReport report;
	if (last) {
		report.complete = last->succeeded && !last->scans.empty();
		for (auto &scan : last->scans) {
			scan->AddTo(report);
		}
	}
	return report;
}

void UnreadIssues::QueryBegin(ClientContext &) {
	std::lock_guard<std::mutex> guard(lock);
	query.reset(new Query());
}

void UnreadIssues::QueryEnd(ClientContext &, optional_ptr<ErrorData> error) {
	std::lock_guard<std::mutex> guard(lock);
	if (query) {
		query->succeeded = !error || !error->HasError();
	}
}

} // namespace jira
} // namespace duckdb
