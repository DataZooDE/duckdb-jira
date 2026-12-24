// jira_describe(catalog, table): the columns of an attached table as Jira knows them.
// jira_refresh_metadata(catalog): reads the list of fields again.
#include "jira_register.hpp"
#include "jira_metadata.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb_compat.hpp"

#include <set>

namespace duckdb {
namespace jira {

//! Defined in jira_metadata.cpp: schema.type of the field of each column, empty where there is none.
const vector<string> &JiraTypesOf(const Metadata &metadata);
//! Defined in jira_catalog.cpp: reads the fields again and rebuilds the catalog's table of issues.
idx_t RefreshCatalog(ClientContext &context, const string &catalog);

namespace {

struct DescribeBind : public TableFunctionData {
	string catalog, table;
};

struct RowsState : public GlobalTableFunctionState {
	vector<vector<Value>> rows;
	idx_t offset = 0;
};

//! Whether a WHERE on this column can be sent to Jira at all (design, 4): texts and documents never, nor a system
//! field that JQL has no clause for.
bool Filterable(const FieldColumn &column) {
	static const std::set<string> clauses {"id",       "key",        "project",     "parent",         "status",
	                                       "issuetype", "priority",   "resolution",  "assignee",       "reporter",
	                                       "creator",   "created",    "updated",     "resolutiondate", "duedate",
	                                       "labels",    "components", "fixVersions", "versions"};
	switch (column.kind) {
	case FieldKind::TEXT:
		return column.field_id == "id" || column.field_id == "key";
	case FieldKind::RICH_TEXT:
	case FieldKind::JSON:
		return false;
	default:
		break;
	}
	if (column.field_id.rfind("customfield_", 0) != 0) {
		return clauses.count(column.field_id) > 0;
	}
	return column.kind != FieldKind::NAMED_LIST; // pickers of versions and components
}

const TableSpec *FixedTable(const string &name) {
	for (auto &spec : FixedTables()) {
		if (StringUtil::CIEquals(spec.name, name)) {
			return &spec;
		}
	}
	return nullptr;
}

unique_ptr<FunctionData> DescribeBindFn(ClientContext &context, TableFunctionBindInput &input,
                                        vector<LogicalType> &types, duckdb_compat::BindNames &names) {
	if (input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw BinderException("jira_describe: the catalog and the table must not be NULL");
	}
	auto bind = make_uniq<DescribeBind>();
	bind->catalog = input.inputs[0].ToString();
	bind->table = input.inputs[1].ToString();
	const auto attached = AttachedAs(context, bind->catalog);
	if (!StringUtil::CIEquals(bind->table, "issues") && !FixedTable(bind->table)) {
		string tables = "issues";
		for (auto &spec : FixedTables()) {
			tables += ", " + spec.name;
		}
		throw CatalogException("jira_describe: '" + attached.name + "' has no table '" + bind->table +
		                       "'. Its tables: " + tables);
	}
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BOOLEAN};
	duckdb_compat::AssignBindNames(
	    names, {"column_name", "label", "field_id", "jira_type", "duckdb_type", "custom", "filterable"});
	return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> DescribeInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<DescribeBind>();
	auto state = make_uniq<RowsState>();
	const auto attached = AttachedAs(context, bind.catalog);
	const Value none(LogicalType::VARCHAR);
	const auto fixed = FixedTable(bind.table);
	if (fixed) {
		for (idx_t i = 0; i < fixed->columns.size(); i++) {
			state->rows.push_back({Value(fixed->columns[i]), none, none, none,
			                       Value(fixed->TypeOf(i, attached.options.rich_text).ToString()), Value::BOOLEAN(false),
			                       Value(LogicalType::BOOLEAN)});
		}
		return std::move(state);
	}
	const auto metadata = MetadataOf(context, *attached.site, attached.options.rich_text);
	auto &jira_types = JiraTypesOf(*metadata);
	for (idx_t i = 0; i < metadata->columns.size(); i++) {
		auto &column = metadata->columns[i];
		state->rows.push_back({Value(column.name), Value(column.label), Value(column.field_id),
		                       jira_types[i].empty() ? none : Value(jira_types[i]),
		                       Value(metadata->types[i].ToString()),
		                       Value::BOOLEAN(column.field_id.rfind("customfield_", 0) == 0),
		                       Value::BOOLEAN(Filterable(column))});
	}
	return std::move(state);
}

void RowsScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<RowsState>();
	idx_t n = 0;
	for (; state.offset < state.rows.size() && n < STANDARD_VECTOR_SIZE; state.offset++, n++) {
		for (idx_t column = 0; column < output.ColumnCount(); column++) {
			output.SetValue(column, n, state.rows[state.offset][column]);
		}
	}
	duckdb_compat::SetChildCardinality(output, n);
}

unique_ptr<FunctionData> RefreshBindFn(ClientContext &context, TableFunctionBindInput &input,
                                       vector<LogicalType> &types, duckdb_compat::BindNames &names) {
	if (input.inputs[0].IsNull()) {
		throw BinderException("jira_refresh_metadata: the catalog must not be NULL");
	}
	auto bind = make_uniq<DescribeBind>();
	bind->catalog = input.inputs[0].ToString();
	AttachedAs(context, bind->catalog);
	types = {LogicalType::VARCHAR, LogicalType::BIGINT};
	duckdb_compat::AssignBindNames(names, {"table_name", "columns"});
	return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> RefreshInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<DescribeBind>();
	auto state = make_uniq<RowsState>();
	const auto columns = RefreshCatalog(context, bind.catalog);
	state->rows.push_back({Value("issues"), Value::BIGINT(static_cast<int64_t>(columns))});
	return std::move(state);
}

void Register(ExtensionLoader &loader, TableFunction function, const duckdb::vector<string> &parameters,
              const string &text, const string &example) {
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

void RegisterDescribe(ExtensionLoader &loader) {
	Register(loader,
	         TableFunction("jira_describe", {LogicalType::VARCHAR, LogicalType::VARCHAR}, RowsScan, DescribeBindFn,
	                       DescribeInit),
	         {"catalog", "table"},
	         "The columns of an attached table: the field and type that Jira has for each, and whether a WHERE on it "
	         "can be sent to Jira.",
	         "SELECT * FROM jira_describe('j', 'issues')");
	Register(loader, TableFunction("jira_refresh_metadata", {LogicalType::VARCHAR}, RowsScan, RefreshBindFn, RefreshInit),
	         {"catalog"},
	         "Reads the site's list of fields again, so that a new or renamed field shows up in the next statement.",
	         "CALL jira_refresh_metadata('j')");
}

} // namespace jira
} // namespace duckdb
