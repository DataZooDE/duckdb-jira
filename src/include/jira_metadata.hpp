// The columns of the issues table: immutable once published, replaced as a whole.
#pragma once

#include "duckdb.hpp"

#include "jira_columns.hpp"
#include "jira_decode.hpp"
#include "jira_site.hpp"

namespace duckdb {
namespace jira {

struct Metadata {
	vector<FieldColumn> columns; // issues; "id" and "key" first
	vector<LogicalType> types;
	uint64_t generation = 0;
};

shared_ptr<const Metadata> MetadataOf(ClientContext &context, Site &site, RichText rich_text, bool fresh = false);

} // namespace jira
} // namespace duckdb
