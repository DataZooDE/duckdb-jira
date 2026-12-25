#include "jira_sync_plan.hpp"

#include <algorithm>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

#include "jira_time.hpp"

namespace duckdb {
namespace jira {

// The smallest value: any other time is newer.
const int64_t NO_TIME = std::numeric_limits<int64_t>::min();

namespace {

const size_t NAMED = 5; // projects in a text; the others are counted

std::string Join(const std::vector<std::string> &items, const std::string &between = ", ") {
	std::string text;
	for (auto &item : items) {
		text += (text.empty() ? "" : between) + item;
	}
	return text;
}

//! "1 issue", "2 issues"
std::string Count(uint64_t n, const std::string &what) {
	return std::to_string(n) + " " + what + (n == 1 ? "" : "s");
}

std::string Lower(std::string text) {
	for (auto &c : text) {
		c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
	}
	return text;
}

//! Asked wherever something could be removed, so in any case of letters, as CheckOptions takes it.
bool KeepsDeleted(const SyncOptions &options) {
	return Lower(options.deletes) == "none";
}

//! Without them a run could not tell which rows belong to an issue, or what has changed.
std::vector<std::string> AlwaysMirrored(SyncTable table) {
	switch (table) {
	case SyncTable::ISSUES:
		return {"id", "key", "updated"};
	case SyncTable::LINKS:
		return {"id", "issue_id", "linked_issue_id"};
	default:
		return {"id", "issue_id"};
	}
}

const std::string CUSTOM = "customfield_";

bool IsCustom(const SyncColumn &column) {
	return column.field_id.compare(0, CUSTOM.size(), CUSTOM) == 0;
}

//! What makes two columns the same one: the id of the field, or the name where there is none.
using Identity = std::pair<bool, std::string>;

Identity Identify(const SyncColumn &column) {
	return column.field_id.empty() ? Identity(false, Lower(column.name)) : Identity(true, column.field_id);
}

//! DuckDB does not distinguish names by the case of letters. Null if there is none.
const SyncColumn *FindName(const std::vector<SyncColumn> &columns, const std::string &name) {
	const auto lower = Lower(name);
	for (auto &column : columns) {
		if (Lower(column.name) == lower) {
			return &column;
		}
	}
	return nullptr;
}

const SyncColumn *Find(const std::vector<SyncColumn> &columns, const Identity &identity) {
	for (auto &column : columns) {
		if (Identify(column) == identity) {
			return &column;
		}
	}
	return nullptr;
}

//! The columns that the call means, those of the mirror that are gone too.
std::vector<Identity> Choose(const std::vector<SyncColumn> &mirrored, const std::vector<SyncColumn> &available,
                             const std::vector<std::string> &wanted, SyncTable table) {
	std::vector<Identity> chosen;
	const auto no_column = [&](const std::string &name) {
		return std::invalid_argument(std::string(NameOf(table)) + " has no column '" + name + "'");
	};
	const auto choose = [&](const SyncColumn &column) {
		const auto identity = Identify(column);
		if (std::find(chosen.begin(), chosen.end(), identity) == chosen.end()) {
			chosen.push_back(identity);
		}
	};
	std::vector<const SyncColumn *> always;
	for (auto &name : AlwaysMirrored(table)) {
		auto column = FindName(available, name);
		if (!column || IsCustom(*column)) {
			throw no_column(name);
		}
		always.push_back(column);
	}
	if (wanted.empty()) {
		for (auto &column : mirrored) {
			choose(column);
		}
		for (auto &column : available) {
			if (column.field_id != "lastViewed") {
				choose(column);
			}
		}
		return chosen;
	}
	for (auto column : always) {
		choose(*column);
	}
	for (auto &name : wanted) {
		auto column = FindName(mirrored, name);
		column = column ? column : FindName(available, name);
		if (!column) {
			throw no_column(name);
		}
		choose(*column);
	}
	return chosen;
}

//! The name of a new column: that of today, with the number of the field if the mirror uses it for another one.
std::string FreeName(const SyncColumn &column, const std::vector<SyncColumn> &available,
                     const std::set<std::string> &taken) {
	const auto suffix = "_" + (IsCustom(column) ? column.field_id.substr(CUSTOM.size()) : Lower(column.field_id));
	auto name = column.name;
	while (taken.count(Lower(name)) > 0 || (name != column.name && FindName(available, name))) {
		name += suffix;
	}
	return name;
}

//! Its name can mean another field by now: a call with that name still means the old column, so the user must be told.
std::string NoteOfGone(const SyncColumn &gone, const std::vector<SyncColumn> &available,
                       const std::vector<SyncColumn> &mirrored) {
	auto note = gone.name + " is not in Jira any more, or hidden: the column keeps its values";
	const auto other = FindName(available, gone.name);
	if (other) {
		const auto column = Find(mirrored, Identify(*other));
		note += ", though another field is called " + gone.name + " now (" +
		        (column ? column->name + " in this mirror" : "not in this mirror") + ")";
	}
	return note;
}

using Keys = std::map<std::string, std::string>; // of projects, by id

//! For texts. The key alone if it says which project is meant.
std::string ProjectName(const Keys::value_type &project, bool is_clear) {
	return project.second.empty() ? project.first
	       : is_clear             ? project.second
	                              : project.second + " (" + project.first + ")";
}

//! What accept_missing_projects has to name before these projects go.
struct Consent {
	std::set<std::string> missing;   //!< ids without it
	std::vector<std::string> names;  //!< of those, for a text
	std::vector<std::string> accept; //!< for the line to copy, with what was accepted already
};

//! `others`: keys that other projects have now.
Consent AskFor(const Keys &projects, const std::vector<std::string> &accepted,
               const std::set<std::string> &others = {}) {
	std::map<std::string, size_t> uses;
	for (auto &project : projects) {
		uses[project.second]++;
	}
	std::map<std::string, Keys::value_type> by_name; // sorted for the text
	for (auto &project : projects) {
		const auto &key = project.second;
		by_name.emplace(ProjectName(project, uses[key] == 1 && others.count(key) == 0), project);
	}
	const auto is_accepted = [&](const std::string &name) {
		return std::find(accepted.begin(), accepted.end(), name) != accepted.end();
	};
	Consent consent;
	for (auto &named : by_name) {
		const auto &id = named.second.first, &key = named.second.second;
		const auto &name = key.empty() || uses[key] > 1 ? id : key; // a key that two of them have means neither
		consent.accept.push_back("'" + name + "'");
		if (!is_accepted(name) && !is_accepted(id)) {
			consent.missing.insert(id);
			consent.names.push_back(named.first);
		}
	}
	return consent;
}

Keys KeysOf(const Binding &binding) {
	Keys keys;
	for (size_t i = 0; i < binding.project_ids.size(); i++) {
		keys[binding.project_ids[i]] = i < binding.project_keys.size() ? binding.project_keys[i] : "";
	}
	return keys;
}

//! For texts, `all` if there are no projects; `with_ids` where the keys alone do not show the difference.
std::string ProjectsOf(const Keys &projects, bool with_ids) {
	std::set<std::string> names;
	for (auto &project : projects) {
		names.insert(ProjectName(project, !with_ids));
	}
	return names.empty() ? "all" : Join({names.begin(), names.end()});
}

//! For texts: without the columns that every mirror has, unless there are no others.
std::string FieldsOf(const Binding &binding) {
	if (binding.all_fields) {
		return "all";
	}
	const auto always = AlwaysMirrored(binding.table);
	std::vector<std::string> names, others;
	for (auto &column : binding.columns) {
		names.push_back(column.name);
		if (std::find(always.begin(), always.end(), Lower(column.name)) == always.end()) {
			others.push_back(column.name);
		}
	}
	return Join(others.empty() ? names : others);
}

std::set<Identity> Identities(const std::vector<SyncColumn> &columns) {
	std::set<Identity> identities;
	for (auto &column : columns) {
		identities.insert(Identify(column));
	}
	return identities;
}

std::string Differs(const std::string &target, const std::string &then, const std::string &now) {
	return target + " mirrors " + then + ", not " + now + "; use another target, or full := true to load it anew";
}

bool IsDue(int64_t last, int64_t every, int64_t now) {
	if (last == NO_TIME) {
		return true;
	}
	const auto from = static_cast<uint64_t>(std::min(last, now)), to = static_cast<uint64_t>(std::max(last, now));
	return to - from >= static_cast<uint64_t>(every); // unsigned: the distance can be more than an int64_t holds
}

//! The text for a mirror that would lose all that it has.
std::string NothingLeft(const Losses &losses, size_t gone, size_t dropped, const std::string &target,
                        const std::string &secret) {
	const auto hidden = "deleted, or hidden from the user of secret '" + secret + "'";
	if (gone >= losses.covered) {
		return (gone == 1 ? "the only issue in " + target + " is"
		                  : "all " + std::to_string(gone) + " issues in " + target + " are") +
		       " gone from Jira: " + hidden + ". If " + (gone == 1 ? "it was" : "they were") +
		       " deleted: accept_empty := true";
	}
	std::vector<std::string> why;
	if (gone > 0) {
		why.push_back(std::to_string(gone) + (gone == 1 ? " is" : " are") + " gone from Jira (" + hidden + ")");
	}
	if (dropped > 0) {
		why.push_back(std::to_string(dropped) +
		              (dropped == 1 ? " is in a project that is" : " are in projects that are") +
		              " not in PROJECTS any more");
	}
	if (losses.left > 0) {
		why.push_back(std::to_string(losses.left) + " left the query");
	}
	return "nothing of the " + Count(losses.covered, "issue") + " in " + target + " would stay: " + Join(why) +
	       ". If that is right: accept_empty := true";
}

} // namespace

bool SameSource(const Binding &then, const Binding &now, const std::string &target, std::string &error) {
	const std::string table = NameOf(then.table);
	if (then.table != now.table || then.site != now.site) {
		error = Differs(target, table + " of " + then.site, std::string(NameOf(now.table)) + " of " + now.site);
		return false;
	}
	if (then.user != now.user) {
		error = Differs(target, table + " as user " + then.user, "as " + now.user);
		return false;
	}
	if (then.query != now.query) {
		error = Differs(target, then.query.empty() ? "no query" : "the query '" + then.query + "'",
		                now.query.empty() ? "no query" : "'" + now.query + "'");
		return false;
	}
	if (then.adf != now.adf) {
		error = Differs(target, then.adf ? "rich text as 'adf'" : "rich text as 'text'", now.adf ? "'adf'" : "'text'");
		return false;
	}
	return true;
}

bool SameMirror(const Binding &then, const Binding &now, const std::vector<std::string> &accepted,
                const std::string &target, std::string &error, ProjectChange &projects) {
	if (!SameSource(then, now, target, error)) {
		return false;
	}
	if (then.all_fields != now.all_fields ||
	    (!then.all_fields && Identities(then.columns) != Identities(now.columns))) {
		error = Differs(target, "the fields " + FieldsOf(then), FieldsOf(now));
		return false;
	}
	const auto before = KeysOf(then), after = KeysOf(now);
	ProjectChange change;
	std::set<std::string> keys_now;
	for (auto &project : after) {
		keys_now.insert(project.second);
		if (before.count(project.first) == 0) {
			change.added.insert(project);
		}
	}
	for (auto &project : before) {
		if (after.count(project.first) == 0) {
			change.dropped.insert(project);
		}
	}
	const bool all_and_some = before.empty() != after.empty();
	if (all_and_some || (!before.empty() && change.dropped.size() == before.size())) { // nothing in common
		const bool alike = ProjectsOf(before, false) == ProjectsOf(after, false);
		error = Differs(target, "the projects " + ProjectsOf(before, alike), ProjectsOf(after, alike));
		return false;
	}
	const auto consent = AskFor(change.dropped, accepted, keys_now);
	if (!consent.missing.empty()) {
		const bool one = consent.missing.size() == 1;
		error = target + " also mirrors project" + (one ? " " : "s ") + Join(consent.names) + ", which " +
		        (one ? "is" : "are") + " not in PROJECTS any more. Put " + (one ? "it" : "them") + " back, or remove " +
		        (one ? "its" : "their") + " issues from the mirror: accept_missing_projects := [" +
		        Join(consent.accept) + "]";
		return false;
	}
	projects = change;
	return true;
}

ColumnPlan PlanColumns(const std::vector<SyncColumn> &mirrored, const std::vector<SyncColumn> &available,
                       const std::vector<std::string> &wanted, SyncTable table, const std::string &target) {
	const auto chosen = Choose(mirrored, available, wanted, table);
	ColumnPlan plan;
	std::set<std::string> taken;
	for (auto &old : mirrored) {
		taken.insert(Lower(old.name));
		const auto identity = Identify(old);
		if (std::find(chosen.begin(), chosen.end(), identity) == chosen.end()) {
			continue;
		}
		plan.columns.push_back(old);
		const auto today = Find(available, identity);
		plan.columns.back().gone = !today;
		if (!today) {
			continue;
		}
		if (today->type != old.type) {
			throw std::invalid_argument(std::string(NameOf(table)) + "." + old.name + " is " + today->type +
			                            " in Jira now, " + old.type + " in " + target + "; full := true loads it anew");
		}
		plan.read.push_back(today->name);
		if (old.gone) {
			plan.added.push_back(old.name);
		}
	}
	for (auto &identity : chosen) {
		const auto today = Find(available, identity);
		if (!today || Find(mirrored, identity)) {
			continue;
		}
		plan.columns.push_back(*today);
		auto &column = plan.columns.back();
		column.name = FreeName(*today, available, taken);
		column.gone = false;
		taken.insert(Lower(column.name));
		plan.read.push_back(today->name);
		if (!mirrored.empty()) {
			plan.added.push_back(column.name);
		}
	}
	for (auto &column : plan.columns) {
		if (column.gone) {
			plan.notes.push_back(NoteOfGone(column, available, plan.columns));
		}
	}
	return plan;
}

RunKind KindOfRun(const SyncOptions &options, const MirrorState *state, int64_t rows_now,
                  const std::vector<std::string> &columns_added, const ProjectChange &projects, int64_t now,
                  const std::string &target) {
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
	std::string grown;
	if (!projects.added.empty()) {
		grown = std::string("added project") + (projects.added.size() == 1 ? " " : "s ") +
		        ProjectsOf(projects.added, false) + ": everything was read again";
		reasons.push_back(grown);
	}
	if (rows_now != state->rows) {
		reasons.push_back(target + " had " + Count(rows_now, "row") + ", not the " + std::to_string(state->rows) +
		                  " of the last run: everything was read again");
	}
	kind.refresh = due || !reasons.empty();
	kind.compare = kind.refresh || !projects.dropped.empty() ||
	               (!KeepsDeleted(options) && options.reconcile_scheduled &&
	                IsDue(state->last_reconcile, options.reconcile_every, now));
	if (due) {
		kind.note = grown; // the mirror is another one from now on
	} else {
		kind.note = Join(reasons, "; ");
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

int64_t NextWatermark(const RunKind &kind, int64_t before, int64_t newest_read, int64_t started) {
	const auto newest = std::min(newest_read, started); // NO_TIME is the smallest, so nothing read changes nothing
	return kind.full || kind.refresh ? newest : std::max(before, newest);
}

Fate FateOf(const Evidence &evidence, bool has_query) {
	const bool belongs = evidence.matches || (evidence.fetched && evidence.in_scope);
	if (evidence.dropped && !belongs) {
		return Fate::DROPPED;
	}
	if (!evidence.fetched) {
		if (evidence.matches) {
			return Fate::CONTRADICTION;
		}
		return evidence.archived ? Fate::ARCHIVED : Fate::DELETED;
	}
	if (evidence.archived) {
		return Fate::ARCHIVED;
	}
	if (evidence.matches) {
		return Fate::KEEP;
	}
	return has_query || !evidence.in_scope ? Fate::LEFT : Fate::CONTRADICTION;
}

void CheckLosses(const Losses &losses, const SyncOptions &options, const std::string &target,
                 const std::string &secret) {
	size_t dropped = 0, gone = 0;
	for (auto &project : losses.dropped) {
		dropped += project.second;
	}
	Keys hidden, visible;
	if (!KeepsDeleted(options)) {
		for (auto &project : losses.by_project) {
			const auto &lost = project.second;
			if (lost.deleted > 0) {
				gone += lost.deleted;
				(lost.hidden && !project.first.empty() ? hidden : visible)[project.first] = lost.key;
			}
		}
	}
	if (gone == 0 && dropped == 0) {
		return;
	}
	const auto deleted_of = [&](const std::string &id) {
		return losses.by_project.at(id).deleted;
	};

	const auto consent = AskFor(hidden, options.accept_missing_projects);
	if (!consent.missing.empty()) {
		size_t issues = 0;
		for (auto &id : consent.missing) {
			issues += deleted_of(id);
		}
		const bool one = consent.missing.size() == 1;
		throw std::invalid_argument("the user of secret '" + secret + "' does not see project" + (one ? " " : "s ") +
		                            Join(consent.names) + " any more, which " + (one ? "has " : "have ") +
		                            Count(issues, "issue") + " in " + target + ". If the project" +
		                            (one ? " was" : "s were") + " deleted: accept_missing_projects := [" +
		                            Join(consent.accept) + "]");
	}

	const auto stays_in_projects = losses.covered - std::min(dropped, losses.covered);
	const bool all_gone = gone > 0 && gone >= stays_in_projects;
	const bool ends_empty = gone + dropped + losses.left >= losses.covered && losses.arriving == 0;
	if (all_gone || ends_empty) {
		if (!options.accept_empty) {
			throw std::invalid_argument(NothingLeft(losses, gone, dropped, target, secret));
		}
		return;
	}

	size_t counted = 0;
	std::map<std::string, size_t> keys;
	for (auto &project : visible) {
		counted += deleted_of(project.first);
		keys[project.second]++;
	}
	const auto limit = options.limited ? static_cast<size_t>(std::max<int64_t>(options.max_delete, 0))
	                                   : std::max<size_t>(stays_in_projects / 20, 20);
	if (counted <= limit) {
		return;
	}
	std::vector<std::pair<std::string, size_t>> projects;
	for (auto &project : visible) {
		projects.emplace_back(project.first.empty() ? "unknown project"
		                                            : ProjectName(project, keys[project.second] == 1),
		                      deleted_of(project.first));
	}
	std::sort(projects.begin(), projects.end(),
	          [](const std::pair<std::string, size_t> &a, const std::pair<std::string, size_t> &b) {
		          return a.second != b.second ? a.second > b.second : a.first < b.first;
	          });
	std::vector<std::string> named;
	for (size_t i = 0; i < projects.size() && i < NAMED; i++) {
		named.push_back(projects[i].first + ": " + std::to_string(projects[i].second));
	}
	if (projects.size() > NAMED) {
		named.push_back("and " + std::to_string(projects.size() - NAMED) + " more");
	}
	const bool one = counted == 1;
	auto text = std::to_string(counted) + " of the " + std::to_string(losses.covered) + " issues in " + target +
	            (one ? " is" : " are") + " gone from Jira: deleted, or hidden from the user of secret '" + secret +
	            "' (" + Join(named) + "). " +
	            (options.limited ? "max_delete allows " + std::to_string(options.max_delete) + "."
	                             : "A run removes up to " + std::to_string(limit) + " by itself.") +
	            " Check what the user may see; if " + (one ? "it was" : "they were") +
	            " deleted: max_delete := " + std::to_string(counted);
	if (losses.left > 0) {
		text += ". Besides, " + Count(losses.left, "issue") + " left the query; " +
		        (losses.left == 1 ? "it needs" : "they need") + " no consent";
	}
	throw std::invalid_argument(text);
}

std::string NoteOfDropped(const ProjectChange &projects, const Losses &losses) {
	std::vector<std::string> notes;
	for (auto &project : projects.dropped) {
		const auto found = losses.dropped.find(project.first);
		const auto issues = found == losses.dropped.end() ? 0 : found->second;
		notes.push_back("project " + ProjectName(project, true) + " is not in PROJECTS any more: " +
		                (issues == 0
		                     ? "it had no issues"
							 : "its " + Count(issues, "issue") + (issues == 1 ? " was" : " were") + " removed"));
	}
	return Join(notes, "; ");
}

std::vector<std::string> MissingChanges(const std::vector<std::string> &mirrored,
                                        const std::vector<std::string> &read) {
	std::set<std::string> seen(read.begin(), read.end());
	std::vector<std::string> missing;
	for (auto &id : mirrored) {
		if (seen.insert(id).second) { // each once, though a change has a row per field
			missing.push_back(id);
		}
	}
	return missing;
}

} // namespace jira
} // namespace duckdb
