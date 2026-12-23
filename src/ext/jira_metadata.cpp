#include "jira_metadata.hpp"

namespace duckdb {
namespace jira {

struct SiteColumns::State {};

// Does not throw: a Site makes one before anybody asks for columns.
SiteColumns::SiteColumns() = default;

SiteColumns::~SiteColumns() = default;

shared_ptr<const Metadata> MetadataOf(ClientContext &, Site &, RichText, bool) {
	throw NotImplementedException("jira: not implemented yet (package 1D)");
}

} // namespace jira
} // namespace duckdb
