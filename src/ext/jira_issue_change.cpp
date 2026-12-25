// UPDATE and DELETE of issues. The scan says which issues; before they are staged each is looked at once more by its
// id: for its key, its project, and what COMMIT compares (docs/design/writes.md).
#include "jira_write.hpp"

#include "jira_adf.hpp"
#include "jira_expression.hpp"
#include "jira_issue_fetch.hpp"
#include "jira_json.hpp"
#include "jira_time.hpp"

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb_compat.hpp"

#include <algorithm>
#include <map>
#include <unordered_set>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

constexpr const char *AGAIN = "Nothing was staged: run the statement again";

//! Of the columns that an UPDATE sets, those whose old value the scan brings too.
vector<idx_t> OldTexts(const vector<PhysicalIndex> &columns, const Metadata &metadata) {
	vector<idx_t> texts;
	for (auto &column : columns) {
		if (metadata.columns[column.index].kind == FieldKind::RICH_TEXT) {
			texts.push_back(column.index);
		}
	}
	return texts;
}

//! "null" for a member that is missing: an issue without a text can come without it.
string DocumentOf(yyjson_val *fields, const string &id) {
	const auto value = JsonMember(fields, id.c_str());
	size_t size = 0;
	const std::unique_ptr<char, void (*)(void *)> json(value ? yyjson_val_write(value, 0, &size) : nullptr, std::free);
	return json ? string(json.get(), size) : "null";
}

//! Whether the scan, which gave `old`, read this document.
bool IsOld(const string &old, const string &document, RichText form) {
	if (form == RichText::ADF) {
		const auto a = ReadJson(old), b = ReadJson(document);
		return yyjson_equals(JsonRoot(a), JsonRoot(b));
	}
	std::string text;
	return (AdfToText(document, text) ? text : string()) == old;
}

bool IsOldTime(const Value &old, const string &updated) {
	int64_t micros;
	return !old.IsNull() && ParseTimestamp(updated, micros) && old.GetValue<timestamp_tz_t>() == timestamp_tz_t(micros);
}

//! Where the scan has this column; it brings it from now on, if it did not.
unique_ptr<Expression> Read(LogicalGet &get, idx_t column, const Metadata &metadata) {
	auto &read = get.GetColumnIds();
	idx_t place = 0;
	while (place < read.size() && read[place].GetPrimaryIndex() != column) {
		place++;
	}
	if (place == read.size()) {
		get.AddColumnId(column);
	}
	return make_uniq<BoundColumnRefExpression>(metadata.types[column], get.GetColumnBindings()[place]);
}

optional_ptr<LogicalGet> FindScan(LogicalOperator &op, const ColumnBinding &row_id) {
	if (op.type == LogicalOperatorType::LOGICAL_GET && op.Cast<LogicalGet>().table_index == row_id.table_index) {
		return &op.Cast<LogicalGet>();
	}
	for (auto &child : op.children) {
		if (auto found = FindScan(*child, row_id)) {
			return found;
		}
	}
	return nullptr;
}

struct ChangeState : public GlobalSinkState {
	ChangeState(ClientContext &context, Catalog &catalog, const WriteTarget &target,
	            const vector<unique_ptr<Expression>> &expressions)
	    : staging(catalog, target), executor(context) {
		vector<LogicalType> types;
		for (auto &expression : expressions) {
			executor.AddExpression(*expression);
			types.push_back(duckdb_compat::ReturnType(*expression));
		}
		if (!types.empty()) {
			values.Initialize(Allocator::Get(context), types);
		}
	}
	Staging staging;
	ExpressionExecutor executor;
	DataChunk values;                //!< of an UPDATE: what the present chunk sets
	std::unordered_set<string> ids;  //!< of the issues so far
	std::map<string, Value> updated; //!< of a DELETE, by issue: as the scan read it
	string twice;                    //!< the first id that an UPDATE brought again
	bool reported = false;
};

//! The rows of the child, one for each issue: what the UPDATE sets, its old texts, and last the id.
class IssueChange : public PhysicalOperator {
public:
	IssueChange(PhysicalPlan &plan, ChangeOp op_p, Catalog &catalog_p, WriteTarget target_p, idx_t row_id_p,
	            idx_t estimated_cardinality)
	    : PhysicalOperator(plan, PhysicalOperatorType::EXTENSION, {LogicalType::BIGINT}, estimated_cardinality),
	      op(op_p), catalog(catalog_p), target(std::move(target_p)), row_id(row_id_p) {
	}

	const ChangeOp op; //!< UPDATE or DELETE
	Catalog &catalog;
	const WriteTarget target;
	const idx_t row_id; //!< where in the child's chunk
	// ---- of an UPDATE
	vector<idx_t> columns;                      //!< that it sets, of the metadata
	vector<unique_ptr<Expression>> expressions; //!< their values
	vector<idx_t> texts;                        //!< columns with an old text, of the metadata
	idx_t first_text = 0;                       //!< where these are in the child's chunk
	// ---- of a DELETE
	idx_t updated = 0; //!< where in the child's chunk

	string GetName() const override {
		return op == ChangeOp::UPDATE ? "JIRA_UPDATE" : "JIRA_DELETE";
	}
	bool IsSink() const override {
		return true;
	}
	bool ParallelSink() const override {
		return false;
	}
	bool IsSource() const override {
		return true;
	}
	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &context) const override {
		return make_uniq<ChangeState>(context, catalog, target, expressions);
	}

	SinkResultType Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const override {
		auto &state = input.global_state.Cast<ChangeState>();
		if (!expressions.empty()) {
			state.values.Reset();
			state.executor.Execute(chunk, state.values);
		}
		for (idx_t row = 0; row < chunk.size(); row++) {
			const auto id = chunk.GetValue(row_id, row).ToString();
			if (!state.ids.insert(id).second) { // a join found the issue again
				if (op == ChangeOp::UPDATE && state.twice.empty()) {
					state.twice = id;
				}
				continue;
			}
			if (state.staging.TakesMore(context.client, op)) {
				state.staging.Add(context.client, RowOf(context.client, state, chunk, row, id));
				if (op == ChangeOp::DELETE) {
					state.updated[id] = chunk.GetValue(updated, row);
				}
			}
		}
		return SinkResultType::NEED_MORE_INPUT;
	}

	SinkFinalizeType Finalize(Pipeline &, Event &, ClientContext &context,
	                          OperatorSinkFinalizeInput &input) const override {
		auto &state = input.global_state.Cast<ChangeState>();
		auto &changes = state.staging.Added();
		if (!state.twice.empty()) {
			std::vector<StagedChange> one;
			for (auto &change : changes) {
				if (change.issue_id == state.twice) {
					one.push_back(std::move(change));
				}
			}
			if (!one.empty()) {
				Look(context, state.staging.Login(context), one);
			}
			throw InvalidInputException("UPDATE would change " + (one.empty() ? "issue " + state.twice : one[0].key) +
			                            " twice: make the join match one row per issue");
		}
		state.staging.CheckLimits(context); // before anything is asked for them
		if (!changes.empty()) {
			const auto sub_tasks = Look(context, state.staging.Login(context), changes);
			for (auto &change : changes) {
				if (op == ChangeOp::DELETE && !IsOldTime(state.updated[change.issue_id], change.seen.updated)) {
					throw InvalidInputException("DELETE issues: " + change.key +
					                            " was changed while this statement ran. " + AGAIN);
				}
			}
			// Jira deletes no issue that has sub-tasks
			std::stable_partition(changes.begin(), changes.end(), [&](const StagedChange &change) {
				return op == ChangeOp::DELETE && sub_tasks.count(change.issue_id) > 0;
			});
		}
		state.staging.Finish(context);
		return SinkFinalizeType::READY;
	}

	SourceResultType GetDataInternal(ExecutionContext &, DataChunk &chunk, OperatorSourceInput &) const override {
		auto &state = sink_state->Cast<ChangeState>();
		if (!state.reported) {
			state.reported = true;
			chunk.SetValue(0, 0, Value::BIGINT(NumericCast<int64_t>(state.ids.size())));
			duckdb_compat::SetChildCardinality(chunk, 1);
		}
		return SourceResultType::FINISHED;
	}

private:
	const char *Statement() const {
		return op == ChangeOp::UPDATE ? "UPDATE" : "DELETE";
	}
	RichText Form() const {
		return target.attached.options.rich_text;
	}

	StagedChange RowOf(ClientContext &context, ChangeState &state, DataChunk &chunk, idx_t row,
	                   const string &id) const {
		StagedChange change;
		change.op = op;
		change.table = "issues";
		change.issue_id = id;
		for (idx_t i = 0; i < columns.size(); i++) {
			auto &column = target.metadata->columns[columns[i]];
			change.fields.push_back(
			    state.staging.Encode(context, Statement(), column, ToWritten(column, state.values.GetValue(i, row))));
		}
		for (idx_t i = 0; i < texts.size(); i++) { // until Look puts the document there
			const auto old = chunk.GetValue(first_text + i, row);
			change.seen.rich_text[target.metadata->columns[texts[i]].field_id] = !old.IsNull() ? old.ToString()
			                                                                     : Form() == RichText::ADF ? "null"
			                                                                                               : "";
		}
		return change;
	}

	//! Fills in what the scan did not say, and returns the ids of the sub-tasks among them. Throws if an issue is not
	//! any more what the statement selected.
	std::unordered_set<string> Look(ClientContext &context, const shared_ptr<Site> &site,
	                                std::vector<StagedChange> &changes) const {
		const auto scan = make_shared_ptr<Fetching>(site, ProjectScope(), Asked::IDS);
		scan->fields = {"project", "summary"};
		if (op == ChangeOp::DELETE) {
			scan->fields.insert(scan->fields.end(), {"issuetype", "updated"});
		}
		for (auto text : texts) {
			scan->fields.push_back(target.metadata->columns[text].field_id);
		}
		std::map<string, StagedChange *> missing;
		for (auto &change : changes) {
			missing[change.issue_id] = &change;
		}
		Value overwrite;
		duckdb_compat::TryGetContextSetting(context, "jira_overwrite_formatting", overwrite);
		const bool guarded = Form() == RichText::TEXT && (overwrite.IsNull() || !BooleanValue::Get(overwrite));

		std::unordered_set<string> sub_tasks;
		LoginProof proof(site);
		for (size_t from = 0; from < changes.size(); from += ISSUES_OF_ANY_FIELD) {
			std::vector<std::string> ids;
			for (auto i = from; i < changes.size() && ids.size() < ISSUES_OF_ANY_FIELD; i++) {
				ids.push_back(changes[i].issue_id);
			}
			IssueFetch fetch(scan, std::move(ids));
			while (!fetch.IsDone()) {
				auto answer = site->Ask(context, fetch.Next());
				FetchedPage page;
				if (!fetch.Accept(answer, proof, page)) {
					continue; // too much at once
				}
				for (auto issue : page.issues) {
					const auto found = missing.find(JsonText(issue, "id"));
					if (found == missing.end()) {
						continue;
					}
					Seen(issue, guarded, *found->second);
					if (yyjson_is_true(JsonMember(JsonMember(JsonMember(issue, "fields"), "issuetype"), "subtask"))) {
						sub_tasks.insert(found->first);
					}
					missing.erase(found);
				}
			}
		}
		if (proof.IsOpen()) {
			auto myself = site->Ask(context, site->Api().Myself());
			proof.Settle(myself);
		}
		if (!missing.empty()) {
			throw InvalidInputException(string(Statement()) + " issues: issue " + missing.begin()->first +
			                            " was deleted while this statement ran, or secret '" +
			                            site->Login().secret_name + "' may no longer see it. " + AGAIN);
		}
		return sub_tasks;
	}

	void Seen(yyjson_val *issue, bool guarded, StagedChange &change) const {
		const auto fields = JsonMember(issue, "fields"), project = JsonMember(fields, "project");
		change.key = JsonText(issue, "key");
		change.summary = JsonText(fields, "summary");
		change.seen.project_id = JsonText(project, "id");
		change.seen.updated = JsonText(fields, "updated"); // asked for only where it counts
		if (change.key.empty() || change.seen.project_id.empty()) {
			throw IOException("Jira brought issue " + change.issue_id + " without its key or project");
		}
		if (!target.attached.options.projects.Allows(change.seen.project_id)) {
			throw InvalidInputException(string(Statement()) + " issues: " + change.key +
			                            " was moved to another project while this statement ran, and '" +
			                            target.attached.name + "' is limited by PROJECTS. " + AGAIN);
		}
		for (auto text : texts) {
			auto &column = target.metadata->columns[text];
			auto &seen = change.seen.rich_text[column.field_id];
			const auto document = DocumentOf(fields, column.field_id);
			const auto refuse = [&](const string &why) {
				throw InvalidInputException(string(Statement()) + " issues." + column.name + ": the text of " +
				                            change.key + why);
			};
			if (!IsOld(seen, document, Form())) {
				refuse(string(" was changed while this statement ran. ") + AGAIN);
			}
			const auto sent = std::find_if(change.fields.begin(), change.fields.end(),
			                               [&](const SentField &field) { return field.id == column.field_id; });
			if (guarded && sent->json != "null" && !IsPlainText(document)) {
				refuse(" has formatting (lists, links, mentions, ...) that plain text would delete. Nothing was "
				       "staged. Attach with RICH_TEXT 'adf' to write the document, or SET jira_overwrite_formatting = "
				       "true");
			}
			seen = document;
		}
	}
};

} // namespace

void BindOldTexts(LogicalGet &get, LogicalProjection &projection, LogicalUpdate &update, const Metadata &metadata) {
	for (auto column : OldTexts(update.columns, metadata)) {
		projection.expressions.push_back(Read(get, column, metadata));
	}
}

void BindOldUpdated(LogicalDelete &remove, const Metadata &metadata) {
	const auto &row_id = shape::Binding(remove.expressions[0]->Cast<BoundColumnRefExpression>(), 0);
	auto get = FindScan(remove, row_id);
	if (!get) {
		throw InternalException("the scan of a DELETE FROM issues was not found");
	}
	idx_t updated = 0;
	while (metadata.columns.at(updated).field_id != "updated") {
		updated++;
	}
	remove.expressions.push_back(Read(*get, updated, metadata));
}

PhysicalOperator &PlanIssueUpdate(PhysicalPlanGenerator &planner, LogicalUpdate &op, PhysicalOperator &source,
                                  WriteTarget target) {
	for (auto &set : op.columns) {
		auto &column = target.metadata->columns[set.index];
		const auto mistake = ColumnMistake(column, false);
		if (!mistake.empty()) {
			throw BinderException("UPDATE issues." + column.name + ": " + mistake);
		}
		if (column.kind == FieldKind::STATUS) { // package 10: a transition, which is a change of its own
			throw NotImplementedException("UPDATE issues." + column.name +
			                              ": changing the status is not supported yet on an attached Jira site");
		}
	}
	const auto metadata = target.metadata;
	const auto width = source.GetTypes().size();
	auto &made = planner.Make<IssueChange>(ChangeOp::UPDATE, op.table.ParentCatalog(), std::move(target), width - 1,
	                                       op.estimated_cardinality);
	auto &update = static_cast<IssueChange &>(made);
	for (idx_t i = 0; i < op.columns.size(); i++) {
		update.columns.push_back(op.columns[i].index);
		auto &value = op.expressions[i];
		if (value->GetExpressionType() == ExpressionType::VALUE_DEFAULT) { // 1.5; 2.0 has put the NULL there
			value = make_uniq<BoundConstantExpression>(Value(metadata->types[op.columns[i].index]));
		}
		update.expressions.push_back(std::move(value));
	}
	update.texts = OldTexts(op.columns, *metadata);
	update.first_text = width - 1 - update.texts.size();
	update.children.push_back(source);
	return update;
}

PhysicalOperator &PlanIssueDelete(PhysicalPlanGenerator &planner, LogicalDelete &op, PhysicalOperator &source,
                                  WriteTarget target) {
	const auto row_id = duckdb_compat::ReferenceIndex(op.expressions[0]->Cast<BoundReferenceExpression>());
	auto &made = planner.Make<IssueChange>(ChangeOp::DELETE, op.table.ParentCatalog(), std::move(target), row_id,
	                                       op.estimated_cardinality);
	auto &remove = static_cast<IssueChange &>(made);
	remove.updated = duckdb_compat::ReferenceIndex(op.expressions.back()->Cast<BoundReferenceExpression>());
	remove.children.push_back(source);
	return remove;
}

} // namespace jira
} // namespace duckdb
