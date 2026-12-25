// Stub: package S7 of docs/design/sync.md.
#include "jira_sync.hpp"

namespace duckdb {
namespace jira {

SyncResult RunSync(ClientContext &, const SyncCall &) {
	throw NotImplementedException("jira_sync is not built yet: this version cannot mirror");
}

} // namespace jira
} // namespace duckdb
