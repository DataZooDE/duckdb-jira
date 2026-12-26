// jira_sync(catalog, table, target := ...): the table function; the run itself is RunSync (docs/design/sync.md).
#include "jira_sync.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb_compat.hpp"

#include "jira_jql.hpp"
#include "jira_register.hpp"

#include <chrono>
#include <stdexcept>

namespace duckdb {
namespace jira {

namespace {

const char *const SYNC = "jira_sync";

[[noreturn]] void Refuse(const string &text) {
	throw InvalidInputException("%s: %s", SYNC, text);
}

//! The call as written. DuckDB 1.5 binds the body of a macro with placeholders, so nothing is judged before the run
//! starts.
struct SyncBind : public TableFunctionData {
	bool named = false; //!< neither the catalog nor the table is NULL
	string catalog;
	SyncOptions options;
};

int64_t Micros(const Value &value) {
	const auto span = IntervalValue::Get(value);
	const auto days = static_cast<double>(span.months) * 30 + span.days;
	const auto micros = days * static_cast<double>(Interval::MICROS_PER_DAY) + static_cast<double>(span.micros);
	const double most = 9e18; // hundreds of thousands of years
	if (micros >= most || micros <= -most) {
		return static_cast<int64_t>(micros < 0 ? -most : most);
	}
	return (int64_t(span.months) * 30 + span.days) * Interval::MICROS_PER_DAY + span.micros;
}

std::vector<std::string> Texts(const Value &list) {
	std::vector<std::string> texts;
	for (auto &item : ListValue::GetChildren(list)) {
		texts.push_back(item.IsNull() ? string() : item.ToString());
	}
	return texts;
}

void ReadOption(SyncOptions &options, const string &name, const Value &value) {
	if (value.IsNull()) { // as if it were not there, but for these two, where it means never
		options.reconcile_scheduled = options.reconcile_scheduled && name != "reconcile_every";
		options.refresh_scheduled = options.refresh_scheduled && name != "refresh_every";
	} else if (name == "target") {
		options.target = value.ToString();
	} else if (name == "query") {
		options.query = value.ToString();
	} else if (name == "fields") {
		options.some_fields = true;
		options.fields = Texts(value);
	} else if (name == "deletes") {
		options.deletes = value.ToString();
	} else if (name == "overlap") {
		options.overlap = Micros(value);
	} else if (name == "reconcile_every") {
		options.reconcile_every = Micros(value);
	} else if (name == "refresh_every") {
		options.refresh_every = Micros(value);
	} else if (name == "full") {
		options.full = BooleanValue::Get(value);
	} else if (name == "max_delete") {
		options.limited = true;
		options.max_delete = BigIntValue::Get(value);
	} else if (name == "accept_empty") {
		options.accept_empty = BooleanValue::Get(value);
	} else if (name == "accept_missing_projects") {
		for (auto &key : Texts(value)) {
			options.accept_missing_projects.push_back(StringUtil::Upper(key));
		}
	}
}

unique_ptr<FunctionData> Bind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                              duckdb_compat::BindNames &names) {
	auto bind = make_uniq<SyncBind>();
	auto &catalog = input.inputs[0];
	auto &table = input.inputs[1];
	bind->named = !catalog.IsNull() && !table.IsNull();
	if (bind->named) {
		bind->catalog = catalog.ToString();
		bind->options.table = table.ToString();
	}
	for (auto &option : input.named_parameters) {
		ReadOption(bind->options, StringUtil::Lower(duckdb_compat::Str(option.first)), option.second);
	}
	duckdb_compat::AssignBindNames(names, {"run_id", "target", "mode", "rows_read", "inserted", "updated", "unchanged",
	                                       "left_query", "deleted", "restored", "deletes_by", "watermark", "duration",
	                                       "conversion_failures", "note"});
	const auto text = LogicalType::VARCHAR, count = LogicalType::BIGINT;
	types = {text,
	         text,
	         text,
	         count,
	         count,
	         count,
	         count,
	         count,
	         count,
	         count,
	         text,
	         LogicalType::TIMESTAMP_TZ,
	         LogicalType::INTERVAL,
	         count,
	         text};
	return std::move(bind);
}

struct SyncState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<GlobalTableFunctionState> Init(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<SyncState>();
}

//! Every mistake that needs no request.
SyncCall Check(ClientContext &context, const SyncBind &bind) {
	if (!context.transaction.IsAutoCommit()) {
		Refuse("jira_sync commits on its own; run it outside BEGIN ... COMMIT");
	}
	if (!bind.named) {
		Refuse("the catalog and the table must not be NULL");
	}
	SyncCall call;
	call.options = bind.options;
	call.options.deletes = StringUtil::Lower(call.options.deletes);
	try {
		call.target = ReadTarget(call.options, duckdb_compat::Str(DatabaseManager::GetDefaultDatabase(context)));
		call.table = CheckOptions(call.options, bind.catalog, call.target);
	} catch (std::invalid_argument &error) {
		Refuse(error.what());
	}
	auto database = Catalog::GetCatalogEntry(context, duckdb_compat::Ident(call.target.db));
	if (!database) {
		Refuse("the database '" + call.target.db + "' of the target is not attached");
	}
	if (database->GetCatalogType() == "jira") {
		Refuse("the target must be a table in a DuckDB database, not in the Jira catalog '" + call.target.db + "'");
	}
	if (!SplitJql(call.options.query).order_by.empty()) {
		Refuse("query must not have an ORDER BY: a table has no order");
	}
	call.attached = AttachedAs(context, bind.catalog);
	return call;
}

void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SyncState>();
	if (state.done) {
		duckdb_compat::SetChildCardinality(output, 0);
		return;
	}
	state.done = true;
	const auto started = std::chrono::steady_clock::now();
	const auto call = Check(context, input.bind_data->Cast<SyncBind>());
	const auto result = RunSync(context, call);
	const auto took = std::chrono::steady_clock::now() - started;
	const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(took).count();

	auto &record = result.record;
	auto &counts = record.counts;
	const vector<Value> row = {Value(record.run_id),
	                           Value(call.target.Text()),
	                           Value(record.mode),
	                           Value::BIGINT(record.rows_read),
	                           Value::BIGINT(counts.inserted),
	                           Value::BIGINT(counts.updated),
	                           Value::BIGINT(counts.unchanged),
	                           Value::BIGINT(counts.left_query),
	                           Value::BIGINT(counts.deleted),
	                           Value::BIGINT(counts.restored),
	                           Value(record.deletes_by),
	                           result.watermark == NO_TIME ? Value(LogicalType::TIMESTAMP_TZ)
	                                                       : Value::TIMESTAMPTZ(timestamp_tz_t(result.watermark)),
	                           Value::INTERVAL(0, 0, micros),
	                           Value::BIGINT(result.conversion_failures),
	                           record.note.empty() ? Value(LogicalType::VARCHAR) : Value(record.note)};
	for (idx_t i = 0; i < row.size(); i++) {
		output.SetValue(i, 0, row[i]);
	}
	duckdb_compat::SetChildCardinality(output, 1);
}

} // namespace

void RegisterSync(ExtensionLoader &loader) {
	TableFunction sync(SYNC, {LogicalType::VARCHAR, LogicalType::VARCHAR}, Scan, Bind, Init);
	const auto names = LogicalType::LIST(LogicalType::VARCHAR);
	const std::vector<std::pair<string, LogicalType>> options = {{"target", LogicalType::VARCHAR},
	                                                             {"query", LogicalType::VARCHAR},
	                                                             {"fields", names},
	                                                             {"deletes", LogicalType::VARCHAR},
	                                                             {"overlap", LogicalType::INTERVAL},
	                                                             {"full", LogicalType::BOOLEAN},
	                                                             {"max_delete", LogicalType::BIGINT},
	                                                             {"reconcile_every", LogicalType::INTERVAL},
	                                                             {"refresh_every", LogicalType::INTERVAL},
	                                                             {"accept_missing_projects", names},
	                                                             {"accept_empty", LogicalType::BOOLEAN}};
	for (auto &option : options) {
		duckdb_compat::AddNamedParameter(sync, option.first, option.second);
	}
	const duckdb::vector<string> parameters {"catalog", "table"};
	duckdb_compat::NameParameters(sync, parameters);
	CreateTableFunctionInfo info(std::move(sync));
	FunctionDescription description;
	description.parameter_names = parameters;
	description.description =
	    "Keeps a copy of issues, comments, worklogs, changelog or links up to date in a table of any attached DuckDB "
	    "database: target := 'db.schema.table'. Each run reads what changed since the last one and commits on its own; "
	    "the state is kept beside the copy, in the schema _jira. query := '<JQL>' and fields := [...] choose what is "
	    "copied.";
	description.examples = {"CALL jira_sync('j', 'issues', target := 'lake.main.issues')"};
	description.categories = {"jira"};
	info.descriptions.push_back(std::move(description));
	loader.RegisterFunction(std::move(info));
}

} // namespace jira
} // namespace duckdb
