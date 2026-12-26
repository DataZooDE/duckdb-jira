// jira_request(catalog, method, path, body := '...', params := MAP {...}): one call of the site's REST API, for what
// has no table. PROJECTS does not bind it; what it may send is decided by jira_request_rules.
//
// A change is sent at once, outside the transaction, by SiteWriter: never over a pooled connection, and never again
// if its answer is lost (docs/design/writes.md, P-17).
#include "jira_register.hpp"

#include "datazoo/http/redactor.hpp"
#include "datazoo/http_duckdb/query.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb_compat.hpp"
#include "utf8proc_wrapper.hpp"

#include "jira_gateway.hpp"
#include "jira_json.hpp"
#include "jira_site_write.hpp"

#include <cstdlib>
#include <mutex>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

const char *const NAME = "jira_request";

struct RequestBind : public TableFunctionData {
	string catalog, method, path, body;
	//! Encoded, without the '?'.
	string query;

	//! What the query with the number \c sent_by got: a scan that DuckDB starts again in it, as in a recursive CTE, is
	//! answered from here and sends nothing.
	mutable std::mutex lock;
	mutable idx_t sent_by = DConstants::INVALID_INDEX;
	mutable shared_ptr<const Response> answer;
	mutable std::exception_ptr failure;

	string Target() const {
		return query.empty() ? path : path + "?" + query;
	}
};

struct RequestState : public GlobalTableFunctionState {
	shared_ptr<const Response> response; //!< shared with the bind data: a body can be large
	bool done = false;
};

[[noreturn]] void RequestError(const string &text) {
	throw BinderException(string(NAME) + ": " + text);
}

//! The catalog, if it may send this request; the texts are those of duckdb-layer.md §12.
Attached CheckAccess(ClientContext &context, const RequestBind &bind) {
	auto attached = AttachedAs(context, bind.catalog);
	Refusing refusing;
	refusing.catalog = attached.name;
	refusing.attach_write = SuggestAttach(attached, attached.name + "_write", Access::WRITABLE);
	refusing.attach_delete = SuggestAttach(attached, attached.name + "_delete", Access::ALLOW_DELETE);
	const auto text = Refusal(attached.options.access, bind.method, bind.path, bind.body, refusing);
	if (!text.empty()) {
		throw BinderException(text);
	}
	return attached;
}

bool IsJson(const string &body) {
	// as DuckDB's json functions read it: a number of any size is fine
	return JsonDoc(yyjson_read(body.data(), body.size(), YYJSON_READ_BIGNUM_AS_RAW), yyjson_doc_free) != nullptr;
}

string CutOff(const RequestBind &bind) {
	return "Jira answered " + bind.method + " " + bind.path +
	       " with JSON that cannot be read: it may have been cut off on the way";
}

//! Sends a change and returns its answer, or throws what became of it. What Jira can have changed is remembered, so
//! that this login sees it at once although the search lags.
Response Change(ClientContext &context, const RequestBind &bind, const shared_ptr<Site> &site, const Request &request) {
	const datazoo::http::QueryCanceller canceller(context);
	SiteWriter writer(context, site); // throws if nothing can be sent
	Response answer;
	auto reply = writer.Write(request, canceller.Get(), false, &answer);
	const auto remember = [&](const string &body) {
		const auto issue = ChangedIssue(bind.method, bind.path, body);
		if (!issue.empty()) {
			site->Recent().Remember({issue}, std::chrono::steady_clock::now());
		}
	};
	const auto clean = site->Redactor();
	if (reply.kind == Reply::Kind::NOT_SENT) {
		if (reply.cancelled) {
			canceller.Check(); // knows why
			throw InterruptException();
		}
		throw IOException(NotSentText(bind.method, clean(bind.path), reply.cause));
	}
	if (reply.kind == Reply::Kind::LOST) {
		remember("");
		throw IOException(LostText(bind.method, clean(bind.path), reply.cause));
	}
	answer.body = std::move(reply.body);
	const auto reason = answer.Header("x-seraph-loginreason");
	const bool login_refused = answer.status == 401 || (!reason.empty() && reason != "OK");
	const auto start = answer.body.find_first_not_of(" \t\r\n");
	// by its body: a 204 has none, whatever type it claims
	const bool html = start != string::npos &&
	                  (answer.body[start] == '<' || answer.Header("content-type").find("html") != string::npos);
	const bool success = answer.status >= 200 && answer.status < 300 && !html && !login_refused;
	if (success) {
		remember(answer.body);
		if (!answer.body.empty() && StringUtil::Contains(answer.Header("content-type"), "json") &&
		    !IsJson(answer.body)) {
			throw IOException(MaybeMade(CutOff(bind)));
		}
		return answer;
	}
	const bool open = MayHaveChanged(answer.status, reply.json, html, login_refused);
	if (open) {
		remember("");
	}
	if (!open && !reply.stop.empty() && KindOf401(answer) != Unauthorized::SCOPE) {
		throw IOException("jira: " + reply.cause); // no new token was to be had, which is not the site's word
	}
	try {
		site->CheckAnswer(request, answer, !open);
	} catch (std::exception &e) {
		const auto text = ErrorData(e).RawMessage();
		throw IOException(open ? MaybeMade(text) : text);
	}
	// an HTML page with a status of success, which CheckAnswer let pass
	throw IOException(MaybeMade("Jira " + std::to_string(answer.status) + " on " + bind.method + " " +
	                            clean(bind.path) + ": the answer is not Jira's"));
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
	const auto query = context.transaction.GetActiveQuery();
	std::lock_guard<std::mutex> guard(bind.lock);
	if (bind.sent_by != query) {
		bind.sent_by = query;
		bind.answer.reset();
		bind.failure = nullptr;
		try {
			// what a reading catalog sends changes nothing; all else is a change
			bind.answer = make_shared_ptr<const Response>(MaySend(Access::READ_ONLY, bind.method, bind.path)
			                                                  ? attached.site->Send(context, request)
			                                                  : Change(context, bind, attached.site, request));
		} catch (...) {
			bind.failure = std::current_exception();
			throw;
		}
	}
	if (bind.failure) {
		std::rethrow_exception(bind.failure);
	}
	auto state = make_uniq<RequestState>();
	state->response = bind.answer;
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

//! The body as it came, or as a JSON string if it is not JSON and does not claim to be.
Value JsonBody(const RequestBind &bind, const Response &response) {
	const auto &body = response.body;
	if (body.empty()) {
		return Value(LogicalType::JSON());
	}
	if (IsJson(body)) {
		return Value(body).DefaultCastAs(LogicalType::JSON());
	}
	if (StringUtil::Contains(response.Header("content-type"), "json")) {
		throw IOException(CutOff(bind));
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
	for (auto &header : state.response->headers) {
		if (header.first != "set-cookie") { // the session's: not data
			keys.emplace_back(Utf8(header.first));
			values.emplace_back(Utf8(header.second));
		}
	}
	output.SetValue(0, 0, Value::INTEGER(state.response->status));
	output.SetValue(1, 0, Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, std::move(keys), std::move(values)));
	output.SetValue(2, 0, JsonBody(input.bind_data->Cast<RequestBind>(), *state.response));
	duckdb_compat::SetChildCardinality(output, 1);
}

InsertionOrderPreservingMap<string> ToString(TableFunctionToStringInput &input) {
	auto &bind = input.bind_data->Cast<RequestBind>();
	InsertionOrderPreservingMap<string> result;
	result["Request"] = bind.method + " " + bind.Target();
	return result;
}

} // namespace

//! DuckDB copies a part of a plan by serializing it, as for a CTE that is used twice, and merges two calls that
//! serialize alike. A call that cannot be serialized is neither: each one written is sent once. DuckDB then keeps such
//! a CTE materialized.
template <class FUNCTION>
void NotCopied(Serializer &, const optional_ptr<FunctionData>, const FUNCTION &) {
	throw NotImplementedException(string(NAME) + " cannot be copied: it would send the request again");
}

template <class FUNCTION>
unique_ptr<FunctionData> NotRead(Deserializer &, FUNCTION &) {
	throw NotImplementedException(string(NAME) + " cannot be read from a serialized plan");
}

void RegisterRequest(ExtensionLoader &loader) {
	TableFunction function(NAME, {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}, Scan, Bind, Init);
	duckdb_compat::AddNamedParameter(function, "body", LogicalType::VARCHAR);
	duckdb_compat::AddNamedParameter(function, "params", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR));
	function.to_string = ToString;
	function.serialize = NotCopied;
	function.deserialize = NotRead;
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
