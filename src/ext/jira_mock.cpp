// jira_mock(method, path[, body]): the control endpoints of the test mock from SQL. Only there if JIRA_MOCK_URL is set
// when the extension loads; it reaches nothing but /__mock/ at that address, which must be on this computer. Not
// stopped by enable_external_access: with it a test looks into the mock's log to see that nothing else was sent.
#include "datazoo/http/httplib_transport.hpp"

#include "duckdb.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb_compat.hpp"

#include <cstdlib>

namespace duckdb {
namespace jira {

namespace http = datazoo::http;

void RegisterMock(ExtensionLoader &loader);

namespace {

string MockUrl() {
	const auto url = std::getenv("JIRA_MOCK_URL");
	const string text = url ? url : "";
	return text.rfind("http://127.0.0.1:", 0) == 0 ? text : string();
}

string Call(const string &method, const string &path, const string &body) {
	if (path.rfind("/__mock/", 0) != 0) {
		throw InvalidInputException("jira_mock only reaches /__mock/");
	}
	auto request = http::Request::Make(method, http::ParseUrl(MockUrl() + path));
	if (!body.empty()) {
		request.body = body;
		request.content_type = "application/json";
	}
	http::HttplibTransport transport({});
	const auto attempt = transport.Open(request.origin)->Send(request, {}, http::Canceller());
	if (!attempt.Answered()) {
		throw IOException("jira_mock: " + attempt.error);
	}
	if (attempt.response.status != 200) {
		throw IOException("jira_mock: " + std::to_string(attempt.response.status) + " " + attempt.response.body);
	}
	return attempt.response.body;
}

void Run(DataChunk &args, ExpressionState &, Vector &result) {
	for (idx_t i = 0; i < args.size(); i++) {
		const auto body = args.ColumnCount() > 2 ? args.GetValue(2, i).ToString() : string();
		result.SetValue(i, Value(Call(args.GetValue(0, i).ToString(), args.GetValue(1, i).ToString(), body)));
	}
}

} // namespace

void RegisterMock(ExtensionLoader &loader) {
	if (MockUrl().empty()) {
		return;
	}
	ScalarFunctionSet set("jira_mock");
	const auto text = LogicalType::VARCHAR;
	for (auto &arguments : {vector<LogicalType> {text, text}, vector<LogicalType> {text, text, text}}) {
		ScalarFunction function(arguments, text, Run);
		duckdb_compat::SetStability(function, FunctionStability::VOLATILE);
		duckdb_compat::SetFallible(function);
		set.AddFunction(function);
	}
	loader.RegisterFunction(set);
}

} // namespace jira
} // namespace duckdb
