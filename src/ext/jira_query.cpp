// jira_query(catalog, jql): the issues that the user's own JQL finds, read by the scan of the issues table.
#include "jira_register.hpp"

#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb_compat.hpp"

#include "datazoo/http/redactor.hpp"

#include "jira_issue_scan.hpp"
#include "jira_jql_check.hpp"
#include "jira_json.hpp"
#include "jira_listing.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

// Jira's strict parser has its say on the user's text alone, before it is put together with anything. What it cannot
// resolve would find nothing or be ignored, without an error. And a text that is JQL by itself cannot close the
// parenthesis that is put around it.
void CheckJql(ClientContext &context, Site &site, const string &function, const string &jql, const JqlParts &parts) {
	if (!parts.where.empty() || !parts.order_by.empty() || !parts.error.empty()) {
		const auto request = site.Api().CheckJql({jql});
		const auto answer = site.Send(context, request);
		const auto doc = ReadJson(answer.body);
		const auto verdict = yyjson_arr_get(JsonMember(JsonRoot(doc), "queries"), 0);
		const auto errors = JsonMember(verdict, "errors");
		string problems;
		size_t i, count;
		yyjson_val *error;
		yyjson_arr_foreach(errors, i, count, error) {
			const auto text = JsonText(error);
			if (!text.empty()) {
				problems += (problems.empty() ? "" : " ") + text;
				problems += string(".?!").find(text.back()) == string::npos ? "." : "";
			}
		}
		if (!problems.empty()) {
			// a server or proxy could repeat what it was sent
			problems = site.ScanOptions(context).redactor->Redact(problems);
			throw BinderException(function + ": Jira cannot read this JQL: " + problems +
			                      " A search would give a wrong result, without an error");
		}
		// a query that was understood comes back with its structure
		if (!JsonMember(verdict, "structure") || (errors && !(yyjson_is_arr(errors) && yyjson_arr_size(errors) == 0))) {
			const string what = " /rest/api/3/jql/parse without a verdict on this JQL";
			throw IOException(function + ": Jira answered " + request.method + what);
		}
	}
	if (!parts.error.empty()) { // Jira takes it, but our reading of its quotes and parentheses does not
		throw BinderException(function + ": this JQL cannot be used: " + parts.error);
	}
}

namespace {

const char *const QUERY = "jira_query";

struct QueryBind : public IssueScanBind {
	string text; //!< the user's JQL, as written
};

unique_ptr<FunctionData> Bind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                              duckdb_compat::BindNames &names) {
	if (input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw BinderException(string(QUERY) + ": the catalog and the JQL must not be NULL");
	}
	auto issues = BindIssues(context, AttachedAs(context, input.inputs[0].ToString()));
	auto bind = make_uniq<QueryBind>();
	bind->attached = issues->attached;
	bind->metadata = issues->metadata;
	bind->text = input.inputs[1].ToString();
	bind->jql = SplitJql(bind->text);
	bind->keep_order = !bind->jql.order_by.empty();
	vector<string> columns;
	for (auto &column : bind->metadata->columns) {
		columns.push_back(column.name);
	}
	types = bind->metadata->types;
	duckdb_compat::AssignBindNames(names, columns);
	return std::move(bind);
}

//! What count(*) reads. Without it DuckDB asks for the first column, and with that for every issue.
virtual_column_map_t VirtualColumns(ClientContext &, optional_ptr<FunctionData>) {
	virtual_column_map_t columns;
	columns.insert(
	    make_pair(COLUMN_IDENTIFIER_EMPTY, TableColumn(duckdb_compat::FunctionName(""), LogicalType::BOOLEAN)));
	return columns;
}

//! Each time the statement runs: it can be an old, prepared one, and what the text names can be gone.
unique_ptr<GlobalTableFunctionState> Init(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<QueryBind>();
	const auto site = PresentSite(context, *bind.attached.site);
	CheckJql(context, *site, QUERY, bind.text, bind.jql);
	static const auto scan_init = IssueScan().init_global; // of the issues table
	return scan_init(context, input);
}

// ------------------------------------------------------------------ jira_approximate_count

const char *const COUNT = "jira_approximate_count";

struct CountBind : public TableFunctionData {
	Attached attached;
	string text;
};

struct CountState : public GlobalTableFunctionState {
	int64_t count = 0;
	bool done = false;
};

unique_ptr<FunctionData> BindCount(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                   duckdb_compat::BindNames &names) {
	if (input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw BinderException(string(COUNT) + ": the catalog and the JQL must not be NULL");
	}
	auto bind = make_uniq<CountBind>();
	bind->attached = AttachedAs(context, input.inputs[0].ToString());
	bind->text = input.inputs[1].ToString();
	types = {LogicalType::BIGINT};
	duckdb_compat::AssignBindNames(names, {"count"});
	return std::move(bind);
}

//! Jira's estimate cannot be told which issues were changed lately, a search can: then its ids are counted.
int64_t CountIds(ClientContext &context, const shared_ptr<Site> &site, const string &jql, const ProjectScope &scope,
                 std::vector<std::string> reconcile) {
	SearchRequest search;
	search.jql = jql;
	search.reconcile = std::move(reconcile);
	site->Me(context); // LoginProof compares with it
	SearchPages pages(site, std::move(search), scope, false);
	int64_t count = 0;
	ListedPage page;
	auto step = datazoo::http::PageStep::MORE;
	while (step != datazoo::http::PageStep::DONE) {
		const auto request = pages.Next(5000);
		auto answer = site->Send(context, request);
		step = pages.Accept(answer, page);
		count += static_cast<int64_t>(page.ids.size());
	}
	return count;
}

unique_ptr<GlobalTableFunctionState> InitCount(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<CountBind>();
	const auto site = PresentSite(context, *bind.attached.site);
	auto parts = SplitJql(bind.text);
	CheckJql(context, *site, COUNT, bind.text, parts);
	parts.order_by.clear();
	std::vector<std::string> conditions;
	const auto projects = bind.attached.options.projects.Condition();
	if (!projects.empty()) {
		conditions.push_back(projects);
	}
	const auto recent = ChangedLately(context, *site);
	if (!recent.empty()) {
		auto state = make_uniq<CountState>();
		state->count =
		    CountIds(context, site, BuildJql(parts, conditions), bind.attached.options.projects, ToReconcile(recent));
		return std::move(state);
	}
	const auto request = site->Api().Count(BuildJql(parts, conditions));
	const auto answer = site->Send(context, request);
	if (!site->Proven(answer)) { // nobody counts 0
		site->ProveLogin(context, answer.Header("x-aaccountid"));
	}
	const auto doc = ReadJson(answer.body);
	const auto count = JsonMember(JsonRoot(doc), "count");
	if (!yyjson_is_uint(count) || yyjson_get_uint(count) > static_cast<uint64_t>(NumericLimits<int64_t>::Maximum())) {
		throw IOException(string(COUNT) + ": Jira answered " + request.method +
		                  " /rest/api/3/search/approximate-count without a count");
	}
	auto state = make_uniq<CountState>();
	state->count = static_cast<int64_t>(yyjson_get_uint(count));
	return std::move(state);
}

void ScanCount(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<CountState>();
	const bool row = !state.done;
	if (row) {
		output.SetValue(0, 0, Value::BIGINT(state.count));
		state.done = true;
	}
	duckdb_compat::SetChildCardinality(output, row ? 1 : 0);
}

void Register(ExtensionLoader &loader, TableFunction function, const string &text, const string &example) {
	const duckdb::vector<string> parameters {"catalog", "jql"};
	duckdb_compat::NameParameters(function, parameters);
	CreateTableFunctionInfo info(std::move(function));
	FunctionDescription description;
	description.parameter_names = parameters;
	description.description = text;
	description.examples = {example};
	description.categories = {"jira"};
	info.descriptions.push_back(std::move(description));
	loader.RegisterFunction(std::move(info));
}

} // namespace

void RegisterQuery(ExtensionLoader &loader) {
	// the scan of the issues table with another name and bind: what it can do, this function can
	auto function = IssueScan();
	// name and arguments, in a way that both DuckDB lines have
	static_cast<SimpleFunction &>(function) =
	    TableFunction(QUERY, {LogicalType::VARCHAR, LogicalType::VARCHAR}, nullptr);
	function.bind = Bind;
	function.init_global = Init;
	function.get_virtual_columns = VirtualColumns;
	Register(loader, std::move(function),
	         "The issues that this JQL finds, with the columns of the issues table and in the order of its ORDER BY. "
	         "Jira checks the text first: what it cannot resolve is an error. Without a condition it means all issues. "
	         "PROJECTS of the catalog and a WHERE clause are added to it.",
	         "SELECT key, summary FROM jira_query('j', 'ORDER BY updated DESC') LIMIT 10");
	Register(loader,
	         TableFunction(COUNT, {LogicalType::VARCHAR, LogicalType::VARCHAR}, ScanCount, BindCount, InitCount),
	         "Jira's estimate of how many issues this JQL finds, within PROJECTS of the catalog. The text is checked "
	         "like that of jira_query.",
	         "SELECT count FROM jira_approximate_count('j', 'statusCategory != Done')");
}

} // namespace jira
} // namespace duckdb
