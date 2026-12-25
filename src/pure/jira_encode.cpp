#include "jira_encode.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "jira_adf.hpp"
#include "jira_json.hpp"
#include "jira_time.hpp"
#include "jira_utf8.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

using MutDoc = std::unique_ptr<yyjson_mut_doc, void (*)(yyjson_mut_doc *)>;
using Parts = std::vector<WrittenValue::Part>;

MutDoc NewDoc() {
	return MutDoc(yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free);
}

//! Every text in the document is valid UTF-8 and every raw value is JSON: EncodeField saw to it.
std::string Write(yyjson_mut_doc *doc, yyjson_mut_val *root) {
	yyjson_mut_doc_set_root(doc, root);
	size_t size = 0;
	std::unique_ptr<char, void (*)(void *)> written(yyjson_mut_write(doc, 0, &size), std::free);
	return written ? std::string(written.get(), size) : std::string();
}

void Add(yyjson_mut_doc *doc, yyjson_mut_val *object, const std::string &name, yyjson_mut_val *value) {
	yyjson_mut_obj_add(object, yyjson_mut_strncpy(doc, name.data(), name.size()), value);
}

void AddText(yyjson_mut_doc *doc, yyjson_mut_val *object, const char *name, const std::string &text) {
	Add(doc, object, name, yyjson_mut_strncpy(doc, text.data(), text.size()));
}

yyjson_mut_val *Raw(yyjson_mut_doc *doc, const std::string &json) {
	return yyjson_mut_rawncpy(doc, json.data(), json.size());
}

std::string TextJson(const std::string &text) {
	auto doc = NewDoc();
	return Write(doc.get(), yyjson_mut_strncpy(doc.get(), text.data(), text.size()));
}

bool IsUtf8(const std::string &text) {
	for (size_t pos = 0; pos < text.size();) {
		uint32_t cp;
		if (!NextCodePoint(text, pos, cp)) {
			return false;
		}
	}
	return true;
}

bool IsUtf8(const Parts &parts) {
	return std::all_of(parts.begin(), parts.end(), [](const WrittenValue::Part &p) { return IsUtf8(p.text); });
}

bool HasNull(const Parts &parts) {
	return std::any_of(parts.begin(), parts.end(), [](const WrittenValue::Part &p) { return p.null; });
}

bool HasEmpty(const Parts &parts) {
	return std::any_of(parts.begin(), parts.end(), [](const WrittenValue::Part &p) { return p.text.empty(); });
}

bool EmptyText(const WrittenValue::Part &part) {
	return !part.null && part.text.empty();
}

//! Project and parent: `name` of the struct holds the key.
bool HasKey(FieldKind kind) {
	return kind == FieldKind::PROJECT || kind == FieldKind::ISSUE;
}

//! The member that names a value if there is no id.
const char *NameMember(FieldKind kind) {
	switch (kind) {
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

std::string Nothing(const FieldColumn &column) {
	const bool always_there = column.kind == FieldKind::PROJECT || column.kind == FieldKind::ISSUE_TYPE ||
	                          column.kind == FieldKind::STATUS;
	return std::string("the struct has neither id nor ") + (HasKey(column.kind) ? "key" : "name") +
	       " (a subquery that finds nothing gives NULL). Check the lookup" +
	       (always_there ? "" : ", or set " + column.name + " = NULL to clear the field");
}

const char *const HOLE = "the list holds a NULL. Take it out: list_filter(<list>, x -> x IS NOT NULL)";
const char *const ONE_SPRINT = "write the id of one sprint, {'id': ['12']}; the ids are in the table sprints";
//! Jira takes no names of users: the statement looks them up first.
const char *const ACCOUNT = "write {'id': '<account id>'}; the ids are in the table users";

//! {"accountId": ...}, {"id": ...} or {"name": ...}
yyjson_mut_val *Reference(yyjson_mut_doc *doc, FieldKind kind, bool by_id, const std::string &text) {
	auto object = yyjson_mut_obj(doc);
	const bool user = kind == FieldKind::USER || kind == FieldKind::USER_LIST;
	AddText(doc, object, by_id ? (user ? "accountId" : "id") : NameMember(kind), text);
	return object;
}

std::string NamesJson(const Parts &names) {
	auto doc = NewDoc();
	auto array = yyjson_mut_arr(doc.get());
	for (auto &name : names) {
		yyjson_mut_arr_add_strncpy(doc.get(), array, name.text.data(), name.text.size());
	}
	return Write(doc.get(), array);
}

bool EncodeOne(const FieldColumn &column, const WrittenValue &value, SentField &out, std::string &mistake) {
	const bool no_id = value.id.null, no_name = value.name.null;
	if ((no_id && no_name) || EmptyText(value.id) || EmptyText(value.name)) {
		mistake = Nothing(column);
		return false;
	}
	if (no_id && column.kind == FieldKind::USER) {
		mistake = ACCOUNT;
		return false;
	}
	auto doc = NewDoc();
	out.json =
	    Write(doc.get(), Reference(doc.get(), column.kind, !no_id, no_id ? value.name.text : value.id.text));
	if (!no_id && !no_name) {
		out.names = NamesJson(Parts {value.name});
	}
	return true;
}

//! "{'name': ['Pump', 'API']}"
std::string SqlStruct(const char *member, const Parts &parts) {
	std::string out = std::string("{'") + member + "': [";
	for (size_t i = 0; i < parts.size(); i++) {
		out += i == 0 ? "'" : ", '";
		for (char c : parts[i].text) {
			out += c;
			if (c == '\'') {
				out += c;
			}
		}
		out += "'";
	}
	return out + "]}";
}

std::string Count(size_t n) {
	return std::to_string(n) + (n == 1 ? " value" : " values");
}

bool EncodeMany(const FieldColumn &column, const WrittenValue &value, SentField &out, std::string &mistake) {
	if (value.ids_null && value.names_null) {
		mistake = Nothing(column);
		return false;
	}
	const Parts none;
	const auto &ids = value.ids_null ? none : value.ids;
	const auto &names = value.names_null ? none : value.names;
	if (HasNull(ids) || HasNull(names)) {
		mistake = HOLE;
		return false;
	}
	if (column.kind == FieldKind::SPRINT_LIST) {
		// a number as JSON writes it: digits, no leading zero
		const bool one = ids.size() == 1 && (value.names_null || names.size() == 1) && !ids[0].text.empty() &&
		                 ids[0].text.size() < 19 && ids[0].text[0] != '0' &&
		                 ids[0].text.find_first_not_of("0123456789") == std::string::npos;
		if (!one) {
			mistake = ONE_SPRINT;
			return false;
		}
		out.json = ids[0].text;
		out.names = value.names_null ? "" : NamesJson(names);
		return true;
	}
	if (HasEmpty(ids) || HasEmpty(names)) {
		mistake = Nothing(column);
		return false;
	}
	if (!value.ids_null && !value.names_null && ids.size() != names.size()) {
		const bool more_names = names.size() > ids.size();
		mistake = "id has " + Count(ids.size()) + " and name has " + std::to_string(names.size()) +
		          ". Write one of them: " + SqlStruct(more_names ? "name" : "id", more_names ? names : ids);
		return false;
	}
	if (value.ids_null && column.kind == FieldKind::USER_LIST) {
		mistake = ACCOUNT;
		return false;
	}
	const auto &sent = value.ids_null ? names : ids;
	auto doc = NewDoc();
	auto array = yyjson_mut_arr(doc.get());
	for (auto &part : sent) {
		yyjson_mut_arr_append(array, Reference(doc.get(), column.kind, !value.ids_null, part.text));
	}
	out.json = Write(doc.get(), array);
	if (!value.ids_null && !value.names_null && !names.empty()) {
		out.names = NamesJson(names);
	}
	return true;
}

bool EncodeTexts(const WrittenValue &value, SentField &out, std::string &mistake) {
	const Parts none;
	const auto &texts = value.texts_null ? none : value.texts;
	if (HasNull(texts)) {
		mistake = HOLE;
		return false;
	}
	out.json = NamesJson(texts);
	return true;
}

bool EncodeScalar(const FieldColumn &column, const std::string &text, bool is_document, SentField &out,
                  std::string &mistake) {
	switch (column.kind) {
	case FieldKind::TEXT:
		out.json = TextJson(text);
		return true;
	case FieldKind::RICH_TEXT:
		if (!is_document) {
			return TextToAdf(text, out.json); // the text is UTF-8 already
		} else {
			auto doc = ReadJson(text);
			if (JsonText(JsonRoot(doc), "type") != "doc") {
				mistake = "the value is not an Atlassian document ({\"type\": \"doc\", ...})";
				return false;
			}
		}
		break;
	case FieldKind::NUMBER: {
		auto doc = ReadJson(text); // refuses nan and inf
		if (!yyjson_is_num(JsonRoot(doc))) {
			mistake = "'" + text + "' is not a number that Jira takes";
			return false;
		}
		break;
	}
	case FieldKind::DATE: {
		int32_t days;
		if (!ParseDate(text, days)) {
			mistake = "'" + text + "' is not a date that Jira takes";
			return false;
		}
		out.json = TextJson(text);
		return true;
	}
	case FieldKind::TIMESTAMP: {
		int64_t micros;
		if (!ParseTimestamp(text, micros)) {
			mistake = "'" + text + "' is not a time that Jira takes";
			return false;
		}
		out.json = TextJson(text);
		return true;
	}
	default: {
		auto doc = ReadJson(text);
		if (!JsonRoot(doc)) {
			mistake = "the value is not JSON";
			return false;
		}
		break;
	}
	}
	out.json = text;
	return true;
}

bool Encode(const FieldColumn &column, const WrittenValue &value, bool is_document, SentField &out,
            std::string &mistake) {
	const bool list = column.kind == FieldKind::TEXT_LIST || column.kind == FieldKind::NAMED_LIST ||
	                  column.kind == FieldKind::OPTION_LIST || column.kind == FieldKind::USER_LIST;
	if (value.null) {
		out.json = list ? "[]" : "null";
		return true;
	}
	if (!IsUtf8(value.text.text) || !IsUtf8(value.id.text) || !IsUtf8(value.name.text) || !IsUtf8(value.texts) ||
	    !IsUtf8(value.ids) || !IsUtf8(value.names)) {
		mistake = "the text is not valid UTF-8";
		return false;
	}
	switch (column.kind) {
	case FieldKind::USER:
	case FieldKind::NAMED:
	case FieldKind::OPTION:
	case FieldKind::PROJECT:
	case FieldKind::ISSUE:
	case FieldKind::STATUS:
	case FieldKind::ISSUE_TYPE:
		return EncodeOne(column, value, out, mistake);
	case FieldKind::NAMED_LIST:
	case FieldKind::OPTION_LIST:
	case FieldKind::USER_LIST:
	case FieldKind::SPRINT_LIST:
		return EncodeMany(column, value, out, mistake);
	case FieldKind::TEXT_LIST:
		return EncodeTexts(value, out, mistake);
	default:
		return EncodeScalar(column, value.text.text, is_document, out, mistake);
	}
}

yyjson_mut_val *FieldsObject(yyjson_mut_doc *doc, const std::vector<SentField> &fields) {
	auto object = yyjson_mut_obj(doc);
	for (auto &field : fields) {
		Add(doc, object, field.id, Raw(doc, field.json));
	}
	return object;
}

yyjson_mut_val *MarkerObject(yyjson_mut_doc *doc, const std::string &commit_id, size_t seq) {
	auto object = yyjson_mut_obj(doc);
	AddText(doc, object, "commit", commit_id);
	yyjson_mut_obj_add_uint(doc, object, "row", seq);
	return object;
}

void AddProperties(yyjson_mut_doc *doc, yyjson_mut_val *object, const std::string &commit_id, size_t seq) {
	auto property = yyjson_mut_arr_add_obj(doc, yyjson_mut_obj_add_arr(doc, object, "properties"));
	yyjson_mut_obj_add_str(doc, property, "key", MARKER_KEY);
	yyjson_mut_obj_add_val(doc, property, "value", MarkerObject(doc, commit_id, seq));
}

//! A comment or worklog: its fields are the members of the request.
std::string BodyOfChild(const StagedChange &change, const std::string &commit_id) {
	auto doc = NewDoc();
	auto root = FieldsObject(doc.get(), change.fields);
	AddProperties(doc.get(), root, commit_id, change.seq);
	return Write(doc.get(), root);
}

} // namespace

bool EncodeField(const FieldColumn &column, const WrittenValue &value, bool is_document, SentField &out,
                 std::string &mistake) {
	SentField field;
	field.id = column.field_id;
	field.label = column.label;
	field.kind = column.kind;
	if (!Encode(column, value, is_document, field, mistake)) {
		return false;
	}
	out = std::move(field);
	return true;
}

std::string ColumnMistake(const FieldColumn &column, bool insert) {
	static const char *const set_by_jira[] = {"id",
	                                          "key",
	                                          "issuekey",
	                                          "created",
	                                          "updated",
	                                          "resolutiondate",
	                                          "creator",
	                                          "statuscategorychangedate",
	                                          "lastViewed",
	                                          "subtasks",
	                                          "issuelinks",
	                                          "attachment",
	                                          "thumbnail",
	                                          "votes",
	                                          "watches",
	                                          "timespent",
	                                          "timeestimate",
	                                          "timeoriginalestimate",
	                                          "aggregatetimespent",
	                                          "aggregatetimeestimate",
	                                          "aggregatetimeoriginalestimate",
	                                          "progress",
	                                          "aggregateprogress",
	                                          "workratio"};
	for (auto id : set_by_jira) {
		if (column.field_id == id) {
			return "Jira sets this column itself";
		}
	}
	if (!insert && column.field_id == "project") {
		return "moving an issue is not supported; move it in Jira";
	}
	if (insert && column.field_id == "status") {
		return "a new issue starts in the first status of its workflow. Leave status out and UPDATE it after COMMIT";
	}
	return "";
}

const char *const MARKER_KEY = "duckdb-jira";

std::string Marker(const std::string &commit_id, size_t seq) {
	auto doc = NewDoc();
	return Write(doc.get(), MarkerObject(doc.get(), commit_id, seq));
}

bool ReadMarker(const std::string &json, std::string &commit_id, size_t &seq) {
	auto doc = ReadJson(json);
	const auto commit = JsonText(JsonRoot(doc), "commit");
	auto row = JsonMember(JsonRoot(doc), "row");
	if (commit.empty() || !yyjson_is_uint(row) || yyjson_get_uint(row) == 0) {
		return false;
	}
	commit_id = commit;
	seq = static_cast<size_t>(yyjson_get_uint(row));
	return true;
}

std::string BodyOfCreates(const std::vector<const StagedChange *> &changes, const std::string &commit_id) {
	auto doc = NewDoc();
	auto root = yyjson_mut_obj(doc.get());
	auto issues = yyjson_mut_obj_add_arr(doc.get(), root, "issueUpdates");
	for (auto change : changes) {
		auto issue = yyjson_mut_arr_add_obj(doc.get(), issues);
		yyjson_mut_obj_add_val(doc.get(), issue, "fields", FieldsObject(doc.get(), change->fields));
		AddProperties(doc.get(), issue, commit_id, change->seq);
	}
	return Write(doc.get(), root);
}

std::string BodyOfEdit(const StagedChange &change) {
	auto doc = NewDoc();
	auto root = yyjson_mut_obj(doc.get());
	yyjson_mut_obj_add_val(doc.get(), root, "fields", FieldsObject(doc.get(), change.fields));
	return Write(doc.get(), root);
}

std::string BodyOfTransition(const StagedChange &change) {
	auto doc = NewDoc();
	auto root = yyjson_mut_obj(doc.get());
	auto transition = yyjson_mut_obj_add_obj(doc.get(), root, "transition");
	AddText(doc.get(), transition, "id", change.transition_id);
	if (!change.fields.empty()) {
		yyjson_mut_obj_add_val(doc.get(), root, "fields", FieldsObject(doc.get(), change.fields));
	}
	return Write(doc.get(), root);
}

std::string BodyOfComment(const StagedChange &change, const std::string &commit_id) {
	return BodyOfChild(change, commit_id);
}

std::string BodyOfWorklog(const StagedChange &change, const std::string &commit_id) {
	return BodyOfChild(change, commit_id);
}

std::string BodyOfLink(const StagedChange &change) {
	auto doc = NewDoc();
	auto root = yyjson_mut_obj(doc.get());
	AddText(doc.get(), yyjson_mut_obj_add_obj(doc.get(), root, "type"), "name", change.link_type);
	// Jira's inwardIssue is the one that then "blocks": the one with the outward phrase (J-53)
	const auto &source = change.link_outward ? change.issue_id : change.linked_id;
	const auto &target = change.link_outward ? change.linked_id : change.issue_id;
	AddText(doc.get(), yyjson_mut_obj_add_obj(doc.get(), root, "inwardIssue"), "id", source);
	AddText(doc.get(), yyjson_mut_obj_add_obj(doc.get(), root, "outwardIssue"), "id", target);
	return Write(doc.get(), root);
}

} // namespace jira
} // namespace duckdb
