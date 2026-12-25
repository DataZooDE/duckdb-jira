#include "jira_decode.hpp"
#include "jira_register.hpp"

#include <cmath>
#include <cstdlib>
#include <deque>

#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb_compat.hpp"

#include "jira_adf.hpp"
#include "jira_json.hpp"
#include "jira_time.hpp"
#include "jira_utf8.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

const idx_t MAX_LOGGED_FAILURES = 10000;
const size_t MAX_LOGGED_BYTES = 1000; // of a value: 10000 documents of megabytes must not stay in memory

//! One member of an object, as the struct names it and as Jira does.
struct Member {
	const char *name;
	const char *wire;
};

//! The members of the objects of a kind, in the order of the struct. The first is the id.
const vector<Member> &MembersOf(FieldKind kind) {
	static const vector<Member> user {{"id", "accountId"}, {"name", "displayName"}};
	static const vector<Member> named {{"id", "id"}, {"name", "name"}};
	static const vector<Member> option {{"id", "id"}, {"name", "value"}};
	static const vector<Member> project {{"id", "id"}, {"key", "key"}, {"name", "name"}};
	static const vector<Member> issue {{"id", "id"}, {"key", "key"}};
	static const vector<Member> sprint {{"id", "id"}, {"name", "name"}, {"state", "state"}};
	switch (kind) {
	case FieldKind::USER:
	case FieldKind::USER_LIST:
		return user;
	case FieldKind::OPTION:
	case FieldKind::OPTION_LIST:
		return option;
	case FieldKind::PROJECT:
		return project;
	case FieldKind::ISSUE:
		return issue;
	case FieldKind::SPRINT_LIST:
		return sprint;
	default:
		return named; // NAMED, NAMED_LIST, STATUS, ISSUE_TYPE
	}
}

bool IsList(FieldKind kind) {
	return kind == FieldKind::TEXT_LIST || kind == FieldKind::NAMED_LIST || kind == FieldKind::OPTION_LIST ||
	       kind == FieldKind::USER_LIST || kind == FieldKind::SPRINT_LIST;
}

bool IsAbsent(yyjson_val *value) {
	return !value || yyjson_is_null(value);
}

bool IsUtf8(const string &text) {
	for (size_t pos = 0; pos < text.size();) {
		uint32_t code_point;
		if (!NextCodePoint(text, pos, code_point)) {
			return false;
		}
	}
	return true;
}

//! A string that DuckDB can hold.
bool ReadText(yyjson_val *value, string &out) {
	if (!yyjson_is_str(value)) {
		return false;
	}
	out = JsonText(value);
	return IsUtf8(out);
}

//! A member that may be absent; out is NULL then.
bool OptionalText(yyjson_val *value, Value &out) {
	out = Value(LogicalType::VARCHAR);
	if (IsAbsent(value)) {
		return true;
	}
	string text;
	if (!ReadText(value, text)) {
		return false;
	}
	out = Value(std::move(text));
	return true;
}

//! Ids are texts, those of sprints whole numbers. Without one there is nothing to tell the object by.
bool ReadId(yyjson_val *value, Value &out) {
	string id;
	if (yyjson_is_uint(value)) {
		id = std::to_string(yyjson_get_uint(value));
	} else if (!ReadText(value, id) || id.empty()) {
		return false;
	}
	out = Value(std::move(id));
	return true;
}

//! Appends one value per member of the kind.
bool ReadMembers(yyjson_val *object, FieldKind kind, vector<Value> &out) {
	if (!yyjson_is_obj(object)) {
		return false;
	}
	for (auto &member : MembersOf(kind)) {
		auto value = JsonMember(object, member.wire);
		Value read;
		if (out.empty() ? !ReadId(value, read) : !OptionalText(value, read)) {
			return false;
		}
		out.push_back(std::move(read));
	}
	return true;
}

bool ReadStatusCategory(yyjson_val *status, Value &out) {
	auto category = JsonMember(status, "statusCategory");
	if (!IsAbsent(category) && !yyjson_is_obj(category)) {
		return false;
	}
	return OptionalText(JsonMember(category, "key"), out);
}

bool ReadLevel(yyjson_val *type, Value &out) {
	out = Value(LogicalType::INTEGER);
	auto level = JsonMember(type, "hierarchyLevel");
	if (IsAbsent(level)) {
		return true;
	}
	// yyjson keeps numbers without a sign apart from negative ones
	const bool fits =
	    (yyjson_is_uint(level) && yyjson_get_uint(level) <= uint64_t(NumericLimits<int32_t>::Maximum())) ||
	    (yyjson_is_sint(level) && yyjson_get_sint(level) >= NumericLimits<int32_t>::Minimum());
	if (!fits) {
		return false;
	}
	out = Value::INTEGER(static_cast<int32_t>(yyjson_get_sint(level)));
	return true;
}

bool ReadObject(yyjson_val *object, FieldKind kind, const LogicalType &type, Value &out) {
	vector<Value> members;
	if (!ReadMembers(object, kind, members)) {
		return false;
	}
	if (kind == FieldKind::STATUS || kind == FieldKind::ISSUE_TYPE) {
		Value extra;
		if (!(kind == FieldKind::STATUS ? ReadStatusCategory(object, extra) : ReadLevel(object, extra))) {
			return false;
		}
		members.push_back(std::move(extra));
	}
	out = Value::STRUCT(type, std::move(members));
	return true;
}

//! A list of objects as a struct of lists. One element that does not fit spoils all: a shorter list would be wrong.
bool ReadObjects(yyjson_val *array, FieldKind kind, const LogicalType &type, Value &out) {
	if (!IsAbsent(array) && !yyjson_is_arr(array)) {
		return false;
	}
	vector<vector<Value>> columns(MembersOf(kind).size());
	size_t i, n;
	yyjson_val *element;
	yyjson_arr_foreach(array, i, n, element) {
		vector<Value> members;
		if (!ReadMembers(element, kind, members)) {
			return false;
		}
		for (size_t c = 0; c < columns.size(); c++) {
			columns[c].push_back(std::move(members[c]));
		}
	}
	vector<Value> lists;
	for (auto &column : columns) {
		lists.push_back(Value::LIST(LogicalType::VARCHAR, std::move(column)));
	}
	out = Value::STRUCT(type, std::move(lists));
	return true;
}

bool ReadTexts(yyjson_val *array, Value &out) {
	if (!IsAbsent(array) && !yyjson_is_arr(array)) {
		return false;
	}
	vector<Value> texts;
	size_t i, n;
	yyjson_val *element;
	yyjson_arr_foreach(array, i, n, element) {
		string text;
		if (!ReadText(element, text)) {
			return false;
		}
		texts.emplace_back(std::move(text));
	}
	out = Value::LIST(LogicalType::VARCHAR, std::move(texts));
	return true;
}

//! False for texts that are no UTF-8.
bool WriteJson(yyjson_val *value, string &out) {
	size_t size;
	std::unique_ptr<char, void (*)(void *)> written(yyjson_val_write(value, 0, &size), std::free);
	if (!written) {
		return false;
	}
	out.assign(written.get(), size);
	return IsUtf8(out); // the writer copies what a reader let through
}

bool ReadNumber(yyjson_val *value, Value &out) {
	double number;
	if (yyjson_is_num(value)) {
		number = yyjson_get_num(value);
	} else if (yyjson_is_raw(value)) { // beyond 64 bits or a double: the digits
		const string_t digits(yyjson_get_raw(value), static_cast<uint32_t>(yyjson_get_len(value)));
		if (!TryCast::Operation<string_t, double>(digits, number) || !std::isfinite(number)) {
			return false;
		}
	} else {
		return false;
	}
	out = Value::DOUBLE(number);
	return true;
}

//! A document, or a string from a field that holds none.
bool ReadRichText(yyjson_val *value, RichText rich_text, const LogicalType &type, Value &out) {
	const bool document = yyjson_is_obj(value) && JsonText(value, "type") == "doc";
	string json, text;
	if ((!document && !yyjson_is_str(value)) || !WriteJson(value, json)) {
		return false;
	}
	if (rich_text == RichText::ADF) {
		out = Value(std::move(json)).DefaultCastAs(type);
		return true;
	}
	const auto content = JsonMember(value, "content");
	if (document && yyjson_is_arr(content) && yyjson_arr_size(content) == 0) { // an edit to null leaves this (J-131)
		out = Value(type);
		return true;
	}
	if (!AdfToText(json, text)) {
		return false;
	}
	out = Value(std::move(text));
	return true;
}

//! A value that is there and not null; of a list also one that is not.
bool ReadValue(yyjson_val *value, FieldKind kind, RichText rich_text, const LogicalType &type, Value &out) {
	string text;
	switch (kind) {
	case FieldKind::JSON:
		if (!WriteJson(value, text)) {
			return false;
		}
		out = Value(std::move(text)).DefaultCastAs(type);
		return true;
	case FieldKind::TEXT:
		if (!ReadText(value, text)) {
			return false;
		}
		out = Value(std::move(text));
		return true;
	case FieldKind::RICH_TEXT:
		return ReadRichText(value, rich_text, type, out);
	case FieldKind::NUMBER:
		return ReadNumber(value, out);
	case FieldKind::DATE: {
		int32_t days;
		if (!ReadText(value, text) || !ParseDate(text, days)) {
			return false;
		}
		out = Value::DATE(date_t(days));
		return true;
	}
	case FieldKind::TIMESTAMP: {
		int64_t micros;
		if (!ReadText(value, text) || !ParseTimestamp(text, micros)) {
			return false;
		}
		out = Value::TIMESTAMPTZ(timestamp_tz_t(micros));
		return true;
	}
	case FieldKind::TEXT_LIST:
		return ReadTexts(value, out);
	case FieldKind::NAMED_LIST:
	case FieldKind::OPTION_LIST:
	case FieldKind::USER_LIST:
	case FieldKind::SPRINT_LIST:
		return ReadObjects(value, kind, type, out);
	default:
		return ReadObject(value, kind, type, out);
	}
}

// ------------------------------------------------------------------ jira_conversion_failures()

//! The refused values of this connection's scans.
struct ConversionLog : public ClientContextState {
	struct Entry {
		string table, column, id;
		Value value;
		string duckdb_type;
	};
	mutex lock; // scans decode in parallel
	std::deque<Entry> entries;

	static shared_ptr<ConversionLog> Get(ClientContext &context) {
		return context.registered_state->GetOrCreate<ConversionLog>("jira_conversion_log");
	}
};

//! The value as JSON, cut between two characters; NULL if it cannot be written.
Value Logged(yyjson_val *value) {
	string json;
	if (!value || !WriteJson(value, json)) {
		return Value(LogicalType::VARCHAR);
	}
	if (json.size() > MAX_LOGGED_BYTES) {
		size_t end = MAX_LOGGED_BYTES;
		while ((static_cast<unsigned char>(json[end]) & 0xC0) == 0x80) {
			end--;
		}
		json = json.substr(0, end) + "...";
	}
	return Value(std::move(json));
}

struct FailuresState : public GlobalTableFunctionState {
	vector<ConversionLog::Entry> rows;
	idx_t offset = 0;
};

unique_ptr<FunctionData> FailuresBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                                      duckdb_compat::BindNames &names) {
	types = vector<LogicalType>(5, LogicalType::VARCHAR);
	duckdb_compat::AssignBindNames(names, {"table_name", "column_name", "id", "value", "duckdb_type"});
	return make_uniq<TableFunctionData>();
}

unique_ptr<GlobalTableFunctionState> FailuresInit(ClientContext &context, TableFunctionInitInput &) {
	auto state = make_uniq<FailuresState>();
	auto log = ConversionLog::Get(context);
	lock_guard<mutex> guard(log->lock);
	state->rows.assign(log->entries.begin(), log->entries.end());
	return std::move(state);
}

void FailuresScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<FailuresState>();
	idx_t n = 0;
	for (; state.offset < state.rows.size() && n < STANDARD_VECTOR_SIZE; state.offset++, n++) {
		auto &e = state.rows[state.offset];
		output.data[0].SetValue(n, Value(e.table));
		output.data[1].SetValue(n, Value(e.column));
		output.data[2].SetValue(n, Value(e.id));
		output.data[3].SetValue(n, e.value);
		output.data[4].SetValue(n, Value(e.duckdb_type));
	}
	duckdb_compat::SetChildCardinality(output, n);
}

} // namespace

LogicalType TypeOf(FieldKind kind, RichText rich_text) {
	switch (kind) {
	case FieldKind::JSON:
		return LogicalType::JSON();
	case FieldKind::TEXT:
		return LogicalType::VARCHAR;
	case FieldKind::RICH_TEXT:
		return rich_text == RichText::ADF ? LogicalType::JSON() : LogicalType::VARCHAR;
	case FieldKind::NUMBER:
		return LogicalType::DOUBLE;
	case FieldKind::DATE:
		return LogicalType::DATE;
	case FieldKind::TIMESTAMP:
		return LogicalType::TIMESTAMP_TZ;
	case FieldKind::TEXT_LIST:
		return LogicalType::LIST(LogicalType::VARCHAR);
	default:
		break;
	}
	const auto member_type = IsList(kind) ? LogicalType::LIST(LogicalType::VARCHAR) : LogicalType::VARCHAR;
	child_list_t<LogicalType> members;
	for (auto &member : MembersOf(kind)) {
		members.emplace_back(member.name, member_type);
	}
	if (kind == FieldKind::STATUS) {
		members.emplace_back("category", LogicalType::VARCHAR);
	} else if (kind == FieldKind::ISSUE_TYPE) {
		members.emplace_back("level", LogicalType::INTEGER);
	}
	return LogicalType::STRUCT(std::move(members));
}

bool DecodeField(yyjson_val *value, FieldKind kind, RichText rich_text, Vector &out, idx_t row) {
	const auto &type = out.GetType();
	Value decoded(type);
	// A list is never NULL for want of a value: NOT ('x' IN NULL) would drop the row.
	const bool fits = (IsAbsent(value) && !IsList(kind)) || ReadValue(value, kind, rich_text, type, decoded);
	out.SetValue(row, fits ? decoded : Value(type));
	return fits;
}

void RecordConversionFailure(ClientContext &context, const string &table, const string &column, const string &id,
                             yyjson_val *value, const LogicalType &type) {
	ConversionLog::Entry entry {table, column, id, Logged(value), type.ToString()};
	auto log = ConversionLog::Get(context);
	lock_guard<mutex> guard(log->lock);
	if (log->entries.size() >= MAX_LOGGED_FAILURES) {
		log->entries.pop_front();
	}
	log->entries.push_back(std::move(entry));
}

//! jira_conversion_failures().
void RegisterConversionFailures(ExtensionLoader &loader) {
	TableFunction function("jira_conversion_failures", {}, FailuresScan, FailuresBind, FailuresInit);
	CreateTableFunctionInfo info(function);
	FunctionDescription description;
	description.description =
	    "Values from Jira that did not fit their column and were read as NULL, in all scans of this connection so far, "
	    "newest last. The last 10000 are kept.";
	description.examples = {"SELECT column_name, count(*) FROM jira_conversion_failures() GROUP BY ALL"};
	description.categories = {"jira"};
	info.descriptions.push_back(std::move(description));
	loader.RegisterFunction(std::move(info));
}

} // namespace jira
} // namespace duckdb
