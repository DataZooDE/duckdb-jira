// The table uploads: it only takes INSERT (jira_write_children.cpp), and here is what the catalog shows of it.
#include "jira_register.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb_compat.hpp"

namespace duckdb {
namespace jira {

namespace {

//! Every plan with a scan of uploads is refused after it is bound: a DESCRIBE binds one too, and must work. This is for
//! a plan that got around that.
unique_ptr<GlobalTableFunctionState> Init(ClientContext &, TableFunctionInitInput &input) {
	RefuseReading(*input.bind_data->Cast<FixedTableBind>().entry);
	throw InternalException("jira: a scan of uploads without its table");
}

void Scan(ClientContext &, TableFunctionInput &, DataChunk &) {
}

} // namespace

void RefuseReading(const TableCatalogEntry &table) {
	if (duckdb_compat::Str(table.name) != "uploads") {
		return;
	}
	const auto catalog = StringUtil::Replace(duckdb_compat::Str(table.ParentCatalog().GetName()), "'", "''");
	throw BinderException("uploads only takes INSERT. The files are in attachments, their bytes in "
	                      "jira_attachment_content('" +
	                      catalog + "', '<issue key>')");
}

void AddUploadTable(vector<TableSpec> &out) {
	TableSpec spec;
	spec.name = "uploads";
	spec.comment = "Takes INSERT only: each row is a new file for an issue, sent at COMMIT. The files that are there: "
	               "attachments; their bytes: jira_attachment_content()";
	// one column for both, so that nothing has to be guessed: a cast to BLOB changes some texts
	child_list_t<LogicalType> content;
	content.emplace_back("text", LogicalType::VARCHAR);
	content.emplace_back("bytes", LogicalType::BLOB);
	spec.columns = {"issue_id", "issue_key", "filename", "mime_type", "content"};
	spec.types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	              LogicalType::UNION(std::move(content))};
	spec.bind = [](ClientContext &, const Attached &) -> unique_ptr<FunctionData> {
		return make_uniq<FixedTableBind>();
	};
	spec.function = [] {
		return TableFunction(duckdb_compat::FunctionName("jira_uploads"), {}, Scan, nullptr, Init);
	};
	out.push_back(std::move(spec));
}

} // namespace jira
} // namespace duckdb
