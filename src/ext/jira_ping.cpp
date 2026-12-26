// jira_ping(secret): one request, and who the site says is asking.
#include "jira_register.hpp"

#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb_compat.hpp"

#include <chrono>

namespace duckdb {
namespace jira {

void RegisterMock(ExtensionLoader &loader); // jira_mock.cpp

namespace {

struct PingBind : public TableFunctionData {
	string secret;
};

struct PingState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> Bind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                              duckdb_compat::BindNames &names) {
	if (input.inputs[0].IsNull()) {
		throw BinderException("jira_ping needs the name of a secret");
	}
	auto bind = make_uniq<PingBind>();
	bind->secret = input.inputs[0].ToString();
	const auto text = LogicalType::VARCHAR;
	types = {text, text, LogicalType::INTEGER, LogicalType::BOOLEAN, text, text, text, LogicalType::DOUBLE};
	duckdb_compat::AssignBindNames(
	    names, {"site", "deployment", "http_status", "ok", "user_id", "user_name", "time_zone", "latency_ms"});
	return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> Init(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PingState>();
}

void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<PingState>();
	if (state.done) {
		duckdb_compat::SetChildCardinality(output, 0);
		return;
	}
	state.done = true;
	// now and not in Bind: a prepared statement asks with the login that the secret has when it runs
	const auto site = SiteOf(context, input.bind_data->Cast<PingBind>().secret);
	const auto start = std::chrono::steady_clock::now();
	auto answer = site->Ask(context, site->Api().Myself());
	const std::chrono::duration<double, std::milli> took = std::chrono::steady_clock::now() - start;

	// a refused login is what this function is asked about; everything else that is wrong is an error with its text.
	// So is a login without a token: SiteOf and Ask have thrown the reason, as the site was never asked
	const bool ok = answer.status != 401 && answer.status != 403;
	Value id(LogicalType::VARCHAR), name(LogicalType::VARCHAR), zone(LogicalType::VARCHAR);
	if (ok) {
		const auto me = site->ReadMyself(answer);
		id = Value(me.account_id);
		name = Value(me.name);
		zone = Value(me.time_zone);
	}
	const vector<Value> row {Value(site->Login().origin.Base()),
	                         Value("Cloud"),
	                         Value::INTEGER(answer.status),
	                         Value::BOOLEAN(ok),
	                         id,
	                         name,
	                         zone,
	                         Value::DOUBLE(took.count())};
	for (idx_t i = 0; i < row.size(); i++) {
		output.data[i].SetValue(0, row[i]);
	}
	duckdb_compat::SetChildCardinality(output, 1);
}

} // namespace

void RegisterPing(ExtensionLoader &loader) {
	TableFunction function("jira_ping", {LogicalType::VARCHAR}, Scan, Bind, Init);
	duckdb_compat::NameParameters(function, {"secret"});
	CreateTableFunctionInfo info(function);
	FunctionDescription description;
	description.parameter_names = {"secret"};
	description.description =
	    "One request with the login of a TYPE jira secret: who it is and in which time zone; ok is false if the site "
	    "refuses the login. An error if there is no login to ask with.";
	description.examples = {"SELECT ok, user_name FROM jira_ping('j')"};
	description.categories = {"jira"};
	info.descriptions.push_back(std::move(description));
	loader.RegisterFunction(std::move(info));

	RegisterMock(loader);
}

} // namespace jira
} // namespace duckdb
