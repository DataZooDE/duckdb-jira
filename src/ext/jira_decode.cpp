#include "jira_decode.hpp"
#include "jira_register.hpp"

namespace duckdb {
namespace jira {

static constexpr const char *NOT_YET = "jira: not implemented yet (package 1B)";

LogicalType TypeOf(FieldKind, RichText) {
	throw NotImplementedException(NOT_YET);
}

bool DecodeField(duckdb_yyjson::yyjson_val *, FieldKind, RichText, Vector &, idx_t) {
	throw NotImplementedException(NOT_YET);
}

//! jira_conversion_failures().
void RegisterConversionFailures(ExtensionLoader &) {
}

} // namespace jira
} // namespace duckdb
