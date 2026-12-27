// ATTACH '<site>' AS j (TYPE jira, SECRET j, ...): a site as a catalog with one schema, main.
#include "jira_catalog.hpp"
#include "jira_expression.hpp"
#include "jira_gateway.hpp"
#include "jira_issue_scan.hpp"
#include "jira_json.hpp"
#include "jira_login_text.hpp"
#include "jira_metadata.hpp"
#include "jira_names.hpp"
#include "jira_register.hpp"
#include "jira_write.hpp"
#include "jira_write_children.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/storage/database_size.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/storage/table_storage_info.hpp"
#include "duckdb_compat.hpp"

#include <algorithm>
#include <mutex>
#include <set>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

string Quoted(const string &name) {
	return KeywordHelper::RequiresQuotes(name) ? KeywordHelper::WriteQuotedAndEscaped(name, '"') : name;
}

[[noreturn]] void NotSupported(const string &what) {
	throw NotImplementedException(what + " is not supported on an attached Jira site; change the data model in Jira");
}

string NoTables(const string &what) {
	return what + " is not supported on an attached Jira site. To keep a result, create it in a local database, for "
	              "example: CREATE TABLE memory.main.my_copy AS SELECT ...";
}

//! customfield_10035 -> 10035; false for a system field.
bool CustomFieldNumber(const string &field_id, column_t &number) {
	const string prefix = "customfield_";
	if (field_id.rfind(prefix, 0) != 0 || field_id.size() == prefix.size() || field_id.size() > prefix.size() + 15) {
		return false;
	}
	number = 0;
	for (auto i = prefix.size(); i < field_id.size(); i++) {
		if (field_id[i] < '0' || field_id[i] > '9') {
			return false;
		}
		number = number * 10 + static_cast<column_t>(field_id[i] - '0');
	}
	return true;
}

optional_ptr<TableCatalogEntry> EntryOf(const IssueScanBind &bind) {
	return bind.table;
}
optional_ptr<TableCatalogEntry> EntryOf(const FixedTableBind &bind) {
	return bind.entry;
}

template <class BIND>
optional_ptr<TableCatalogEntry> ScannedTable(optional_ptr<const FunctionData> bind_data) {
	return bind_data ? EntryOf(bind_data->Cast<BIND>()) : nullptr;
}

//! The callback takes its input by value on 1.5 and by reference on 2.0.
template <class BIND, class FN>
struct BindInfoThunk;
template <class BIND, class ARG>
struct BindInfoThunk<BIND, BindInfo (*)(ARG)> {
	static BindInfo Call(ARG input) {
		return duckdb_compat::MakeTableBindInfo(*EntryOf(duckdb_compat::GetBindData(input)->template Cast<BIND>()));
	}
};

//! Without it DuckDB does not know the table behind a scan, and has its own words for every UPDATE and DELETE.
template <class BIND>
void NameTable(TableFunction &function) {
	function.get_bind_info = BindInfoThunk<BIND, table_function_get_bind_info_t>::Call;
	duckdb_compat::SetTableEntryGetter(function, ScannedTable<BIND>);
}

//! No index, no constraint, no statistics: what every table of a site has in common.
class SiteTable : public TableCatalogEntry {
public:
	SiteTable(Catalog &catalog, SchemaCatalogEntry &schema, CreateTableInfo &info)
	    : TableCatalogEntry(catalog, schema, info), own_columns(info.columns.Copy()) {
	}
	// Pure in 2.0; a non-virtual member of the base before.
	const ColumnList &GetColumns() const {
		return own_columns;
	}
	unique_ptr<BaseStatistics> GetStatistics(ClientContext &, column_t) override {
		return nullptr;
	}
	TableStorageInfo GetStorageInfo(ClientContext &) override {
		return TableStorageInfo();
	}

private:
	ColumnList own_columns;
};

//! An ATTACH, with the login as its secret holds it now.
Attached Present(ClientContext &context, const Attached &attached) {
	auto present = attached;
	present.site = PresentSite(context, *attached.site);
	return present;
}

class IssuesTable : public SiteTable {
public:
	IssuesTable(Catalog &catalog, SchemaCatalogEntry &schema, CreateTableInfo &info, const Attached &attached_p,
	            shared_ptr<const Metadata> metadata_p)
	    : SiteTable(catalog, schema, info), attached(attached_p), metadata(std::move(metadata_p)) {
	}

	TableFunction GetScanFunction(ClientContext &context, unique_ptr<FunctionData> &bind_data) override {
		auto scan = BindIssues(context, Present(context, attached));
		scan->metadata = metadata; // the column ids of this plan are those of this entry
		scan->table = this;
		bind_data = std::move(scan);
		auto function = IssueScan();
		NameTable<IssueScanBind>(function);
		return function;
	}

	//! rowid (the issue's id), and each custom field also under customfield_N, which SELECT * leaves out.
	virtual_column_map_t GetVirtualColumns() const override {
		virtual_column_map_t columns;
		columns.insert(make_pair(COLUMN_IDENTIFIER_ROW_ID,
		                         TableColumn(duckdb_compat::FunctionName("rowid"), LogicalType::VARCHAR)));
		columns.insert(
		    make_pair(COLUMN_IDENTIFIER_EMPTY, TableColumn(duckdb_compat::FunctionName(""), LogicalType::BOOLEAN)));
		for (idx_t i = 0; i < metadata->columns.size(); i++) {
			auto &field = metadata->columns[i].field_id;
			column_t number;
			if (CustomFieldNumber(field, number)) {
				columns.insert(make_pair(VIRTUAL_COLUMN_START + number,
				                         TableColumn(duckdb_compat::FunctionName(field), metadata->types[i])));
			}
		}
		return columns;
	}
	vector<column_t> GetRowIdColumns() const override {
		return {COLUMN_IDENTIFIER_ROW_ID};
	}

	//! An UPDATE changes only its SET columns: DuckDB's default could turn it into a delete and an insert.
	void BindUpdateConstraints(Binder &, LogicalGet &get, LogicalProjection &projection, LogicalUpdate &update,
	                           ClientContext &) override {
		BindOldTexts(get, projection, update, *metadata);
	}

	WriteTarget Target() const {
		return {attached, metadata};
	}

	//! Whether this entry has the columns of that metadata.
	bool Fits(const Metadata &other) const {
		if (metadata->columns.size() != other.columns.size()) {
			return false;
		}
		for (idx_t i = 0; i < other.columns.size(); i++) {
			auto &mine = metadata->columns[i], &theirs = other.columns[i];
			if (mine.name != theirs.name || mine.field_id != theirs.field_id || mine.kind != theirs.kind) {
				return false;
			}
		}
		return true;
	}

private:
	const Attached attached;
	const shared_ptr<const Metadata> metadata;
};

class FixedSiteTable : public SiteTable {
public:
	FixedSiteTable(Catalog &catalog, SchemaCatalogEntry &schema, CreateTableInfo &info, const Attached &attached_p,
	               const TableSpec &spec_p)
	    : SiteTable(catalog, schema, info), attached(attached_p), spec(spec_p) {
	}
	TableFunction GetScanFunction(ClientContext &context, unique_ptr<FunctionData> &bind_data) override {
		bind_data = spec.bind(context, Present(context, attached));
		bind_data->Cast<FixedTableBind>().entry = this;
		auto function = spec.function();
		NameTable<FixedTableBind>(function);
		return function;
	}
	//! No rowid: its rows cannot be changed.
	virtual_column_map_t GetVirtualColumns() const override {
		virtual_column_map_t columns;
		columns.insert(
		    make_pair(COLUMN_IDENTIFIER_EMPTY, TableColumn(duckdb_compat::FunctionName(""), LogicalType::BOOLEAN)));
		return columns;
	}
	vector<column_t> GetRowIdColumns() const override {
		return {};
	}
	//! DuckDB asks for a rowid right after this.
	void BindUpdateConstraints(Binder &, LogicalGet &, LogicalProjection &, LogicalUpdate &, ClientContext &) override {
	}

private:
	const Attached attached;
	const TableSpec &spec;
};

class JiraSchema : public SchemaCatalogEntry {
public:
	JiraSchema(Catalog &catalog, CreateSchemaInfo &info, const Attached &attached_p)
	    : SchemaCatalogEntry(catalog, info), attached(attached_p) {
		for (auto &spec : FixedTables()) {
			auto table = TableInfo(spec.name);
			if (!spec.comment.empty()) {
				table->comment = Value(spec.comment);
			}
			for (idx_t i = 0; i < spec.columns.size(); i++) {
				table->columns.AddColumn(ColumnDefinition(duckdb_compat::FunctionName(spec.columns[i]),
				                                          spec.TypeOf(i, attached.options.rich_text)));
			}
			fixed[spec.name] = make_uniq<FixedSiteTable>(catalog, *this, *table, attached, spec);
		}
	}

	//! The entry of issues with these columns. Queries may still hold the one before: it lives until DETACH.
	CatalogEntry &Issues(const shared_ptr<const Metadata> &metadata) {
		std::lock_guard<std::mutex> guard(lock);
		if (!issues || !issues->Fits(*metadata)) {
			auto info = TableInfo("issues");
			for (idx_t i = 0; i < metadata->columns.size(); i++) {
				info->columns.AddColumn(
				    ColumnDefinition(duckdb_compat::FunctionName(metadata->columns[i].name), metadata->types[i]));
			}
			if (issues) {
				retired.push_back(std::move(issues));
			}
			issues = make_uniq<IssuesTable>(catalog, *this, *info, attached, metadata);
		}
		return *issues;
	}

	optional_ptr<CatalogEntry> LookupEntry(CatalogTransaction transaction, const EntryLookupInfo &lookup) override {
		if (lookup.GetCatalogType() != CatalogType::TABLE_ENTRY) {
			return nullptr;
		}
		const auto name = StringUtil::Lower(string(lookup.GetEntryName()));
		if (name == "issues" && transaction.context) {
			auto &context = *transaction.context;
			const auto site = PresentSite(context, *attached.site);
			return &Issues(MetadataOf(context, *site, attached.options.rich_text));
		}
		auto found = fixed.find(name);
		return found == fixed.end() ? nullptr : optional_ptr<CatalogEntry>(found->second.get());
	}

	//! Listing asks the site nothing: SHOW TABLES and typo hints of other databases must not depend on it.
	void Scan(ClientContext &, CatalogType type, const std::function<void(CatalogEntry &)> &callback) override {
		Scan(type, callback);
	}
	void Scan(CatalogType type, const std::function<void(CatalogEntry &)> &callback) override {
		if (type != CatalogType::TABLE_ENTRY) {
			return;
		}
		CatalogEntry *current;
		{
			std::lock_guard<std::mutex> guard(lock);
			current = issues.get();
		}
		if (current) {
			callback(*current);
		}
		for (auto &table : fixed) {
			callback(*table.second);
		}
	}

	optional_ptr<CatalogEntry> CreateTable(CatalogTransaction, BoundCreateTableInfo &) override {
		throw NotImplementedException(NoTables("CREATE TABLE"));
	}
	optional_ptr<CatalogEntry> CreateView(CatalogTransaction, CreateViewInfo &) override {
		throw NotImplementedException(NoTables("CREATE VIEW"));
	}
	optional_ptr<CatalogEntry> CreateIndex(CatalogTransaction, CreateIndexInfo &, TableCatalogEntry &) override {
		NotSupported("CREATE INDEX");
	}
	optional_ptr<CatalogEntry> CreateFunction(CatalogTransaction, CreateFunctionInfo &) override {
		NotSupported("CREATE FUNCTION");
	}
	optional_ptr<CatalogEntry> CreateSequence(CatalogTransaction, CreateSequenceInfo &) override {
		NotSupported("CREATE SEQUENCE");
	}
	optional_ptr<CatalogEntry> CreateType(CatalogTransaction, CreateTypeInfo &) override {
		NotSupported("CREATE TYPE");
	}
	// Pure before 2.0 only: no `override`.
	optional_ptr<CatalogEntry> CreateTableFunction(CatalogTransaction, CreateTableFunctionInfo &) {
		NotSupported("CREATE FUNCTION");
	}
	optional_ptr<CatalogEntry> CreateCopyFunction(CatalogTransaction, CreateCopyFunctionInfo &) {
		NotSupported("CREATE FUNCTION");
	}
	optional_ptr<CatalogEntry> CreatePragmaFunction(CatalogTransaction, CreatePragmaFunctionInfo &) {
		NotSupported("CREATE FUNCTION");
	}
	optional_ptr<CatalogEntry> CreateCollation(CatalogTransaction, CreateCollationInfo &) {
		NotSupported("CREATE COLLATION");
	}
	void DropEntry(ClientContext &, DropInfo &) override {
		NotSupported("DROP");
	}
	void Alter(CatalogTransaction, AlterInfo &) override {
		NotSupported("ALTER");
	}

private:
	unique_ptr<CreateTableInfo> TableInfo(const string &name) {
		return make_uniq<CreateTableInfo>(*this, duckdb_compat::FunctionName(name));
	}

	const Attached attached;
	std::mutex lock; // for the entries of issues
	unique_ptr<IssuesTable> issues;
	vector<unique_ptr<IssuesTable>> retired;
	std::map<string, unique_ptr<FixedSiteTable>> fixed;
};

namespace detail {
template <class I>
auto SetMain(I &info, int) -> decltype(info.schema = "main", void()) {
	info.schema = "main";
}
template <class I>
auto SetMain(I &info, long)
    -> decltype(info.SetQualifiedName({{duckdb::Identifier("main")}, duckdb::Identifier()}), void()) {
	info.SetQualifiedName({{duckdb::Identifier("main")}, duckdb::Identifier()});
}
} // namespace detail

//! JSON, or on 1.5, which makes text of it, a list of JSON.
bool IsJson(const LogicalType &type) {
	return type.IsJSONType() || (type.id() == LogicalTypeId::LIST && IsJson(ListType::GetChildType(type)));
}

//! A cast from JSON to the content of uploads reads the document as a tagged union: {"text": "hello"} would arrive as
//! hello, without a word.
void RefuseJsonIn(const Expression &e, const LogicalType &content) {
	const auto inner = shape::CastOf<BoundCastExpression>(e, 0);
	if (inner && duckdb_compat::ReturnType(e) == content && IsJson(duckdb_compat::ReturnType(*inner))) {
		throw BinderException("INSERT uploads: content is JSON, which DuckDB would take apart. Cast it: "
		                      "content::VARCHAR");
	}
	ExpressionIterator::EnumerateChildren(e, [&](const Expression &child) { RefuseJsonIn(child, content); });
}

void RefuseJson(LogicalOperator &op, const LogicalType &content) {
	LogicalOperatorVisitor::EnumerateExpressions(op, [&](unique_ptr<Expression> *e) { RefuseJsonIn(**e, content); });
	for (auto &child : op.children) {
		RefuseJson(*child, content);
	}
}

class JiraCatalog : public Catalog {
public:
	JiraCatalog(AttachedDatabase &db, Attached attached_p, string path_p, shared_ptr<const Metadata> metadata_p)
	    : Catalog(db), attached(std::move(attached_p)), path(std::move(path_p)), first(std::move(metadata_p)) {
	}

	void Initialize(bool) override {
		CreateSchemaInfo info;
		detail::SetMain(info, 0);
		main_schema = make_uniq<JiraSchema>(*this, info, attached);
		main_schema->Issues(first); // for the listings, which ask the site nothing
	}
	JiraSchema &Main() {
		return *main_schema;
	}
	//! As it was attached; the name is the one of now.
	Attached Options() {
		auto options = attached;
		options.name = duckdb_compat::Str(GetName());
		return options;
	}

	string GetCatalogType() override {
		return "jira";
	}
	string GetDBPath() override {
		return path;
	}
	bool InMemory() override {
		return false;
	}
	DatabaseSize GetDatabaseSize(ClientContext &) override {
		return DatabaseSize();
	}
	//! ATTACH OR REPLACE with other options must not keep the old catalog, with its PROJECTS.
	bool HasConflictingAttachOptions(const string &, const duckdb::AttachOptions &) override {
		return true;
	}

	optional_ptr<SchemaCatalogEntry> LookupSchema(CatalogTransaction, const EntryLookupInfo &lookup,
	                                              OnEntryNotFound if_not_found) override {
		if (StringUtil::CIEquals(string(lookup.GetEntryName()), "main")) {
			return main_schema.get();
		}
		if (if_not_found == OnEntryNotFound::RETURN_NULL) {
			return nullptr;
		}
		throw CatalogException("an attached Jira site has one schema, main, not '" + string(lookup.GetEntryName()) +
		                       "'");
	}
	void ScanSchemas(ClientContext &, std::function<void(SchemaCatalogEntry &)> callback) override {
		callback(*main_schema);
	}
	optional_ptr<CatalogEntry> CreateSchema(CatalogTransaction, CreateSchemaInfo &) override {
		NotSupported("CREATE SCHEMA");
	}
	void DropSchema(ClientContext &, DropInfo &) override {
		NotSupported("DROP SCHEMA");
	}
	PhysicalOperator &PlanCreateTableAs(ClientContext &, PhysicalPlanGenerator &, LogicalCreateTable &,
	                                    PhysicalOperator &) override {
		throw NotImplementedException(NoTables("CREATE TABLE"));
	}

	// DuckDB's own way casts the scan's bind data to that of its tables and writes into it.
	unique_ptr<LogicalOperator> BindCreateIndex(Binder &, CreateStatement &, TableCatalogEntry &,
	                                            unique_ptr<LogicalOperator>) override {
		NotSupported("CREATE INDEX");
	}
	unique_ptr<LogicalOperator> BindAlterAddIndex(Binder &, TableCatalogEntry &, unique_ptr<LogicalOperator>,
	                                              unique_ptr<CreateIndexInfo>, unique_ptr<AlterTableInfo>) override {
		NotSupported("ALTER TABLE");
	}

	// DuckDB plans before it looks whether the database is read-only.
	PhysicalOperator &PlanInsert(ClientContext &, PhysicalPlanGenerator &planner, LogicalInsert &op,
	                             optional_ptr<PhysicalOperator> source) override {
		CheckInsert(op);
		if (IsChildTable(op.table)) {
			return PlanChildInsert(planner, op, source, {Options(), nullptr});
		}
		return PlanIssueInsert(planner, op, source, op.table.Cast<IssuesTable>().Target());
	}
	PhysicalOperator &PlanUpdate(ClientContext &, PhysicalPlanGenerator &planner, LogicalUpdate &op,
	                             PhysicalOperator &source) override {
		CheckUpdate(op);
		return PlanIssueUpdate(planner, op, source, op.table.Cast<IssuesTable>().Target());
	}
	PhysicalOperator &PlanDelete(ClientContext &, PhysicalPlanGenerator &planner, LogicalDelete &op,
	                             PhysicalOperator &source) override {
		CheckDelete(op); // but for the WHERE, which can be planned away by now
		return PlanIssueDelete(planner, op, source, op.table.Cast<IssuesTable>().Target());
	}
	PhysicalOperator &PlanMergeInto(ClientContext &, PhysicalPlanGenerator &, LogicalMergeInto &op,
	                                PhysicalOperator &) override {
		RefuseMergeInto(op.table);
	}

	//! What can be refused before DuckDB plans the statement: later it folds a WHERE true away, and fails on its own at
	//! some RETURNING.
	void CheckWrite(LogicalOperator &op) {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_INSERT:
			CheckInsert(op.Cast<LogicalInsert>());
			break;
		case LogicalOperatorType::LOGICAL_UPDATE:
			CheckUpdate(op.Cast<LogicalUpdate>());
			break;
		case LogicalOperatorType::LOGICAL_DELETE:
			CheckDelete(op.Cast<LogicalDelete>());
			// the binder puts the WHERE right above the target and what is joined with it; a filter further down
			// belongs to a USING, and restricts nothing of the target
			if (op.children[0]->type != LogicalOperatorType::LOGICAL_FILTER) {
				throw BinderException("DELETE without WHERE would delete every issue you can see, and Jira cannot "
				                      "restore them; write WHERE true if you mean that");
			}
			BindOldUpdated(op.Cast<LogicalDelete>(),
			               *op.Cast<LogicalDelete>().table.Cast<IssuesTable>().Target().metadata);
			break;
		default:
			RefuseMergeInto(op.Cast<LogicalMergeInto>().table);
		}
	}

private:
	// The access comes last: no ATTACH is offered to who would get the next error with it.
	void CheckInsert(LogicalInsert &op) {
		if (!IsChildTable(op.table) && !dynamic_cast<IssuesTable *>(&op.table)) {
			const auto name = duckdb_compat::Str(op.table.name);
			if (name == "attachments") {
				throw BinderException("INSERT INTO attachments is not supported on an attached Jira site. To attach a "
				                      "file: " +
				                      UploadInto(Options().name));
			}
			throw BinderException("INSERT INTO " + name + " is not supported on an attached Jira site; change " + name +
			                      " in Jira");
		}
		const bool uploads = duckdb_compat::Str(op.table.name) == "uploads";
		if (uploads && op.on_conflict_info.action_type != OnConflictAction::THROW) { // 2.0 makes a MERGE of it
			RefuseMergeInto(op.table);
		}
		if (uploads && op.return_chunk) {
			throw BinderException("RETURNING is not supported on Jira: the files are known after COMMIT. Read them "
			                      "with SELECT id, key FROM jira_last_commit(): id is the file, key its issue");
		}
		if (op.return_chunk) {
			throw BinderException("RETURNING is not supported on Jira: the keys are known after COMMIT. Read them "
			                      "with SELECT key FROM jira_last_commit()");
		}
		CheckWritable();
		if (uploads) {
			RefuseJson(op, op.table.GetColumn(duckdb_compat::Ident("content")).Type());
		}
	}
	[[noreturn]] void RefuseMergeInto(TableCatalogEntry &table) {
		if (duckdb_compat::Str(table.name) != "uploads") {
			RefuseMerge();
		}
		throw BinderException("MERGE and ON CONFLICT are not supported for uploads, as Jira keeps files of the same "
		                      "name. To leave out those that are there, compare with " +
		                      Quoted(Options().name) +
		                      ".attachments by issue_id and filename first: see \"Uploading files\" in the reference");
	}
	static string UploadInto(const string &catalog) {
		return "INSERT INTO " + Quoted(catalog) + ".uploads (issue_key, filename, content)";
	}
	static string DeleteFile(const string &catalog) {
		return "jira_request('" + StringUtil::Replace(catalog, "'", "''") +
		       "', 'DELETE', '/rest/api/3/attachment/<id>') in a catalog with ALLOW_DELETE";
	}
	void CheckUpdate(LogicalUpdate &op) {
		const auto name = duckdb_compat::Str(op.table.name), catalog = Options().name;
		if (name == "attachments") {
			throw BinderException("UPDATE attachments is not supported on an attached Jira site, as Jira cannot change "
			                      "a file. To replace one, delete it with " +
			                      DeleteFile(catalog) + ", then " + UploadInto(catalog));
		}
		if (name == "uploads") {
			throw BinderException("UPDATE uploads is not supported on an attached Jira site, as uploads holds no rows "
			                      "to change. To replace a file of attachments, delete it with " +
			                      DeleteFile(catalog) + ", then " + UploadInto(catalog));
		}
		OnlyIssues("UPDATE", op.table);
		RefuseReturning(op.return_chunk);
		CheckWritable();
	}
	void CheckDelete(LogicalDelete &op) {
		const auto name = duckdb_compat::Str(op.table.name);
		if (name == "attachments") {
			throw BinderException("DELETE FROM attachments is not supported on an attached Jira site. To delete a "
			                      "file: " +
			                      DeleteFile(Options().name));
		}
		if (name == "uploads") {
			throw BinderException("DELETE FROM uploads is not supported on an attached Jira site, as uploads holds no "
			                      "rows to delete. To delete a file of attachments: " +
			                      DeleteFile(Options().name));
		}
		OnlyIssues("DELETE", op.table);
		RefuseReturning(op.return_chunk);
		if (attached.options.access != Access::ALLOW_DELETE) {
			const auto present = Options();
			throw BinderException("'" + present.name +
			                      "' does not allow deletes. To delete issues, attach the site once more: " +
			                      SuggestAttach(present, present.name + "_delete", Access::ALLOW_DELETE));
		}
	}
	static void RefuseReturning(bool returning) {
		if (returning) {
			throw BinderException("RETURNING is not supported on Jira. After COMMIT see jira_last_commit()");
		}
	}
	static void OnlyIssues(const string &statement, TableCatalogEntry &table) {
		const auto name = duckdb_compat::Str(table.name);
		if (IsChildTable(table)) {
			const auto only = "Jira " + name + " can only be inserted here. ";
			if (name == "links") { // Jira has no call that changes a link
				throw BinderException(only + "To change one, delete it and insert it anew: jira_request('<catalog>', "
				                             "'DELETE', '/rest/api/3/issueLink/<id>'), in a catalog with ALLOW_DELETE");
			}
			const string path =
			    "/rest/api/3/issue/<key>/" + string(name == "comments" ? "comment" : "worklog") + "/<id>";
			throw BinderException(only + "Change one with jira_request: PUT " + path +
			                      ", or DELETE it there in a catalog with ALLOW_DELETE");
		}
		if (name != "issues") {
			throw BinderException(statement + " " + name + " is not supported on an attached Jira site; change " +
			                      name + " in Jira");
		}
	}
	void CheckWritable() {
		if (attached.options.access == Access::READ_ONLY) {
			const auto present = Options();
			throw BinderException("'" + present.name +
			                      "' is attached read-only. To change issues, attach the site once "
			                      "more for writing: " +
			                      SuggestAttach(present, present.name + "_write", Access::WRITABLE));
		}
	}

	const Attached attached;
	const string path;
	const shared_ptr<const Metadata> first; // as ATTACH read it
	unique_ptr<JiraSchema> main_schema;
};

JiraCatalog &GetJiraCatalog(ClientContext &context, const string &name) {
	auto &catalog = Catalog::GetCatalog(context, duckdb_compat::Ident(name));
	if (catalog.GetCatalogType() != "jira") {
		throw InvalidInputException("'" + name + "' is not a Jira catalog (ATTACH ... (TYPE jira))");
	}
	return static_cast<JiraCatalog &>(catalog);
}

//! Of the target of a statement that writes; null for all others.
optional_ptr<TableCatalogEntry> Written(LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_UPDATE:
		return &op.Cast<LogicalUpdate>().table;
	case LogicalOperatorType::LOGICAL_DELETE:
		return &op.Cast<LogicalDelete>().table;
	case LogicalOperatorType::LOGICAL_INSERT:
		return &op.Cast<LogicalInsert>().table;
	case LogicalOperatorType::LOGICAL_MERGE_INTO:
		return &op.Cast<LogicalMergeInto>().table;
	default:
		return nullptr;
	}
}

//! Runs after a statement is bound, with or without the optimizer. copies: below a part of COPY FROM DATABASE or EXPORT
//! DATABASE, which read every table: there uploads is an empty one.
void CheckWrites(LogicalOperator &op, bool copies = false) {
	auto table = Written(op);
	if (table && table->ParentCatalog().GetCatalogType() == "jira") {
		static_cast<JiraCatalog &>(table->ParentCatalog()).CheckWrite(op);
	}
	if (op.type == LogicalOperatorType::LOGICAL_GET) {
		table = op.Cast<LogicalGet>().GetTable();
		if (table && table->ParentCatalog().GetCatalogType() == "jira" &&
		    duckdb_compat::Str(table->name) == "uploads") {
			if (!copies) {
				RefuseReading(*table);
			}
			op.Cast<LogicalGet>().bind_data->Cast<UploadBind>().is_empty = true;
		}
	}
	for (auto &child : op.children) {
		// only these two make a UNION of statements
		const bool statement =
		    op.type == LogicalOperatorType::LOGICAL_UNION && (child->type == LogicalOperatorType::LOGICAL_INSERT ||
			                                                  child->type == LogicalOperatorType::LOGICAL_COPY_TO_FILE);
		CheckWrites(*child, copies || statement);
	}
}

// ------------------------------------------------------------------ ATTACH

//! Options of DuckDB itself, which reach the extension too.
bool IsDuckOption(const string &key) {
	static const std::set<string> options {"type",       "default_table",  "hidden",          "recovery_mode",
	                                       "block_size", "row_group_size", "storage_version", "vacuum_rebuild_indexes"};
	return options.count(key) > 0;
}

struct AttachRequest {
	string secret;
	Access access = Access::READ_ONLY;
	bool delete_without_write = false;
	vector<string> projects; // keys as written
	RichText rich_text = RichText::TEXT;
};

vector<string> ProjectKeys(const Value &value) {
	const string mistake = "ATTACH: PROJECTS takes a list of project keys, e.g. PROJECTS ['DEV']; leave it out to see "
	                       "all projects";
	// an empty list or a NULL in it must not mean "all"
	if (value.IsNull() || value.type().id() != LogicalTypeId::LIST || ListValue::GetChildren(value).empty()) {
		throw BinderException(mistake);
	}
	vector<string> keys;
	for (auto &key : ListValue::GetChildren(value)) {
		if (key.IsNull()) {
			throw BinderException(mistake);
		}
		keys.push_back(key.ToString());
	}
	return keys;
}

AttachRequest ParseOptions(const AttachInfo &info, bool read_only) {
	AttachRequest request;
	bool explicit_access = false, allow_delete = false;
	for (auto &option : info.options) {
		const auto key = StringUtil::Lower(option.first);
		if (key == "secret") {
			request.secret = option.second.ToString();
		} else if (key == "allow_delete") {
			allow_delete = BooleanValue::Get(option.second.DefaultCastAs(LogicalType::BOOLEAN));
		} else if (key == "projects") {
			request.projects = ProjectKeys(option.second);
		} else if (key == "rich_text") {
			const auto text = option.second.ToString();
			const auto form = StringUtil::Lower(text);
			if (form != "text" && form != "adf") {
				throw BinderException("ATTACH: RICH_TEXT is 'text' or 'adf', not '" + text + "'");
			}
			request.rich_text = form == "adf" ? RichText::ADF : RichText::TEXT;
		} else if (key == "read_only" || key == "readonly" || key == "read_write" || key == "readwrite" ||
		           key == "access_mode") {
			explicit_access = true;
		} else if (!IsDuckOption(key)) {
			throw BinderException("unknown ATTACH option '" + key +
			                      "' for TYPE jira (known: SECRET, READ_ONLY, ALLOW_DELETE, PROJECTS, RICH_TEXT)");
		}
	}
	// read-only unless the ATTACH says otherwise
	const bool writable = explicit_access && !read_only;
	request.access = allow_delete ? Access::ALLOW_DELETE : writable ? Access::WRITABLE : Access::READ_ONLY;
	request.delete_without_write = allow_delete && !writable;
	return request;
}

//! The path of an ATTACH that names a secret must be its site, or be left out.
bool PathNames(const string &path, const Origin &site) {
	const auto named = ParseAttachPath(path);
	// without a scheme the path names a host; the scheme is the secret's
	return path.find("://") == string::npos ? HostOf(named) == HostOf(site) : named == site;
}

//! Key and id of every project that the login sees.
std::map<string, string> VisibleProjects(ClientContext &context, Site &site) {
	std::map<string, string> projects;
	for (size_t start = 0;;) {
		const auto request = site.Api().List(SiteList::PROJECTS, start);
		const auto answer = site.Send(context, request);
		const auto doc = ReadJson(answer.body);
		const auto values = JsonMember(JsonRoot(doc), "values");
		const auto path = site.Base().Shown(request.target);
		if (!yyjson_is_arr(values)) {
			throw IOException("Jira answered GET " + path + " without a list of projects");
		}
		if (yyjson_arr_size(values) == 0) { // only an empty page ends the list
			if (!site.Proven(answer)) {
				site.ProveLogin(context, answer.Header("x-aaccountid"));
			}
			return projects;
		}
		const auto before = projects.size();
		size_t i, n;
		yyjson_val *project;
		yyjson_arr_foreach(values, i, n, project) {
			const auto key = JsonText(project, "key"), id = JsonText(project, "id");
			uint64_t number;
			if (key.empty() || !ParseIssueId(id, number)) {
				throw IOException("Jira answered GET " + path + " with a project without a key or an id");
			}
			projects[key] = id;
		}
		if (projects.size() == before) {
			throw IOException("Jira brought the same projects twice for GET " + path);
		}
		start += yyjson_arr_size(values);
	}
}

//! Error 6: all keys that the login sees, or of many the closest.
[[noreturn]] void UnknownProject(const string &wanted, const string &secret, const std::map<string, string> &projects) {
	vector<string> keys;
	for (auto &project : projects) {
		keys.push_back(project.first);
	}
	auto text = "ATTACH: project '" + wanted + "' does not exist, or secret '" + secret + "' may not see it. ";
	if (keys.size() <= 10) {
		text += "Projects it can see: " + (keys.empty() ? "none" : StringUtil::Join(keys, ", "));
	} else {
		const auto upper = StringUtil::Upper(wanted);
		std::stable_sort(keys.begin(), keys.end(), [&](const string &a, const string &b) {
			return StringUtil::SimilarityRating(a, upper) > StringUtil::SimilarityRating(b, upper);
		});
		text += "The closest of the " + to_string(keys.size()) + " it can see: " + keys[0] + ", " + keys[1] + ", " +
		        keys[2];
	}
	// a mirror of it finds out at its next run
	throw BinderException(text + ". If it was deleted, leave it out of PROJECTS; a mirror then asks for "
	                             "accept_missing_projects");
}

ProjectScope Scope(ClientContext &context, Site &site, const vector<string> &wanted) {
	ProjectScope scope;
	if (wanted.empty()) {
		return scope;
	}
	const auto projects = VisibleProjects(context, site);
	for (auto &written : wanted) {
		const auto found = std::find_if(projects.begin(), projects.end(), [&](const std::pair<string, string> &p) {
			return StringUtil::CIEquals(p.first, written);
		});
		if (found == projects.end()) {
			UnknownProject(written, site.Login().secret_name, projects);
		}
		if (std::find(scope.keys.begin(), scope.keys.end(), found->first) == scope.keys.end()) {
			scope.keys.push_back(found->first);
			scope.ids.push_back(found->second);
		}
	}
	return scope;
}

unique_ptr<Catalog> Attach(optional_ptr<StorageExtensionInfo>, ClientContext &context, AttachedDatabase &db,
                           const string &name, AttachInfo &info, duckdb::AttachOptions &) {
	const auto request = ParseOptions(info, db.IsReadOnly());
	auto secret = request.secret;
	if (secret.empty()) {
		if (info.path.empty()) {
			throw BinderException("ATTACH needs the site or a secret: ATTACH 'acme.atlassian.net' AS j (TYPE jira), "
			                      "with a secret for it: CREATE SECRET (TYPE jira, SITE 'acme.atlassian.net', EMAIL "
			                      "'...', API_TOKEN '...')");
		}
		secret = FindSecret(context, info.path);
	}
	Attached attached;
	attached.name = name;
	attached.site = SiteOf(context, secret);
	const auto &origin = attached.site->Login().origin;
	if (!info.path.empty() && !PathNames(info.path, origin)) {
		throw BinderException("ATTACH: '" + info.path + "' is not the site of secret '" + secret + "': ATTACH '" +
		                      HostOf(origin) + "' AS " + Quoted(name) + " (TYPE jira, SECRET " + Quoted(secret) + ")");
	}
	if (request.delete_without_write) {
		throw BinderException("ATTACH: ALLOW_DELETE needs READ_ONLY false");
	}
	const auto &login = attached.site->Login();
	if (request.access != Access::READ_ONLY && !MayWrite(login.granted_scope)) {
		throw BinderException(OnlyReads({LoginKindOf(login.provider), login.secret_name, login.granted_scope}));
	}
	attached.options.access = request.access;
	attached.options.rich_text = request.rich_text;
	// a wrong token fails here: later Jira would answer it with "no issues"
	attached.site->Me(context, true);
	const auto metadata = MetadataOf(context, *attached.site, request.rich_text, true);
	attached.options.projects = Scope(context, *attached.site, request.projects);
	if (request.access == Access::READ_ONLY) {
		db.SetReadOnlyDatabase(); // duckdb_databases() says so
	}
	return make_uniq<JiraCatalog>(db, std::move(attached), info.path, metadata);
}

unique_ptr<TransactionManager> CreateTransactions(optional_ptr<StorageExtensionInfo>, AttachedDatabase &db, Catalog &) {
	return MakeTransactionManager(db);
}

class JiraStorage : public StorageExtension {
public:
	JiraStorage() {
		attach = Attach;
		create_transaction_manager = CreateTransactions;
	}
};

} // namespace

Attached AttachedAs(ClientContext &context, const string &catalog) {
	return Present(context, GetJiraCatalog(context, catalog).Options());
}

string SuggestAttach(const Attached &present, const string &name, Access access) {
	auto quoted = [](const string &text) {
		return KeywordHelper::WriteQuotedAndEscaped(text, '\'');
	};
	auto text = "ATTACH " + quoted(HostOf(present.site->Login().origin)) + " AS " + Quoted(name) +
	            " (TYPE jira, SECRET " + Quoted(present.site->Login().secret_name);
	if (access != Access::READ_ONLY) {
		text += ", READ_ONLY false";
	}
	if (access == Access::ALLOW_DELETE) {
		text += ", ALLOW_DELETE true";
	}
	auto &keys = present.options.projects.keys;
	if (!keys.empty()) {
		string list;
		for (auto &key : keys) {
			list += (list.empty() ? "" : ", ") + quoted(key);
		}
		text += ", PROJECTS [" + list + "]";
	}
	if (present.options.rich_text == RichText::ADF) {
		text += ", RICH_TEXT 'adf'";
	}
	return text + ")";
}

//! For jira_refresh_metadata; returns the number of columns.
idx_t RefreshCatalog(ClientContext &context, const string &name) {
	auto &catalog = GetJiraCatalog(context, name);
	const auto attached = Present(context, catalog.Options());
	attached.site->Names().Clear();
	const auto metadata = MetadataOf(context, *attached.site, attached.options.rich_text, true);
	catalog.Main().Issues(metadata);
	return metadata->columns.size();
}

void RegisterCatalog(ExtensionLoader &loader) {
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	StorageExtension::Register(config, "jira", make_shared_ptr<JiraStorage>());
	PlannerExtension checks;
	checks.post_bind_function = [](PlannerExtensionInput &, BoundStatement &statement) {
		if (statement.plan) {
			CheckWrites(*statement.plan);
		}
	};
	PlannerExtension::Register(config, std::move(checks));
}

} // namespace jira
} // namespace duckdb
