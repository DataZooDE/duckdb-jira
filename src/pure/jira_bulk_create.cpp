#include "jira_bulk_create.hpp"

#include <algorithm>

#include "jira_error_json.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

std::vector<CreateResult> AllRows(size_t rows, CreateOutcome outcome, const std::string &message) {
	CreateResult result;
	result.outcome = outcome;
	result.message = message;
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
		results[row].outcome = error.http_status >= 500 ? CreateOutcome::UNKNOWN : CreateOutcome::REJECTED;
		results[row].message = DescribeError(error, labels);
	}
	return true;
}

//! Gives the created issues to the rows that did not fail, in order; false if there are more or fewer of them.
bool ReadCreated(yyjson_val *issues, const std::vector<bool> &failed, std::vector<CreateResult> &results) {
	size_t row = 0;
	size_t i, n;
	yyjson_val *issue;
	yyjson_arr_foreach(issues, i, n, issue) {
		while (row < failed.size() && failed[row]) {
			row++;
		}
		const auto id = JsonText(issue, "id"), key = JsonText(issue, "key");
		if (row == failed.size() || id.empty() || key.empty()) {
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
		return AllRows(rows, CreateOutcome::UNKNOWN, "no answer arrived");
	}
	const auto error = [&] {
		return DescribeError(ParseError(http_status, body), labels);
	};
	if (http_status >= 500) {
		return AllRows(rows, CreateOutcome::UNKNOWN, error());
	}
	auto doc = ReadJson(body);
	auto errors = JsonMember(JsonRoot(doc), "errors");
	if (http_status >= 400 && !yyjson_is_arr(errors)) { // the request as a whole was refused
		return AllRows(rows, CreateOutcome::REJECTED, error());
	}
	std::vector<CreateResult> results(rows);
	std::vector<bool> failed(rows, false);
	if (!ReadFailures(errors, labels, results, failed) ||
	    !ReadCreated(JsonMember(JsonRoot(doc), "issues"), failed, results)) {
		return AllRows(rows, CreateOutcome::UNKNOWN, "the answer does not name one result per row");
	}
	return results;
}

} // namespace jira
} // namespace duckdb
