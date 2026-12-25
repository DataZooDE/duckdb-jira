#include "jira_verify.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <set>

#include "jira_adf.hpp"
#include "jira_json.hpp"
#include "jira_time.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

enum class Result { SAME, OTHER, NOT_KNOWN };

const size_t MAX_DETAIL = 4096;
const size_t MAX_VALUE = 500; //!< of one value in the detail

Result SameIf(bool same) {
	return same ? Result::SAME : Result::OTHER;
}

//! OTHER beats NOT_KNOWN beats SAME.
Result Worst(Result a, Result b) {
	if (a == Result::OTHER || b == Result::OTHER) {
		return Result::OTHER;
	}
	return a == Result::NOT_KNOWN ? a : b;
}

//! ASCII letters only: Jira takes a name in any case and stores its own.
std::string Lower(std::string text) {
	for (auto &c : text) {
		if (c >= 'A' && c <= 'Z') {
			c = static_cast<char>(c - 'A' + 'a');
		}
	}
	return text;
}

//! An id can come as a text or as a number.
bool Scalar(yyjson_val *value, std::string &out) {
	if (yyjson_is_str(value)) {
		out = JsonText(value);
	} else if (yyjson_is_int(value)) {
		out = std::to_string(yyjson_get_sint(value));
	} else {
		return false;
	}
	return true;
}

//! The member of a stored object against a text.
Result Member(yyjson_val *stored, const char *member, const std::string &sent, bool ignore_case) {
	std::string text;
	if (!Scalar(JsonMember(stored, member), text)) {
		return Result::NOT_KNOWN;
	}
	return SameIf(ignore_case ? Lower(text) == Lower(sent) : text == sent);
}

//! What Jira calls the text that a person reads.
const char *ShownMember(FieldKind kind) {
	switch (kind) {
	case FieldKind::USER:
	case FieldKind::USER_LIST:
		return "displayName";
	case FieldKind::PROJECT:
	case FieldKind::ISSUE:
		return "key";
	case FieldKind::OPTION:
	case FieldKind::OPTION_LIST:
		return "value";
	default:
		return "name";
	}
}

//! {"id"|"accountId"|"name"|"value"|"key": ...} against the stored object; `name` is what was written beside an id.
Result Reference(FieldKind kind, yyjson_val *sent, yyjson_val *name, yyjson_val *stored) {
	size_t i, n;
	yyjson_val *key, *value;
	Result result = Result::NOT_KNOWN;
	yyjson_obj_foreach(sent, i, n, key, value) {
		const auto member = JsonText(key);
		const bool exact = member == "id" || member == "accountId";
		result = Member(stored, member.c_str(), JsonText(value), !exact);
	}
	if (name) {
		result = Worst(result, Member(stored, ShownMember(kind), JsonText(name), true));
	}
	return result;
}

//! Both as sets: every value sent is stored, and nothing else is.
Result References(FieldKind kind, yyjson_val *sent, yyjson_val *names, yyjson_val *stored) {
	std::vector<yyjson_val *> elements;
	size_t i, n;
	yyjson_val *value;
	yyjson_arr_foreach(stored, i, n, value) {
		elements.push_back(value);
	}
	std::vector<bool> used(elements.size(), false);
	Result result = Result::SAME;
	yyjson_arr_foreach(sent, i, n, value) {
		Result found = Result::OTHER;
		for (size_t e = 0; e < elements.size(); e++) {
			const auto one = Reference(kind, value, yyjson_arr_get(names, i), elements[e]);
			if (one == Result::SAME) {
				used[e] = true;
				found = one;
			} else if (one == Result::NOT_KNOWN && found == Result::OTHER) {
				found = one;
			}
		}
		result = Worst(result, found);
	}
	if (result == Result::SAME && std::find(used.begin(), used.end(), false) != used.end()) {
		return Result::OTHER;
	}
	return result;
}

bool TextSet(yyjson_val *array, std::set<std::string> &out) {
	size_t i, n;
	yyjson_val *value;
	yyjson_arr_foreach(array, i, n, value) {
		if (!yyjson_is_str(value)) {
			return false;
		}
		out.insert(JsonText(value));
	}
	return true;
}

//! A sprint field holds every sprint the issue was in; NULL takes it out of the open one.
Result Sprint(yyjson_val *sent, yyjson_val *name, yyjson_val *stored) {
	const bool clear = yyjson_is_null(sent);
	Result result = clear ? Result::SAME : Result::OTHER;
	size_t i, n;
	yyjson_val *sprint;
	yyjson_arr_foreach(stored, i, n, sprint) {
		if (clear) {
			const auto state = JsonText(sprint, "state");
			result = Worst(result, state.empty() ? Result::NOT_KNOWN : SameIf(state == "closed"));
			continue;
		}
		std::string wanted, id;
		if (!Scalar(sent, wanted) || !Scalar(JsonMember(sprint, "id"), id)) {
			return Result::NOT_KNOWN;
		}
		if (id == wanted) {
			return name ? Member(sprint, "name", JsonText(name), true) : Result::SAME;
		}
	}
	return result;
}

//! Is what was sent in what is stored? Jira adds members of its own to objects.
Result Contains(yyjson_val *sent, yyjson_val *stored) {
	if (yyjson_is_num(sent)) {
		return SameIf(yyjson_is_num(stored) && yyjson_get_num(sent) == yyjson_get_num(stored));
	}
	if (yyjson_get_type(sent) != yyjson_get_type(stored)) {
		return Result::OTHER;
	}
	Result result = Result::SAME;
	size_t i, n;
	yyjson_val *key, *value;
	if (yyjson_is_obj(sent)) {
		yyjson_obj_foreach(sent, i, n, key, value) {
			auto member = JsonMember(stored, yyjson_get_str(key));
			result = Worst(result, member ? Contains(value, member) : Result::NOT_KNOWN);
		}
	} else if (yyjson_is_arr(sent)) {
		if (yyjson_arr_size(sent) != yyjson_arr_size(stored)) {
			return Result::OTHER;
		}
		yyjson_arr_foreach(sent, i, n, value) {
			result = Worst(result, Contains(value, yyjson_arr_get(stored, i)));
		}
	} else if (yyjson_is_str(sent)) {
		return SameIf(JsonText(sent) == JsonText(stored));
	} else if (yyjson_is_bool(sent)) {
		return SameIf(yyjson_get_bool(sent) == yyjson_get_bool(stored));
	}
	return result;
}

std::string Write(yyjson_val *value) {
	size_t size = 0;
	std::unique_ptr<char, void (*)(void *)> written(yyjson_val_write(value, 0, &size), std::free);
	return written ? std::string(written.get(), size) : std::string("null");
}

//! False if the value is no text: neither a document, nor a string, nor nothing.
bool TextOf(yyjson_val *value, std::string &text) {
	if (yyjson_is_null(value)) {
		text.clear();
		return true;
	}
	return AdfToText(Write(value), text);
}

Result Value(const SentField &field, yyjson_val *sent, yyjson_val *names, yyjson_val *stored) {
	const auto kind = field.kind;
	const bool null = yyjson_is_null(stored);
	if (kind == FieldKind::SPRINT_LIST) {
		return null || yyjson_is_arr(stored) ? Sprint(sent, yyjson_arr_get(names, 0), stored) : Result::NOT_KNOWN;
	}
	const bool list = kind == FieldKind::TEXT_LIST || kind == FieldKind::NAMED_LIST || kind == FieldKind::OPTION_LIST ||
	                  kind == FieldKind::USER_LIST;
	if (list) {
		if (!null && !yyjson_is_arr(stored)) {
			return Result::NOT_KNOWN;
		}
		if (kind != FieldKind::TEXT_LIST) {
			return References(kind, sent, names, stored);
		}
		std::set<std::string> wanted, present;
		if (!TextSet(sent, wanted) || !TextSet(stored, present)) {
			return Result::NOT_KNOWN;
		}
		return SameIf(wanted == present);
	}
	if (kind == FieldKind::RICH_TEXT) {
		std::string wanted, present;
		if (yyjson_is_null(sent) && !null) {
			return TextOf(stored, present) ? SameIf(present.empty()) : Result::OTHER;
		}
		if (!TextOf(sent, wanted) || !TextOf(stored, present)) {
			return Result::NOT_KNOWN;
		}
		return SameIf(wanted == present);
	}
	if (yyjson_is_null(sent)) {
		return SameIf(null || (kind == FieldKind::TEXT && yyjson_is_str(stored) && yyjson_get_len(stored) == 0));
	}
	if (null) {
		return SameIf(kind == FieldKind::TEXT && yyjson_is_str(sent) && yyjson_get_len(sent) == 0);
	}
	switch (kind) {
	case FieldKind::USER:
	case FieldKind::NAMED:
	case FieldKind::OPTION:
	case FieldKind::PROJECT:
	case FieldKind::ISSUE:
	case FieldKind::STATUS:
	case FieldKind::ISSUE_TYPE:
		return Reference(kind, sent, yyjson_arr_get(names, 0), stored);
	case FieldKind::TIMESTAMP: {
		int64_t wanted, present;
		if (!ParseTimestamp(JsonText(sent), wanted) || !ParseTimestamp(JsonText(stored), present)) {
			return Result::NOT_KNOWN;
		}
		return SameIf(FloorDiv(wanted, 1000) == FloorDiv(present, 1000)); // Jira keeps milliseconds
	}
	default:
		return Contains(sent, stored);
	}
}

//! A long value as the start of its text, cut between two characters.
std::string Short(std::string json) {
	if (json.size() <= MAX_VALUE) {
		return json;
	}
	size_t end = MAX_VALUE;
	while (end > 0 && (static_cast<unsigned char>(json[end]) & 0xC0) == 0x80) {
		end--;
	}
	json.resize(end);
	json += "...";
	std::unique_ptr<yyjson_mut_doc, void (*)(yyjson_mut_doc *)> doc(yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free);
	yyjson_mut_doc_set_root(doc.get(), yyjson_mut_strncpy(doc.get(), json.data(), json.size()));
	size_t size = 0;
	std::unique_ptr<char, void (*)(void *)> written(yyjson_mut_write(doc.get(), 0, &size), std::free);
	return written ? std::string(written.get(), size) : std::string("null");
}

std::string Quoted(const std::string &text) {
	std::unique_ptr<yyjson_mut_doc, void (*)(yyjson_mut_doc *)> doc(yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free);
	yyjson_mut_doc_set_root(doc.get(), yyjson_mut_strncpy(doc.get(), text.data(), text.size()));
	size_t size = 0;
	std::unique_ptr<char, void (*)(void *)> written(yyjson_mut_write(doc.get(), 0, &size), std::free);
	return written ? std::string(written.get(), size) : std::string("null");
}

//! Rich text as the text that was compared.
std::string Shown(FieldKind kind, yyjson_val *value) {
	std::string text;
	if (kind == FieldKind::RICH_TEXT && !yyjson_is_null(value) && TextOf(value, text)) {
		return Short(Quoted(text));
	}
	return Short(Write(value));
}

} // namespace

Comparison CompareStored(const std::vector<SentField> &sent, const std::string &issue_json) {
	Comparison out;
	auto issue = ReadJson(issue_json);
	auto fields = JsonMember(JsonRoot(issue), "fields");
	bool unknown = false;
	std::string detail;
	for (auto &field : sent) {
		auto stored = JsonMember(fields, field.id.c_str());
		auto wanted = ReadJson(field.json);
		auto names = ReadJson(field.names);
		auto result = Result::NOT_KNOWN;
		if (stored && JsonRoot(wanted)) {
			result = Value(field, JsonRoot(wanted), JsonRoot(names), stored);
		} else if (!stored && field.kind == FieldKind::ISSUE && yyjson_is_obj(JsonRoot(issue))) {
			result = SameIf(yyjson_is_null(JsonRoot(wanted))); // an issue without a parent has no such member (J-54)
		}
		unknown = unknown || result == Result::NOT_KNOWN;
		if (result != Result::OTHER) {
			continue;
		}
		const auto label = field.label.empty() ? field.id : field.label;
		out.different.push_back(label);
		std::string entry = "{\"field\":" + Short(Quoted(label)) + ",\"sent\":" + Shown(field.kind, JsonRoot(wanted));
		if (!field.names.empty()) {
			entry += ",\"names\":" + Short(field.names);
		}
		entry += ",\"stored\":" + Shown(field.kind, stored) + "}";
		if (detail.size() + entry.size() + 3 <= MAX_DETAIL) { // a comma and the brackets
			detail += (detail.empty() ? "" : ",") + entry;
		}
	}
	if (!out.different.empty()) {
		out.verification = Verification::DIFFERENT;
		out.detail = "[" + detail + "]";
		out.none_stored = out.different.size() == sent.size();
	} else {
		out.verification = unknown ? Verification::UNVERIFIABLE : Verification::MATCHED;
	}
	return out;
}

} // namespace jira
} // namespace duckdb
