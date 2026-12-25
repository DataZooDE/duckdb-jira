#include "jira_bulk_create.hpp"

#include <algorithm>
#include <cstdint>
#include <set>

#include "jira_error_json.hpp"
#include "jira_ids.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

//! The statuses with which Jira says that it did not make a change.
bool RefusesWith(int http_status) {
	switch (http_status) {
	case 400:
	case 403:
	case 404:
	case 409:
	case 413:
	case 422:
		return true;
	default:
		return false;
	}
}

std::vector<CreateResult> AllRows(size_t rows, CreateOutcome outcome, int http_status, const std::string &message) {
	CreateResult result;
	result.outcome = outcome;
	result.message = message;
	result.http_status = http_status;
	return std::vector<CreateResult>(rows, result);
}

//! Writes the failed rows into results and marks them; false if the errors do not name rows of the batch, once each.
bool ReadFailures(yyjson_val *errors, const FieldLabels &labels, std::vector<CreateResult> &results,
                  std::vector<bool> &failed) {
	size_t i, n;
	yyjson_val *entry;
	yyjson_arr_foreach(errors, i, n, entry) {
		auto number = JsonMember(entry, "failedElementNumber");
		const auto row = yyjson_get_uint(number);
		if (!yyjson_is_uint(number) || row >= results.size() || failed[row]) {
			return false;
		}
		failed[row] = true;
		JiraError error;
		error.http_status = static_cast<int>(yyjson_get_int(JsonMember(entry, "status")));
		ReadErrorCollection(JsonMember(entry, "elementErrors"), error);
		results[row].outcome = RefusesWith(error.http_status) ? CreateOutcome::REJECTED : CreateOutcome::UNKNOWN;
		results[row].message = DescribeError(error, labels);
		results[row].http_status = error.http_status;
	}
	return true;
}

//! Gives the created issues to the rows that did not fail, in order; false if there are more or fewer of them.
bool ReadCreated(yyjson_val *issues, const std::vector<bool> &failed, std::vector<CreateResult> &results) {
	std::set<uint64_t> seen;
	size_t row = 0;
	size_t i, n;
	yyjson_val *issue;
	yyjson_arr_foreach(issues, i, n, issue) {
		while (row < failed.size() && failed[row]) {
			row++;
		}
		const auto id = JsonText(issue, "id"), key = JsonText(issue, "key");
		uint64_t number;
		if (row == failed.size() || key.empty() || !ParseIssueId(id, number) || !seen.insert(number).second) {
			return false;
		}
		results[row].outcome = CreateOutcome::CREATED;
		results[row].id = id;
		results[row].key = key;
		row++;
	}
	return std::all_of(failed.begin() + static_cast<std::ptrdiff_t>(row), failed.end(), [](bool f) { return f; });
}

} // namespace

bool IsRefusal(int http_status, const std::string &body) {
	if (!RefusesWith(http_status)) {
		return false;
	}
	auto doc = ReadJson(body);
	JiraError error;
	if (yyjson_is_obj(JsonRoot(doc))) {
		ReadErrorCollection(JsonRoot(doc), error);
	}
	return !error.messages.empty() || !error.fields.empty();
}

std::vector<RowRange> CreateBatches(size_t rows) {
	std::vector<RowRange> batches;
	for (size_t first = 0; first < rows; first += MAX_BULK_CREATE) {
		batches.push_back({first, std::min(MAX_BULK_CREATE, rows - first)});
	}
	return batches;
}

std::vector<CreateResult> ParseBulkCreate(size_t rows, int http_status, const std::string &body,
                                          const FieldLabels &labels) {
	if (http_status == 0) {
		return AllRows(rows, CreateOutcome::UNKNOWN, http_status, "no answer arrived");
	}
	auto doc = ReadJson(body);
	auto errors = JsonMember(JsonRoot(doc), "errors");
	const bool created = http_status == 200 || http_status == 201;
	if (!created && !(RefusesWith(http_status) && yyjson_is_arr(errors))) { // not one answer per row
		return AllRows(rows, IsRefusal(http_status, body) ? CreateOutcome::REJECTED : CreateOutcome::UNKNOWN,
		               http_status, DescribeError(ParseError(http_status, body), labels));
	}
	CreateResult any;
	any.http_status = http_status;
	std::vector<CreateResult> results(rows, any);
	std::vector<bool> failed(rows, false);
	if (!ReadFailures(errors, labels, results, failed) ||
	    !ReadCreated(JsonMember(JsonRoot(doc), "issues"), failed, results)) {
		return AllRows(rows, CreateOutcome::UNKNOWN, http_status, "the answer does not name one result per row");
	}
	return results;
}

} // namespace jira
} // namespace duckdb
