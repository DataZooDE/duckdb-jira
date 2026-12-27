// What a statement stages, and the transaction that keeps it until COMMIT (docs/design/writes.md).
#include "jira_write.hpp"

#include "jira_names.hpp"
#include "jira_time.hpp"

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb_compat.hpp"

#include <algorithm>
#include <map>

namespace duckdb {
namespace jira {

namespace {

idx_t Limit(ClientContext &context, const char *name) {
	Value value;
	duckdb_compat::TryGetContextSetting(context, name, value);
	return static_cast<idx_t>(value.GetValue<int64_t>()); // the settings refuse NULL and what is below 1
}

void CheckBytes(idx_t bytes) {
	if (bytes > MAX_STAGED_BYTES + BESIDE_CONTENT) { // so that one file can have all of it
		throw InvalidInputException(
		    "This transaction would send more than 256 MB of values to Jira: COMMIT it in parts");
	}
}

idx_t BytesOf(const StagedChange &change) {
	auto bytes = sizeof(change) + change.summary.size() + change.filename.size() + change.media_type.size();
	bytes += change.content ? change.content->bytes.size() : 0;
	for (auto &field : change.fields) {
		bytes += sizeof(field) + field.id.size() + field.label.size() + field.json.size() + field.names.size();
	}
	for (auto &text : change.seen.rich_text) {
		bytes += text.first.size() + text.second.size();
	}
	return bytes;
}

} // namespace

// ------------------------------------------------------------------ the transaction

JiraTransaction::JiraTransaction(TransactionManager &manager, ClientContext &context) : Transaction(manager, context) {
}

namespace {

class JiraTransactionManager : public TransactionManager {
public:
	explicit JiraTransactionManager(AttachedDatabase &db) : TransactionManager(db) {
	}
	Transaction &StartTransaction(ClientContext &context) override {
		auto transaction = make_uniq<JiraTransaction>(*this, context);
		auto &result = *transaction;
		lock_guard<mutex> guard(lock);
		transactions[result] = std::move(transaction);
		return result;
	}
	//! DuckDB counts a transaction whose COMMIT failed as rolled back and does not call RollbackTransaction, so it ends
	//! here on every path. An exception that is no std::exception would end the process.
	ErrorData CommitTransaction(ClientContext &context, Transaction &transaction) override {
		string text;
		try {
			const auto owned = Take(transaction);
			if (owned && owned->wrote) {
				text = FlushStaged(context, *owned);
			}
		} catch (std::exception &e) {
			text = Broken(ErrorData(e).RawMessage());
		} catch (...) { // NOLINT
			text = Broken("an unknown error");
		}
		return text.empty() ? ErrorData() : ErrorData(ExceptionType::IO, text);
	}
	void RollbackTransaction(Transaction &transaction) override {
		Take(transaction); // nothing was sent
	}
	void Checkpoint(ClientContext &, bool) override {
	}

private:
	//! Not even the log could be written, such as without memory.
	static string Broken(const string &why) {
		return "COMMIT failed (" + why +
		       "), and there is no log of it. Changes may have been sent to Jira: look there before you run them again";
	}

	unique_ptr<JiraTransaction> Take(Transaction &transaction) {
		lock_guard<mutex> guard(lock);
		const auto found = transactions.find(transaction);
		if (found == transactions.end()) {
			return nullptr;
		}
		auto owned = std::move(found->second);
		transactions.erase(found);
		return owned;
	}

	mutex lock;
	reference_map_t<Transaction, unique_ptr<JiraTransaction>> transactions;
};

} // namespace

unique_ptr<TransactionManager> MakeTransactionManager(AttachedDatabase &db) {
	return make_uniq<JiraTransactionManager>(db);
}

// ------------------------------------------------------------------ one statement

Staging::Staging(Catalog &catalog_p, const WriteTarget &target_p) : catalog(catalog_p), target(target_p) {
}

JiraTransaction &Staging::In(ClientContext &context) const {
	return static_cast<JiraTransaction &>(Transaction::Get(context, catalog));
}

const shared_ptr<Site> &Staging::Login(ClientContext &context) {
	if (!site) {
		auto present = PresentSite(context, *target.attached.site);
		auto &transaction = In(context);
		{
			lock_guard<mutex> guard(transaction.lock);
			if (transaction.site && !transaction.site->SameLogin(*present)) {
				throw InvalidInputException(
				    "jira: secret '" + present->Login().secret_name +
				    "' holds another login than when this transaction staged its first change, and a COMMIT sends with "
				    "one. ROLLBACK, then run the statements again");
			}
		}
		present->Me(context); // COMMIT compares every answer with who this is
		site = std::move(present);
	}
	return site;
}

idx_t Staging::Room(ClientContext &context) const {
	const idx_t held = In(context).staged.size() + changes.size();
	const idx_t most = Limit(context, "jira_max_write_rows");
	return held < most ? most - held : 0;
}

idx_t Staging::BytesLeft(ClientContext &context) const {
	const auto held = In(context).staged_bytes + bytes;
	return held < MAX_STAGED_BYTES ? MAX_STAGED_BYTES - held : 0;
}

bool Staging::TakesMore(ClientContext &context, ChangeOp op) {
	auto &transaction = In(context);
	bool takes = Room(context) > 0;
	if (op == ChangeOp::DELETE) {
		takes = takes && transaction.deletes + deletes < Limit(context, "jira_max_delete_rows");
		deletes++;
	}
	refused += takes ? 0 : 1;
	return takes;
}

SentField Staging::Encode(ClientContext &context, const char *statement, const FieldColumn &column,
                          WrittenValue value) {
	const bool user = column.kind == FieldKind::USER || column.kind == FieldKind::USER_LIST;
	const bool document = column.kind == FieldKind::RICH_TEXT && target.attached.options.rich_text == RichText::ADF;
	SentField field;
	std::string mistake;
	if ((user && !value.null && !users.Resolve(context, *Login(context), column, value, mistake)) ||
	    !EncodeField(column, value, document, field, mistake)) {
		throw InvalidInputException(string(statement) + " issues." + column.name + ": " + mistake);
	}
	return field;
}

void Staging::CheckLimits(ClientContext &context) const {
	auto &transaction = In(context);
	const auto all_deletes = transaction.deletes + deletes, most_deletes = Limit(context, "jira_max_delete_rows");
	const auto own = refused > 0 ? (rows + refused) * per_row : changes.size();
	const auto total = transaction.staged.size() + own, all_rows = transaction.rows + rows + refused;
	const auto most = Limit(context, "jira_max_write_rows");
	if (deletes > 0 && all_deletes > most_deletes) {
		// the other limit, if it is passed too: else the advice would end in its error
		const auto too = total > most ? " and SET jira_max_write_rows = " + to_string(total) : string();
		throw InvalidInputException(
		    "This transaction would delete " + to_string(all_deletes) +
		    " issues in Jira; jira_max_delete_rows allows " + to_string(most_deletes) +
		    ". Narrow the WHERE clause, or SET jira_max_delete_rows = " + to_string(all_deletes) + too);
	}
	if (refused > 0 || (own > 0 && total > most)) {
		throw InvalidInputException(
		    "This transaction would send " + to_string(total) + " changes to Jira" +
		    (total == all_rows ? "" : " (" + to_string(all_rows) + " rows; a new status is a change of its own)") +
		    "; jira_max_write_rows allows " + to_string(most) +
		    ". Narrow the statement, or SET jira_max_write_rows = " + to_string(total));
	}
}

void Staging::Add(ClientContext &context, StagedChange change) {
	Login(context); // also if making the row did not need it
	bytes += BytesOf(change);
	CheckBytes(In(context).staged_bytes + bytes);
	changes.push_back(std::move(change));
	rows++;
}

std::set<string> Staging::Moved(ClientContext &context) const {
	std::set<string> ids;
	for (auto &change : In(context).staged) {
		if (change.op == ChangeOp::TRANSITION) {
			ids.insert(change.issue_id);
		}
	}
	return ids;
}

void Staging::Finish(ClientContext &context) {
	auto &transaction = In(context);
	lock_guard<mutex> guard(transaction.lock);
	CheckLimits(context);
	bytes = 0; // more can have been filled in since Add
	for (auto &change : changes) {
		bytes += BytesOf(change);
	}
	CheckBytes(transaction.staged_bytes + bytes);
	transaction.staged.reserve(transaction.staged.size() + changes.size()); // from here on nothing can fail
	transaction.wrote = true;
	if (changes.empty()) {
		return;
	}
	if (!transaction.site) {
		transaction.options.secret = site->Login().secret_name;
		transaction.options.site = HostOf(site->Login().origin);
		transaction.options.projects = target.attached.options.projects;
		transaction.site = site;
	}
	transaction.statements++;
	transaction.staged_bytes += bytes;
	transaction.deletes += deletes;
	transaction.rows += rows;
	for (auto &change : changes) {
		change.seq = transaction.staged.size() + 1;
		change.statement = transaction.statements;
		transaction.staged.push_back(std::move(change));
	}
	changes.clear();
}

// ------------------------------------------------------------------ values

namespace {

WrittenValue::Part PartOf(const Value &value) {
	WrittenValue::Part part;
	part.null = value.IsNull();
	if (!part.null) {
		part.text = value.ToString();
	}
	return part;
}

std::vector<WrittenValue::Part> PartsOf(const Value &list) {
	std::vector<WrittenValue::Part> parts;
	for (auto &value : ListValue::GetChildren(list)) {
		parts.push_back(PartOf(value));
	}
	return parts;
}

void ReadStruct(const FieldColumn &column, const Value &value, WrittenValue &out) {
	const string name = column.kind == FieldKind::PROJECT || column.kind == FieldKind::ISSUE ? "key" : "name";
	auto &members = StructValue::GetChildren(value);
	for (idx_t i = 0; i < members.size(); i++) {
		const auto member = duckdb_compat::Str(StructType::GetChildName(value.type(), i));
		if (member != "id" && member != name) {
			continue; // category, level, state: what Jira makes of it
		}
		const bool id = member == "id";
		if (members[i].type().id() != LogicalTypeId::LIST) {
			(id ? out.id : out.name) = PartOf(members[i]);
		} else if (!members[i].IsNull()) {
			(id ? out.ids : out.names) = PartsOf(members[i]);
			(id ? out.ids_null : out.names_null) = false;
		}
	}
}

} // namespace

WrittenValue ToWritten(const FieldColumn &column, const Value &value) {
	WrittenValue out;
	out.null = value.IsNull();
	if (out.null) {
		return out;
	}
	switch (value.type().id()) {
	case LogicalTypeId::STRUCT:
		out.written_as_struct = true;
		ReadStruct(column, value, out);
		break;
	case LogicalTypeId::LIST:
		out.texts = PartsOf(value);
		out.texts_null = false;
		break;
	case LogicalTypeId::DATE:
		out.text = PartOf(value); // of infinity, and of years that Jira does not know: for the error
		FormatDate(value.GetValueUnsafe<date_t>().days, out.text.text);
		break;
	case LogicalTypeId::TIMESTAMP_TZ:
		out.text = PartOf(value);
		FormatTimestamp(value.GetValueUnsafe<timestamp_t>().value, out.text.text);
		break;
	default:
		out.text = PartOf(value);
		break;
	}
	return out;
}

// ------------------------------------------------------------------ INSERT INTO issues

namespace {

//! Without them Jira creates no issue.
const char *const NEEDED[] = {"project", "issuetype", "summary"};
constexpr const char *NEEDS = "INSERT INTO issues needs project, issue_type and summary; ";

[[noreturn]] void Refuse(const FieldColumn &column, const string &why) {
	throw InvalidInputException("INSERT issues." + column.name + ": " + why);
}

struct InsertState : public GlobalSinkState {
	InsertState(Catalog &catalog, const WriteTarget &target) : staging(catalog, target) {
	}
	Staging staging;
	std::map<string, string> projects; //!< key as written to id
	idx_t rows = 0;
	bool reported = false;
};

//! One row after the other: seq is the row, and creates go out in that order.
class IssueInsert : public PhysicalOperator {
public:
	struct Written {
		idx_t column; //!< of the metadata
		idx_t source; //!< of the child's chunk
	};

	IssueInsert(PhysicalPlan &plan, Catalog &catalog_p, WriteTarget target_p, vector<Written> written_p,
	            idx_t estimated_cardinality)
	    : PhysicalOperator(plan, PhysicalOperatorType::EXTENSION, {LogicalType::BIGINT}, estimated_cardinality),
	      catalog(catalog_p), target(std::move(target_p)), written(std::move(written_p)) {
	}

	string GetName() const override {
		return "JIRA_INSERT";
	}
	bool IsSink() const override {
		return true;
	}
	bool ParallelSink() const override {
		return false;
	}
	bool SinkOrderDependent() const override {
		return true;
	}
	bool IsSource() const override {
		return true;
	}
	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &) const override {
		return make_uniq<InsertState>(catalog, target);
	}

	SinkResultType Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const override {
		auto &state = input.global_state.Cast<InsertState>();
		for (idx_t row = 0; row < chunk.size(); row++) {
			state.rows++;
			if (state.staging.TakesMore(context.client)) {
				state.staging.Add(context.client, RowOf(context.client, state, chunk, row));
			}
		}
		return SinkResultType::NEED_MORE_INPUT;
	}
	SinkFinalizeType Finalize(Pipeline &, Event &, ClientContext &context,
	                          OperatorSinkFinalizeInput &input) const override {
		input.global_state.Cast<InsertState>().staging.Finish(context);
		return SinkFinalizeType::READY;
	}
	SourceResultType GetDataInternal(ExecutionContext &, DataChunk &chunk, OperatorSourceInput &) const override {
		auto &state = sink_state->Cast<InsertState>();
		if (!state.reported) {
			state.reported = true;
			chunk.SetValue(0, 0, Value::BIGINT(NumericCast<int64_t>(state.rows)));
			duckdb_compat::SetChildCardinality(chunk, 1);
		}
		return SourceResultType::FINISHED;
	}

private:
	StagedChange RowOf(ClientContext &context, InsertState &state, DataChunk &chunk, idx_t row) const {
		StagedChange change;
		change.op = ChangeOp::INSERT;
		change.table = "issues";
		for (auto &entry : written) {
			auto &column = target.metadata->columns[entry.column];
			auto value = ToWritten(column, chunk.GetValue(entry.source, row));
			const bool needed = std::find(std::begin(NEEDED), std::end(NEEDED), column.field_id) != std::end(NEEDED);
			if (value.null && needed) {
				throw InvalidInputException(NEEDS + column.name + " is NULL in row " + to_string(state.rows));
			}
			if (value.null && column.field_id == "priority") { // Jira answers 400 (J-130)
				throw InvalidInputException("INSERT issues." + column.name +
				                            ": a new issue always gets a priority, so it cannot be NULL (row " +
				                            to_string(state.rows) +
				                            "). Leave the column out for Jira's default, or name one, such as "
				                            "{'name': 'Medium'}");
			}
			if (column.field_id == "project") {
				change.seen.project_id = ProjectOf(context, state, column, value);
			} else if (column.field_id == "summary") {
				change.summary = value.text.text;
			}
			change.fields.push_back(state.staging.Encode(context, "INSERT", column, std::move(value)));
		}
		return change;
	}

	//! The id of the project: PROJECTS is made of ids, and a create whose answer is lost is looked for in its project.
	//! Empty if the value names none, which EncodeField refuses. Writes the key as Jira does.
	string ProjectOf(ClientContext &context, InsertState &state, const FieldColumn &column, WrittenValue &value) const {
		auto id = value.id.text;
		uint64_t number;
		if (!id.empty() && !ParseIssueId(id, number)) {
			Refuse(column, "'" + id + "' is not the id of a project");
		}
		if (!value.name.text.empty()) {
			auto &key = value.name.text;
			key = StringUtil::Upper(key);
			auto known = state.projects.find(key);
			if (known == state.projects.end()) {
				known = state.projects.emplace(key, FindProject(context, *state.staging.Login(context), key)).first;
			}
			if (known->second.empty()) {
				Refuse(column, "project '" + key + "' does not exist, or secret '" +
				                   state.staging.Login(context)->Login().secret_name + "' may not see it");
			}
			if (!id.empty() && id != known->second) {
				Refuse(column, "the project with the key '" + key + "' has the id " + known->second + ", not " + id);
			}
			id = known->second;
		}
		auto &scope = target.attached.options.projects;
		if (!id.empty() && !scope.Allows(id)) {
			Refuse(column, "this catalog is attached with PROJECTS [" + Listed(scope.keys) + "], and " +
			                   (value.name.text.empty() ? "project " + id : value.name.text) + " is not among them");
		}
		return id;
	}

	static string Listed(const std::vector<std::string> &keys) {
		string list;
		for (auto &key : keys) {
			list += (list.empty() ? "'" : ", '") + key + "'";
		}
		return list;
	}

	static string FindProject(ClientContext &context, Site &site, const string &key) {
		Pred pred;
		pred.op = PredOp::EQ;
		pred.field_id = "project";
		pred.kind = FieldKind::PROJECT;
		pred.part = FieldPart::KEY;
		pred.values = {key};
		const auto facts = site.Names().Facts(context, site, {pred});
		std::string id;
		return facts.project_id && facts.project_id(key, id) ? id : string();
	}

	Catalog &catalog;
	const WriteTarget target;
	const vector<Written> written;
};

//! "summary is missing", "project and summary are missing"
string Missing(const vector<string> &names) {
	string text;
	for (idx_t i = 0; i < names.size(); i++) {
		text += (i == 0 ? "" : i + 1 == names.size() ? " and " : ", ") + names[i];
	}
	return text + (names.size() == 1 ? " is missing" : " are missing");
}

} // namespace

void RefuseMerge() {
	throw BinderException("MERGE and ON CONFLICT are not supported on Jira. UPDATE the issues that exist (UPDATE ... "
	                      "FROM), then INSERT the others (WHERE NOT EXISTS ...)");
}

PhysicalOperator &PlanIssueInsert(PhysicalPlanGenerator &planner, LogicalInsert &op,
                                  optional_ptr<PhysicalOperator> source, WriteTarget target) {
	if (op.on_conflict_info.action_type != OnConflictAction::THROW) { // 2.0 makes a MERGE of it
		RefuseMerge();
	}
	// Only the columns that the INSERT names are sent. DuckDB 1.5 says which in column_index_map, and its child has
	// only those. 2.0 has the others in the child too, as NULL, and an empty entry in bound_defaults for each.
	auto &columns = target.metadata->columns;
	vector<IssueInsert::Written> written;
	for (idx_t i = 0; source && i < columns.size(); i++) { // without a source: DEFAULT VALUES
		auto from = i;
		if (!op.column_index_map.empty()) {
			from = op.column_index_map[PhysicalIndex(i)];
			if (from == DConstants::INVALID_INDEX) {
				continue;
			}
		} else if (i < op.bound_defaults.size() && !op.bound_defaults[i]) {
			continue;
		}
		const auto mistake = ColumnMistake(columns[i], true);
		if (!mistake.empty()) {
			throw BinderException("INSERT issues." + columns[i].name + ": " + mistake);
		}
		written.push_back({i, from});
	}
	vector<string> missing;
	for (auto needed : NEEDED) {
		const auto is_it = [&](const IssueInsert::Written &w) {
			return columns[w.column].field_id == needed;
		};
		if (std::none_of(written.begin(), written.end(), is_it)) {
			missing.push_back(string(needed) == "issuetype" ? "issue_type" : needed);
		}
	}
	if (!missing.empty()) {
		throw BinderException(NEEDS + Missing(missing));
	}
	auto &insert = planner.Make<IssueInsert>(op.table.ParentCatalog(), std::move(target), std::move(written),
	                                         op.estimated_cardinality);
	insert.children.push_back(*source);
	return insert;
}

} // namespace jira
} // namespace duckdb
