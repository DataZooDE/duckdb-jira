// jira_request(catalog, method, path, body := '...', params := MAP {...}): one call of the site's REST API, for what
// has no table. PROJECTS does not bind it; what it may send is decided by jira_request_rules.
#include "jira_register.hpp"

#include "datazoo/http/redactor.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb_compat.hpp"
#include "utf8proc_wrapper.hpp"

#include "jira_json.hpp"

#include <cstdlib>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

const char *const NAME = "jira_request";

struct RequestBind : public TableFunctionData {
	string catalog, method, path, body;
	//! Encoded, without the '?'.
	string query;

	string Target() const {
		return query.empty() ? path : path + "?" + query;
	}
};

struct RequestState : public GlobalTableFunctionState {
	Response response;
	bool done = false;
};

[[noreturn]] void RequestError(const string &text) {
	throw BinderException(string(NAME) + ": " + text);
}

//! The catalog, if it may send this request; the texts are those of duckdb-layer.md §12.
Attached CheckAccess(ClientContext &context, const RequestBind &bind) {
	auto attached = AttachedAs(context, bind.catalog);
	const auto access = attached.options.access;
	if (MaySend(access, bind.method, bind.path)) {
		return attached;
	}
	const auto &name = attached.name;
	if (access == Access::READ_ONLY && MaySend(Access::WRITABLE, bind.method, bind.path)) {
		throw BinderException("'" + name +
		                      "' is attached read-only. To change issues, attach the site once more for "
		                      "writing: " +
		                      SuggestAttach(attached, name + "_write", Access::WRITABLE));
	}
	const auto attach = SuggestAttach(attached, name + "_delete", Access::ALLOW_DELETE);
	if (bind.method == "DELETE") {
		throw BinderException("'" + name +
		                      "' does not allow deletes. To delete issues, attach the site once more: " + attach);
	}
	RequestError(bind.method + " " + bind.path +
	             " can delete or replace records, or is not known to be harmless. It needs a catalog with "
	             "ALLOW_DELETE: " +
	             attach);
}

unique_ptr<FunctionData> Bind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                              duckdb_compat::BindNames &names) {
	for (auto &value : input.inputs) {
		if (value.IsNull()) {
			RequestError("the catalog, the method and the path must not be NULL");
		}
	}
	auto bind = make_uniq<RequestBind>();
	bind->catalog = input.inputs[0].ToString();
	bind->method = StringUtil::Upper(input.inputs[1].ToString());
	bind->path = input.inputs[2].ToString();
	if (bind->method != "GET" && bind->method != "POST" && bind->method != "PUT" && bind->method != "DELETE") {
		RequestError("the method must be GET, POST, PUT or DELETE, not " + bind->method);
	}
	const auto mistake = PathMistake(bind->path);
	if (!mistake.empty()) {
		RequestError(mistake);
	}
	auto body = duckdb_compat::FindNamedParameter(input.named_parameters, "body");
	if (body && !body->IsNull()) {
		if (bind->method == "GET") {
			RequestError("a GET has no body");
		}
		bind->body = body->ToString();
	}
	auto params = duckdb_compat::FindNamedParameter(input.named_parameters, "params");
	if (params && !params->IsNull()) {
		for (auto &entry : ListValue::GetChildren(*params)) {
			auto &pair = StructValue::GetChildren(entry);
			if (pair[1].IsNull()) {
				RequestError("the value of " + pair[0].ToString() + " in params is NULL");
			}
			bind->query += (bind->query.empty() ? "" : "&") + datazoo::http::PercentEncode(pair[0].ToString()) + "=" +
			               datazoo::http::PercentEncode(pair[1].ToString());
		}
	}
	CheckAccess(context, *bind);
	types = {LogicalType::INTEGER, LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR), LogicalType::JSON()};
	duckdb_compat::AssignBindNames(names, {"http_status", "headers", "body"});
	return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> Init(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<RequestBind>();
	// again: a prepared statement may run after the catalog was attached anew with other rights
	auto attached = CheckAccess(context, bind);
	auto request = attached.site->Api().Raw(bind.method, bind.path, bind.body);
	// the path that was checked is the one in the request, as it was written
	if (!bind.query.empty()) {
		request.target += "?" + bind.query;
	}
	auto state = make_uniq<RequestState>();
	state->response = attached.site->Send(context, request);
	return std::move(state);
}

//! Text as it came if it is UTF-8, otherwise read as Latin-1: a value of VARCHAR must be UTF-8.
string Utf8(const string &text) {
	if (Utf8Proc::IsValid(text.c_str(), text.size())) {
		return text;
	}
	string out;
	for (unsigned char c : text) {
		if (c < 0x80) {
			out += static_cast<char>(c);
		} else {
			out += static_cast<char>(0xC0 | (c >> 6));
			out += static_cast<char>(0x80 | (c & 0x3F));
		}
	}
	return out;
}

bool IsJson(const string &body) {
	// as DuckDB's json functions read it: a number of any size is fine
	return JsonDoc(yyjson_read(body.data(), body.size(), YYJSON_READ_BIGNUM_AS_RAW), yyjson_doc_free) != nullptr;
}

	if (StringUtil::Contains(response.Header("content-type"), "json")) {
		throw IOException("Jira answered " + bind.method + " " + bind.path +
		                  " with JSON that cannot be read: it may have been cut off on the way");
	}
//! The body as it came, or as a JSON string if it is not JSON and does not claim to be.
Value JsonBody(const RequestBind &bind, const Response &response) {
	const auto &body = response.body;
	if (body.empty()) {
		return Value(LogicalType::JSON());
	}
	if (IsJson(body)) {
		return Value(body).DefaultCastAs(LogicalType::JSON());
	}
	const auto text = Utf8(body);
	unique_ptr<yyjson_mut_doc, void (*)(yyjson_mut_doc *)> doc(yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free);
	yyjson_mut_doc_set_root(doc.get(), yyjson_mut_strncpy(doc.get(), text.data(), text.size()));
	size_t size;
	unique_ptr<char, void (*)(void *)> written(yyjson_mut_write(doc.get(), 0, &size), std::free);
	return written ? Value(string(written.get(), size)).DefaultCastAs(LogicalType::JSON()) : Value(LogicalType::JSON());
}

void Scan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<RequestState>();
	if (state.done) {
		duckdb_compat::SetChildCardinality(output, 0);
		return;
	}
	state.done = true;
	vector<Value> keys, values;
	for (auto &header : state.response.headers) {
		if (header.first != "set-cookie") { // the session's: not data
			keys.emplace_back(Utf8(header.first));
			values.emplace_back(Utf8(header.second));
		}
	}
	output.SetValue(0, 0, Value::INTEGER(state.response.status));
	output.SetValue(1, 0, Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, std::move(keys), std::move(values)));
	output.SetValue(2, 0, JsonBody(input.bind_data->Cast<RequestBind>(), state.response));
	duckdb_compat::SetChildCardinality(output, 1);
}

InsertionOrderPreservingMap<string> ToString(TableFunctionToStringInput &input) {
	auto &bind = input.bind_data->Cast<RequestBind>();
	InsertionOrderPreservingMap<string> result;
	result["Request"] = bind.method + " " + bind.Target();
	return result;
}

} // namespace

void RegisterRequest(ExtensionLoader &loader) {
	TableFunction function(NAME, {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}, Scan, Bind, Init);
	duckdb_compat::AddNamedParameter(function, "body", LogicalType::VARCHAR);
	duckdb_compat::AddNamedParameter(function, "params", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR));
	function.to_string = ToString;
	duckdb_compat::NameParameters(function, {"catalog", "method", "path"});
	CreateTableFunctionInfo info(std::move(function));
	FunctionDescription description;
	description.parameter_names = {"catalog", "method", "path"};
	description.description =
	    "One call of the site's REST API, answered with http_status, headers and body. A read-only catalog sends only "
	    "what reads, a writable one also what adds or changes one record, everything else needs ALLOW_DELETE. "
	    "PROJECTS does not limit this function.";
	description.examples = {"SELECT body->>'$.deploymentType' FROM jira_request('j', 'GET', '/rest/api/3/serverInfo')"};
	description.categories = {"jira"};
	info.descriptions.push_back(std::move(description));
	loader.RegisterFunction(std::move(info));
}

} // namespace jira
} // namespace duckdb
