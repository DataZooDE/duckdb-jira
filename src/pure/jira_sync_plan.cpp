#include "jira_sync_plan.hpp"

#include <algorithm>
#include <limits>

#include "jira_time.hpp"

namespace duckdb {
namespace jira {

// The smallest value: any other time is newer.
const int64_t NO_TIME = std::numeric_limits<int64_t>::min();

namespace {

std::string Join(const std::vector<std::string> &items) {
	std::string text;
	for (auto &item : items) {
		text += (text.empty() ? "" : ", ") + item;
	}
	return text;
}

//! "1 issue", "2 issues"
std::string Count(int64_t n, const std::string &what) {
	return std::to_string(n) + " " + what + (n == 1 ? "" : "s");
}

//! Asked wherever something could be removed, so in any case of letters, as CheckOptions takes it.
bool KeepsDeleted(const SyncOptions &options) {
	std::string deletes = options.deletes;
	for (auto &c : deletes) {
		c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
	}
	return deletes == "none";
}

bool IsDue(int64_t last, int64_t every, int64_t now) {
	if (last == NO_TIME) {
		return true;
	}
	const auto from = static_cast<uint64_t>(std::min(last, now)), to = static_cast<uint64_t>(std::max(last, now));
	return to - from >= static_cast<uint64_t>(every); // unsigned: the distance can be more than an int64_t holds
}

} // namespace

bool SameMirror(const Binding &, const Binding &, const std::string &, std::string &) {
	return false;
}

ColumnPlan PlanColumns(const std::vector<SyncColumn> &, const std::vector<SyncColumn> &,
                       const std::vector<std::string> &, SyncTable, const std::string &) {
	return ColumnPlan();
}

RunKind KindOfRun(const SyncOptions &options, const MirrorState *state, int64_t rows_now,
                  const std::vector<std::string> &columns_added, int64_t now, const std::string &target) {
	RunKind kind = {};
	if (options.full || !state || rows_now < 0) {
		kind.full = true;
		return kind;
	}
	const bool due = options.refresh_scheduled && IsDue(state->last_refresh, options.refresh_every, now);
	std::vector<std::string> reasons;
	if (!columns_added.empty()) {
		reasons.push_back("added " + Join(columns_added) + ": everything was read again");
	}
	if (rows_now != state->rows) {
		reasons.push_back(target + " had " + Count(rows_now, "row") + ", not the " + std::to_string(state->rows) +
		                  " of the last run: everything was read again");
	}
	kind.refresh = due || !reasons.empty();
	kind.compare = kind.refresh || (!KeepsDeleted(options) && options.reconcile_scheduled &&
	                                IsDue(state->last_reconcile, options.reconcile_every, now));
	if (!due) {
		for (auto &reason : reasons) {
			kind.note += (kind.note.empty() ? "" : "; ") + reason;
		}
	}
	return kind;
}

bool ParseHttpDate(const std::string &text, int64_t &utc_micros) {
	const std::string form = "Www, DD Mmm YYYY hh:mm:ss GMT";
	if (text.size() != form.size()) {
		return false;
	}
	for (size_t i = 0; i < form.size(); i++) {
		const bool is_fixed = i >= 25 || std::string(" ,:").find(form[i]) != std::string::npos;
		if (is_fixed && text[i] != form[i]) {
			return false;
		}
	}
	const std::string months = "Jan Feb Mar Apr May Jun Jul Aug Sep Oct Nov Dec ";
	const auto place = months.find(text.substr(8, 4)); // with the space, so never across two names
	if (place == std::string::npos) {
		return false;
	}
	const auto month = std::to_string(101 + place / 4).substr(1);
	int64_t time;
	if (!ParseTimestamp(text.substr(12, 4) + "-" + month + "-" + text.substr(5, 2) + "T" + text.substr(17, 8) + "Z",
	                    time)) {
		return false;
	}
	static const char *const weekdays[] = {"Thu", "Fri", "Sat", "Sun", "Mon", "Tue", "Wed"}; // from 1970-01-01
	const auto day = FloorDiv(time, 86400LL * 1000000);
	if (text.substr(0, 3) != weekdays[day - 7 * FloorDiv(day, 7)]) {
		return false;
	}
	utc_micros = time;
	return true;
}

int64_t NextWatermark(int64_t before, int64_t newest_read, int64_t started) {
	return std::max(before, std::min(newest_read, started)); // NO_TIME is the smallest, so nothing read changes nothing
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
