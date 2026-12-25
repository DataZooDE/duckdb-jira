#include "jira_sync_options.hpp"

#include <algorithm>
#include <stdexcept>

namespace duckdb {
namespace jira {

namespace {

const int64_t HOUR = 3600LL * 1000000;
const SyncTable MIRRORED[] = {SyncTable::ISSUES, SyncTable::COMMENTS, SyncTable::WORKLOGS, SyncTable::CHANGELOG,
                              SyncTable::LINKS};
const char *const LISTS[] = {"projects", "users", "statuses", "versions", "components", "boards", "sprints"};

std::string Lower(std::string text) {
	std::transform(text.begin(), text.end(), text.begin(),
	               [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
	return text;
}

//! For a line that a user copies: in quotes only where SQL needs them.
std::string Identifier(const std::string &name) {
	const auto is_plain = [](char c) {
		return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
	};
	const auto is_digit = [](char c) {
		return c >= '0' && c <= '9';
	};
	if (!name.empty() && is_plain(name[0]) &&
	    std::all_of(name.begin(), name.end(), [&](char c) { return is_plain(c) || is_digit(c); })) {
		return name;
	}
	std::string quoted = "\"";
	for (char c : name) {
		quoted += c == '"' ? "\"\"" : std::string(1, c);
	}
	return quoted + "\"";
}

[[noreturn]] void Refuse(const std::string &text) {
	throw std::invalid_argument(text);
}

SyncTable FindTable(const std::string &given, const std::string &catalog, const SyncTarget &target) {
	const auto name = Lower(given);
	for (auto table : MIRRORED) {
		if (name == NameOf(table)) {
			return table;
		}
	}
	for (auto list : LISTS) {
		if (name == list) {
			Refuse("'" + name +
			       "' is a short list that is read whole each time, so there is nothing to keep up to date. "
			       "Copy it: CREATE OR REPLACE TABLE " +
			       Identifier(target.db) + "." + Identifier(target.schema) + "." + Identifier(target.table) +
			       " AS FROM " + Identifier(catalog) + "." + name);
		}
	}
	Refuse("there is no table '" + given + "' to mirror; choose issues, comments, worklogs, changelog or links");
}

void CheckDeletes(const std::string &given) {
	const auto deletes = Lower(given);
	if (deletes == "auto" || deletes == "none") {
		return;
	}
	std::string text = "deletes is 'auto' or 'none', not '" + given + "'";
	if (deletes == "audit") {
		text += ": Jira has no list of deleted issues that every user can read, and 'auto' compares the ids instead";
	} else if (deletes == "reconcile") {
		text += ": 'auto' compares the ids already, as often as reconcile_every says";
	}
	Refuse(text);
}

} // namespace

const char *NameOf(SyncTable table) {
	switch (table) {
	case SyncTable::ISSUES:
		return "issues";
	case SyncTable::COMMENTS:
		return "comments";
	case SyncTable::WORKLOGS:
		return "worklogs";
	case SyncTable::CHANGELOG:
		return "changelog";
	case SyncTable::LINKS:
		return "links";
	}
	throw std::logic_error("jira: an unknown table to mirror");
}

std::string SyncTarget::Text() const {
	return db + "." + schema + "." + table;
}

std::string SyncTarget::Key() const {
	return Lower(schema + "." + table);
}

SyncOptions::SyncOptions()
    : deletes("auto"), some_fields(false), overlap(HOUR), reconcile_every(0), refresh_every(7 * 24 * HOUR),
      reconcile_scheduled(true), refresh_scheduled(true), full(false), limited(false), max_delete(0),
      accept_empty(false) {
}

SyncTarget ReadTarget(const SyncOptions &options, const std::string &default_db) {
	const auto &text = options.target;
	if (text.empty()) {
		Refuse("name the target table: target := 'mydb.main." + Lower(options.table) + "'");
	}
	std::vector<std::string> parts(1);
	for (char c : text) {
		if (c == '.') {
			parts.emplace_back();
		} else {
			parts.back() += c;
		}
	}
	if (parts.size() > 3 || std::count(parts.begin(), parts.end(), "") > 0) {
		Refuse("the target is database.schema.table, not '" + text + "'");
	}
	SyncTarget target;
	target.table = parts.back();
	target.db = parts.size() > 1 ? parts[0] : default_db;
	target.schema = parts.size() > 2 ? parts[1] : "main";
	return target;
}

SyncTable CheckOptions(const SyncOptions &options, const std::string &catalog, const SyncTarget &target) {
	const auto table = FindTable(options.table, catalog, target);
	CheckDeletes(options.deletes);
	if (options.overlap < 0) {
		Refuse("overlap must not be negative");
	}
	if (options.reconcile_every < 0) {
		Refuse("reconcile_every must not be negative; NULL compares the ids only when everything is read again");
	}
	if (options.refresh_every < 0) {
		Refuse("refresh_every must not be negative; NULL never reads everything again");
	}
	if (options.limited && options.max_delete < 0) {
		Refuse("max_delete must not be negative");
	}
	if (options.some_fields &&
	    (options.fields.empty() || std::count(options.fields.begin(), options.fields.end(), "") > 0)) {
		Refuse("fields must name columns; leave it out for all of them");
	}
	return table;
}

} // namespace jira
} // namespace duckdb
