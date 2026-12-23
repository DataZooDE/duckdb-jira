// Values of Jira's JSON into DuckDB vectors.
#pragma once

#include "duckdb.hpp"
#include "yyjson.hpp"

#include "jira_columns.hpp"

namespace duckdb {
namespace jira {

enum class RichText { TEXT, ADF };

LogicalType TypeOf(FieldKind kind, RichText rich_text);
//! Writes one field of one issue. False: the value did not fit its type; it is NULL then and counted.
bool DecodeField(duckdb_yyjson::yyjson_val *value, FieldKind kind, RichText rich_text, Vector &out, idx_t row);

} // namespace jira
} // namespace duckdb
