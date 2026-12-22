// The ErrorCollection {"errorMessages": [...], "errors": {field: message}} inside other answers.
#pragma once

#include "jira_error.hpp"
#include "jira_json.hpp"

namespace duckdb {
namespace jira {

void ReadErrorCollection(duckdb_yyjson::yyjson_val *value, JiraError &error);

} // namespace jira
} // namespace duckdb
