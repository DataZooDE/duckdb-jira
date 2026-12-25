// Stubs: package S3 of docs/design/sync.md.
#include "jira_sync_plan.hpp"

#include <limits>

namespace duckdb {
namespace jira {

const int64_t NO_TIME = std::numeric_limits<int64_t>::min();

bool SameMirror(const Binding &, const Binding &, const std::string &, std::string &) {
	return false;
}

ColumnPlan PlanColumns(const std::vector<SyncColumn> &, const std::vector<SyncColumn> &,
                       const std::vector<std::string> &, SyncTable, const std::string &) {
	return ColumnPlan();
}

RunKind KindOfRun(const SyncOptions &, const MirrorState *, int64_t, bool, int64_t) {
	return RunKind();
}

bool ParseHttpDate(const std::string &, int64_t &) {
	return false;
}

int64_t NextWatermark(int64_t, int64_t, int64_t) {
	return NO_TIME;
}

Fate FateOf(const Evidence &, bool) {
	return Fate::CONTRADICTION; // removes nothing
}

void CheckLosses(const Losses &, const SyncOptions &, const std::string &, const std::string &) {
}

std::vector<std::string> MissingChanges(const std::vector<std::string> &, const std::vector<std::string> &) {
	return {};
}

} // namespace jira
} // namespace duckdb
