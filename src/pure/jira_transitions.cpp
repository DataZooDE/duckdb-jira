#include "jira_transitions.hpp"

#include <algorithm>
#include <cstdint>
#include <utility>

#include "jira_ids.hpp"
#include "jira_json.hpp"
#include "jira_utf8.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

//! Control characters, line ends, and what has no width or turns the direction of the text.
bool IsUnseen(uint32_t cp) {
	return cp < 0x20 || (cp >= 0x7F && cp < 0xA0) || cp == 0xAD || cp == 0x200B || cp == 0x200E || cp == 0x200F ||
	       (cp >= 0x2028 && cp <= 0x202E) || (cp >= 0x2060 && cp <= 0x206F) || cp == 0xFEFF;
}

//! In one line; what cannot be seen is a space.
std::string Visible(const std::string &text) {
	std::string out;
	for (size_t pos = 0; pos < text.size();) {
		const auto start = pos;
		uint32_t cp;
		if (NextCodePoint(text, pos, cp) && !IsUnseen(cp)) {
			out.append(text, start, pos - start);
		} else {
			out += ' ';
		}
	}
	return out;
}

void ReadScreen(yyjson_val *fields, TransitionWay &way) {
	way.fields_known = yyjson_is_obj(fields);
	size_t i, n;
	yyjson_val *key, *field;
	yyjson_obj_foreach(fields, i, n, key, field) {
		const auto id = JsonText(key), label = JsonText(field, "name");
		way.on_screen[id] = label.empty() ? id : label;
		if (yyjson_is_true(JsonMember(field, "required")) && !yyjson_is_true(JsonMember(field, "hasDefaultValue"))) {
			way.required.insert(id);
		}
	}
}

//! `issue`: for texts. What cannot be read must not look like a way that does not exist.
bool ReadList(yyjson_val *list, const std::string &issue, std::vector<TransitionWay> &out, std::string &error) {
	if (!yyjson_is_arr(list)) {
		error = "Jira's transitions of " + issue + " came without a list";
		return false;
	}
	std::vector<TransitionWay> ways;
	size_t i, n;
	yyjson_val *entry;
	yyjson_arr_foreach(list, i, n, entry) {
		if (yyjson_is_false(JsonMember(entry, "isAvailable"))) {
			continue;
		}
		TransitionWay way;
		way.id = JsonText(entry, "id");
		if (way.id.empty()) {
			error = "Jira's transitions of " + issue + " came with one that has no id";
			return false;
		}
		const auto to = JsonMember(entry, "to");
		way.name = JsonText(entry, "name");
		way.to_id = JsonText(to, "id");
		way.to_name = JsonText(to, "name");
		if (way.to_id.empty()) {
			error = "Jira's transition " + Visible(way.id) + " of " + issue + " names no status";
			return false;
		}
		way.may_have_screen = !yyjson_is_false(JsonMember(entry, "hasScreen"));
		ReadScreen(JsonMember(entry, "fields"), way);
		ways.push_back(std::move(way));
	}
	out.swap(ways);
	return true;
}

//! As SQL writes it, so that it can be copied and a quote in a name does not end it.
std::string Quoted(const std::string &text) {
	std::string out = "'";
	for (const char c : Visible(text)) {
		out.append(c == '\'' ? 2 : 1, c);
	}
	return out + "'";
}

std::string Status(const std::string &id, const std::string &name, bool with_id) {
	if (name.empty()) {
		return "status " + Visible(id);
	}
	return Quoted(name) + (with_id ? " (" + Visible(id) + ")" : "");
}

std::string Describe(const TransitionWay &way) {
	return Quoted(way.name) + " (" + Visible(way.id) + ")";
}

std::string Join(const std::vector<std::string> &parts, const std::string &last = ", ") {
	std::string out;
	for (size_t i = 0; i < parts.size(); i++) {
		out += (i == 0 ? "" : i + 1 == parts.size() ? last : ", ") + parts[i];
	}
	return out;
}

using Ways = std::vector<const TransitionWay *>;

//! An id goes before a name: ids are unique, so there is always something that chooses.
Ways Named(const Ways &ways, const std::string &id_or_name) {
	Ways found;
	for (auto way : ways) {
		if (way->id == id_or_name) {
			return Ways(1, way);
		}
		if (way->name == id_or_name) {
			found.push_back(way);
		}
	}
	return found;
}

//! Error 14
std::string NoWay(const std::vector<TransitionWay> &ways, const Wish &wish) {
	// The statuses of team-managed projects are their own: two can have one name, and only the ids tell them apart.
	const bool with_ids = !wish.to_name.empty() && std::any_of(ways.begin(), ways.end(), [&](const TransitionWay &way) {
		return way.to_name == wish.to_name;
	});
	std::vector<std::string> reachable;
	for (auto &way : ways) {
		const auto status = Status(way.to_id, way.to_name, with_ids);
		if ((with_ids || way.to_name.empty() || way.to_name != wish.from_name) &&
		    std::find(reachable.begin(), reachable.end(), status) == reachable.end()) {
			reachable.push_back(status);
		}
	}
	const auto start =
	    wish.key + " cannot go from " + Quoted(wish.from_name) + " to " + Status(wish.to_id, wish.to_name, with_ids);
	return reachable.empty() ? start + ": Jira offers this login no transition from there"
	                         : start + " in one step. Its workflow allows now: " + Join(reachable);
}

//! Error 15. `named`: those that the setting names, none or several.
Choice SeveralWays(const Ways &ways, const Ways &named, const Wish &wish) {
	std::vector<std::string> all;
	for (auto way : ways) {
		all.push_back(Describe(*way));
	}
	Choice choice;
	choice.mistake = std::to_string(ways.size()) + " transitions lead " + wish.key + " to " +
	                 Status(ways[0]->to_id, ways[0]->to_name, false) + ": " + Join(all);
	if (!wish.preferred.empty()) {
		choice.mistake += "; jira_transition is " + Quoted(wish.preferred);
		if (!named.empty()) {
			choice.mistake += ", which names " + std::to_string(named.size()) + " of them";
		}
	}
	// By name only if the name brings exactly this way when it comes back, also after it was copied from a screen.
	const auto &offer = *(named.empty() ? ways : named)[0];
	const auto by_name = Named(ways, offer.name);
	const bool usable =
	    !offer.name.empty() && Visible(offer.name) == offer.name && by_name.size() == 1 && by_name[0]->id == offer.id;
	choice.advice =
	    "Choose one: SET jira_transition = " + Quoted(usable ? offer.name : offer.id) + ", then run the UPDATE again";
	return choice;
}

//! The labels of what the screen requires and neither the UPDATE nor the issue has.
std::vector<std::string> MissingFields(const TransitionWay &way, const Wish &wish) {
	std::vector<std::string> missing;
	for (auto &field : way.required) {
		if (wish.sent.count(field) || !wish.no_value.count(field)) {
			continue;
		}
		const auto label = way.on_screen.find(field);
		missing.push_back(Visible(label == way.on_screen.end() || label->second.empty() ? field : label->second));
	}
	return missing;
}

} // namespace

bool ReadWaysOfIssues(const std::string &body, std::map<std::string, std::vector<TransitionWay>> &out,
                      std::string &error) {
	const auto doc = ReadJson(body);
	const auto issues = JsonMember(JsonRoot(doc), "issues");
	if (!yyjson_is_arr(issues)) {
		error = "Jira's transitions came without a list of issues";
		return false;
	}
	std::map<std::string, std::vector<TransitionWay>> read;
	size_t i, n;
	yyjson_val *issue;
	yyjson_arr_foreach(issues, i, n, issue) {
		const auto id = JsonText(issue, "id");
		uint64_t number;
		if (!ParseIssueId(id, number)) {
			error = "Jira's transitions came with an issue that has no usable id";
			return false;
		}
		if (read.count(id)) {
			error = "Jira's transitions of issue " + id + " came twice";
			return false;
		}
		if (!ReadList(JsonMember(issue, "transitions"), "issue " + id, read[id], error)) {
			return false;
		}
	}
	for (auto &entry : read) {
		out[entry.first] = std::move(entry.second);
	}
	return true;
}

bool ReadWays(const std::string &body, std::vector<TransitionWay> &out, std::string &error) {
	const auto doc = ReadJson(body);
	return ReadList(JsonMember(JsonRoot(doc), "transitions"), "an issue", out, error);
}

Choice ChooseWay(const std::vector<TransitionWay> &ways, const Wish &wish) {
	Ways found;
	for (auto &way : ways) {
		const bool leads = wish.to_id.empty() ? way.to_name == wish.to_name : way.to_id == wish.to_id;
		if (leads &&
		    std::none_of(found.begin(), found.end(), [&](const TransitionWay *f) { return f->id == way.id; })) {
			found.push_back(&way);
		}
	}
	Choice choice;
	if (found.empty()) {
		choice.mistake = NoWay(ways, wish);
		return choice;
	}
	if (found.size() > 1) {
		const auto named = wish.preferred.empty() ? Ways() : Named(found, wish.preferred);
		if (named.size() != 1) {
			return SeveralWays(found, named, wish);
		}
		found = named;
	}
	const auto &way = *found[0];
	const auto missing = MissingFields(way, wish);
	if (missing.empty()) {
		choice.way = &way;
	} else {
		choice.mistake = wish.key + " cannot go to " + Status(way.to_id, way.to_name, false) + ": " + Describe(way) +
		                 " needs " + Join(missing, " and ") + ", which this UPDATE does not set";
	}
	return choice;
}

SplitFields Split(const std::vector<SentField> &fields, const TransitionWay *way) {
	SplitFields split;
	for (auto &field : fields) {
		const bool resolution = field.id == "resolution";
		const bool on_screen = way && way->on_screen.count(field.id);
		if (on_screen && (resolution || way->required.count(field.id))) {
			split.transition.push_back(field);
		} else {
			(resolution ? split.after : split.edit).push_back(field);
		}
	}
	return split;
}

} // namespace jira
} // namespace duckdb
