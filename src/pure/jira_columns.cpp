#include "jira_columns.hpp"

#include <algorithm>
#include <map>
#include <tuple>
#include <unordered_map>

#include "jira_json.hpp"
#include "jira_utf8.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

//! Letters of Latin-1 and the capital sharp s in ASCII; empty for anything else.
std::string Transliterate(uint32_t cp) {
	switch (cp) {
	case 0xC4:
	case 0xE4:
	case 0xC6:
	case 0xE6:
		return "ae";
	case 0xD6:
	case 0xF6:
		return "oe";
	case 0xDC:
	case 0xFC:
		return "ue";
	case 0xDF:
	case 0x1E9E:
		return "ss";
	default:
		break;
	}
	if (cp < 0xC0 || cp > 0xFF) {
		return "";
	}
	// U+00C0..U+00FF without the ones above; '_' where there is no plain letter
	static const char *const letters = "aaaaaaaceeeeiiiidnooooo_ouuuuyts"
	                                   "aaaaaaaceeeeiiiidnooooo_ouuuuyty";
	const char c = letters[cp - 0xC0];
	return c == '_' ? "" : std::string(1, c);
}

const std::map<std::string, std::string> &SystemNames() {
	static const std::map<std::string, std::string> names {
	    {"issuetype", "issue_type"},
	    {"fixVersions", "fix_versions"},
	    {"versions", "affects_versions"},
	    {"duedate", "due_date"},
	    {"resolutiondate", "resolved"},
	    {"issuelinks", "issue_links"},
	    {"issuerestriction", "issue_restriction"},
	    {"lastViewed", "last_viewed"},
	    {"statuscategorychangedate", "status_category_changed"},
	    {"timespent", "time_spent"},
	    {"timeestimate", "time_estimate"},
	    {"timeoriginalestimate", "time_original_estimate"},
	    {"timetracking", "time_tracking"},
	    {"aggregatetimespent", "aggregate_time_spent"},
	    {"aggregatetimeestimate", "aggregate_time_estimate"},
	    {"aggregatetimeoriginalestimate", "aggregate_time_original_estimate"},
	    {"aggregateprogress", "aggregate_progress"},
	};
	return names;
}

//! Where a column stands: the usual system fields, the other ones by id, custom fields by number. So the order is the
//! same whatever Jira's is, and a new custom field comes last.
std::tuple<size_t, size_t, std::string> Place(const FieldMeta &f) {
	static const std::vector<std::string> usual {
	    "summary",  "issuetype", "status",     "priority",       "resolution", "project",    "parent",      "assignee",
	    "reporter", "creator",   "created",    "updated",        "duedate",    "resolutiondate", "labels",  "components",
	    "fixVersions", "versions", "description", "environment"};
	if (f.custom) {
		return {usual.size() + 1, f.id.size(), f.id}; // a longer id has a higher number
	}
	return {std::find(usual.begin(), usual.end(), f.id) - usual.begin(), 0, f.id};
}

//! statusCategory is a member of the status struct already.
bool HasOwnPlace(const std::string &id) {
	return id == "issuekey" || id == "comment" || id == "worklog" || id == "statusCategory";
}

bool EndsWith(const std::string &s, const std::string &end) {
	return s.size() >= end.size() && s.compare(s.size() - end.size(), end.size(), end) == 0;
}

//! The part of a custom field's id that no other field has.
std::string Suffix(const std::string &id) {
	const std::string prefix = "customfield_";
	return "_" + (id.compare(0, prefix.size(), prefix) == 0 ? id.substr(prefix.size()) : SnakeCase(id));
}

FieldKind KindOfList(const FieldMeta &f) {
	if (f.items == "string") {
		return FieldKind::TEXT_LIST;
	}
	if (f.items == "option") {
		return FieldKind::OPTION_LIST;
	}
	if (f.items == "user") {
		return FieldKind::USER_LIST;
	}
	if (EndsWith(f.custom_type, ":gh-sprint")) {
		return FieldKind::SPRINT_LIST;
	}
	if (f.items == "version" || f.items == "component") {
		return FieldKind::NAMED_LIST;
	}
	return FieldKind::JSON;
}

} // namespace

std::string SnakeCase(const std::string &label) {
	std::string out;
	bool gap = false;
	for (size_t pos = 0; pos < label.size();) {
		uint32_t cp;
		std::string piece;
		if (NextCodePoint(label, pos, cp)) {
			if (cp >= 'A' && cp <= 'Z') {
				piece = std::string(1, static_cast<char>(cp - 'A' + 'a'));
			} else if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
				piece = std::string(1, static_cast<char>(cp));
			} else {
				piece = Transliterate(cp);
			}
		}
		if (piece.empty()) {
			gap = !out.empty();
			continue;
		}
		out += (gap ? "_" : "") + piece;
		gap = false;
	}
	return !out.empty() && out[0] >= '0' && out[0] <= '9' ? "_" + out : out;
}

bool ParseFields(const std::string &json, std::vector<FieldMeta> &fields, std::string &error) {
	auto doc = ReadJson(json);
	auto root = JsonRoot(doc);
	if (!yyjson_is_arr(root)) {
		error = "the list of fields is not a JSON array";
		return false;
	}
	std::vector<FieldMeta> parsed;
	size_t i, n;
	yyjson_val *entry;
	yyjson_arr_foreach(root, i, n, entry) {
		FieldMeta f;
		f.id = JsonText(entry, "id");
		if (f.id.empty()) {
			error = "the list of fields has an entry without an id";
			return false;
		}
		f.name = JsonText(entry, "name");
		f.custom = yyjson_is_true(JsonMember(entry, "custom"));
		auto schema = JsonMember(entry, "schema");
		f.type = JsonText(schema, "type");
		f.items = JsonText(schema, "items");
		f.custom_type = JsonText(schema, "custom");
		parsed.push_back(std::move(f));
	}
	fields = std::move(parsed);
	return true;
}

FieldKind KindOf(const FieldMeta &f) {
	static const std::unordered_map<std::string, FieldKind> kinds {
	    {"number", FieldKind::NUMBER},    {"date", FieldKind::DATE},      {"datetime", FieldKind::TIMESTAMP},
	    {"user", FieldKind::USER},        {"option", FieldKind::OPTION},  {"project", FieldKind::PROJECT},
	    {"status", FieldKind::STATUS},    {"priority", FieldKind::NAMED}, {"issuetype", FieldKind::ISSUE_TYPE},
	    {"resolution", FieldKind::NAMED},
	};
	if (f.id == "parent") {
		return FieldKind::ISSUE;
	}
	if (f.type == "string") {
		const bool rich = f.id == "description" || f.id == "environment" || EndsWith(f.custom_type, ":textarea");
		return rich ? FieldKind::RICH_TEXT : FieldKind::TEXT;
	}
	if (f.type == "array") {
		return KindOfList(f);
	}
	auto kind = kinds.find(f.type);
	return kind == kinds.end() ? FieldKind::JSON : kind->second;
}

std::vector<FieldColumn> BuildColumns(const std::vector<FieldMeta> &unordered) {
	auto fields = unordered;
	std::stable_sort(fields.begin(), fields.end(),
	                 [](const FieldMeta &a, const FieldMeta &b) { return Place(a) < Place(b); });
	std::vector<FieldColumn> columns;
	std::vector<bool> fixed; // the name does not change any more
	for (auto &f : fields) {
		if (HasOwnPlace(f.id)) {
			continue;
		}
		FieldColumn c {SnakeCase(f.custom ? f.name : f.id), f.id, f.name, KindOf(f)};
		if (!f.custom) {
			auto known = SystemNames().find(f.id);
			c.name = known == SystemNames().end() ? c.name : known->second;
		}
		fixed.push_back(!f.custom || c.name.empty());
		if (c.name.empty()) {
			c.name = f.id;
		}
		columns.push_back(std::move(c));
	}
	// A new suffix can meet another label ("x 1"), hence the loop; two names with a suffix never meet.
	for (bool changed = true; changed;) {
		changed = false;
		std::unordered_map<std::string, int> uses {{"id", 1}, {"key", 1}};
		for (auto &c : columns) {
			uses[c.name]++;
		}
		for (size_t i = 0; i < columns.size(); i++) {
			if (!fixed[i] && uses[columns[i].name] > 1) {
				columns[i].name += Suffix(columns[i].field_id);
				fixed[i] = changed = true;
			}
		}
	}
	return columns;
}

} // namespace jira
} // namespace duckdb
