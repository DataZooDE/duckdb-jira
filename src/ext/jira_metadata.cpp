#include "jira_metadata.hpp"

namespace duckdb {
namespace jira {

shared_ptr<const Metadata> MetadataOf(ClientContext &, Site &, RichText, bool) {
	throw NotImplementedException("jira: not implemented yet (package 1D)");
}

} // namespace jira
} // namespace duckdb
