// Creates in batches, and which row of a batch got which answer (POST /rest/api/3/issue/bulk).
#pragma once

#include <string>
#include <vector>

#include "jira_error.hpp"

namespace duckdb {
namespace jira {

const size_t MAX_BULK_CREATE = 50;

struct RowRange {
	size_t first;
	size_t count;
};

std::vector<RowRange> CreateBatches(size_t rows);

enum class CreateOutcome {
	CREATED,
	REJECTED, //!< Jira says that it did not create the issue
	UNKNOWN   //!< it may exist: must not be sent again without looking
};

struct CreateResult {
	CreateOutcome outcome = CreateOutcome::UNKNOWN;
	std::string id;
	std::string key;
	std::string message;
	int http_status = 0; //!< of this row, as far as the answer names one; otherwise of the answer
};

//! Jira itself says that it did not make a change (docs/design/writes.md, P-8): one of its statuses for that, with a
//! body in its error form. Any other 4xx can be a gateway that gave up while Jira goes on.
bool IsRefusal(int http_status, const std::string &body);

//! One result per row of the batch, in its order. http_status 0: no answer arrived. Which created issue belongs to
//! which row rests on their order here: the marker decides (P-4).
std::vector<CreateResult> ParseBulkCreate(size_t rows, int http_status, const std::string &body,
                                          const FieldLabels &labels = {});

} // namespace jira
} // namespace duckdb
