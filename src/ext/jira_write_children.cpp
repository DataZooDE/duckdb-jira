// What INSERT INTO comments, worklogs and links stage (docs/design/writes.md). Every row names issues that exist: they
// are read while staging, so that nothing is staged for an issue outside PROJECTS, and no comment for an issue whose
// project may have customers.
#include "jira_write_children.hpp"

#include "jira_answers.hpp"
#include "jira_json.hpp"
#include "jira_write_api.hpp"

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb_compat.hpp"

#include <algorithm>
#include <map>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

constexpr idx_t MOST_AT_A_TIME = 100; //!< of issue/bulkfetch

//! What the INSERT of one table takes. A group is one value that either of two columns can give.
struct Shape {
	const char *table;
	ChangeOp op;
	std::vector<std::vector<string>> needed;
	std::vector<string> optional;
	const char *needs; //!< for texts
	const char *takes;
};

const std::vector<Shape> &Shapes() {
	static const std::vector<Shape> shapes {
	    {"comments",
	     ChangeOp::COMMENT,
	     {{"issue_key", "issue_id"}, {"body"}},
	     {},
	     "issue_key or issue_id, and body",
	     "issue_key or issue_id, and body"},
	    {"worklogs",
	     ChangeOp::WORKLOG,
	     {{"issue_key", "issue_id"}, {"time_spent_seconds"}},
	     {"started", "comment"},
	     "issue_key or issue_id, and time_spent_seconds",
	     "issue_key or issue_id, time_spent_seconds, started and comment"},
	    {"links",
	     ChangeOp::LINK,
	     {{"issue_key", "issue_id"}, {"relation"}, {"linked_issue_key", "linked_issue_id"}},
	     {},
	     "issue_key or issue_id, relation, and linked_issue_key or linked_issue_id",
	     "issue_key or issue_id, relation, and linked_issue_key or linked_issue_id"}};
	return shapes;
}

const Shape *ShapeOf(const TableCatalogEntry &table) {
	const auto name = duckdb_compat::Str(table.name);
	for (auto &shape : Shapes()) {
		if (name == shape.table) {
			return &shape;
		}
	}
	return nullptr;
}

struct Named {
	string id, key, project_id;
};

struct LinkType {
	string name, outward, inward;
};

//! The values of one row, by column name; only what the INSERT names and is not NULL.
using Row = std::map<string, Value>;

struct ChildState : public GlobalSinkState {
	ChildState(Catalog &catalog, const WriteTarget &target) : staging(catalog, target) {
	}
	Staging staging;
	std::map<string, Named> issues;       //!< by what was written: "key DEV-1", "id 10001"
	std::map<string, string> types;       //!< project id to projectTypeKey; empty: not to be found out
	std::vector<LinkType> link_types;
	idx_t rows = 0;
	bool reported = false;
};

class ChildInsert : public PhysicalOperator {
public:
	ChildInsert(PhysicalPlan &plan, Catalog &catalog_p, WriteTarget target_p, const Shape &shape_p,
	            std::map<string, idx_t> written_p, idx_t estimated_cardinality)
	    : PhysicalOperator(plan, PhysicalOperatorType::EXTENSION, {LogicalType::BIGINT}, estimated_cardinality),
	      catalog(catalog_p), target(std::move(target_p)), shape(shape_p), written(std::move(written_p)) {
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
		return make_uniq<ChildState>(catalog, target);
	}

	SinkResultType Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const override {
		auto &state = input.global_state.Cast<ChildState>();
		std::vector<Row> rows(chunk.size());
		std::vector<std::pair<string, string>> wanted; // column family and text of the issues that are not known yet
		for (idx_t i = 0; i < chunk.size(); i++) {
			const auto number = ++state.rows;
			for (auto &column : written) {
				auto value = chunk.GetValue(column.second, i);
				if (!value.IsNull()) {
					rows[i].emplace(column.first, std::move(value));
				}
			}
			RequireValues(rows[i], number);
			for (auto &column : rows[i]) {
				const auto reference = Reference(column.first, column.second.ToString());
				if (!reference.first.empty() && !state.issues.count(reference.first + " " + reference.second)) {
					wanted.push_back(reference);
				}
			}
		}
		Resolve(context.client, state, wanted);
		for (auto &row : rows) {
			if (state.staging.TakesMore(context.client)) {
				state.staging.Add(context.client, ChangeOf(context.client, state, row));
			}
		}
		return SinkResultType::NEED_MORE_INPUT;
	}
	SinkFinalizeType Finalize(Pipeline &, Event &, ClientContext &context,
	                          OperatorSinkFinalizeInput &input) const override {
		input.global_state.Cast<ChildState>().staging.Finish(context);
		return SinkFinalizeType::READY;
	}
	SourceResultType GetDataInternal(ExecutionContext &, DataChunk &chunk, OperatorSourceInput &) const override {
		auto &state = sink_state->Cast<ChildState>();
		if (!state.reported) {
			state.reported = true;
			chunk.SetValue(0, 0, Value::BIGINT(NumericCast<int64_t>(state.rows)));
			duckdb_compat::SetChildCardinality(chunk, 1);
		}
		return SourceResultType::FINISHED;
	}

private:
	string Prefix() const {
		return string("INSERT ") + shape.table + ": ";
	}

	void RequireValues(const Row &row, idx_t number) const {
		for (auto &group : shape.needed) {
			if (std::any_of(group.begin(), group.end(), [&](const string &name) { return row.count(name) > 0; })) {
				continue;
			}
			for (auto &name : group) {
				if (written.count(name)) {
					throw InvalidInputException(string("INSERT INTO ") + shape.table + " needs " + shape.needs + "; " +
					                            name + " is NULL in row " + to_string(number));
				}
			}
		}
	}

	// ---- the issues

	//! "key" or "id" and the text as Jira writes it; empty family if the column names no issue.
	std::pair<string, string> Reference(const string &column, const string &text) const {
		const bool key = column == "issue_key" || column == "linked_issue_key";
		if (!key && column != "issue_id" && column != "linked_issue_id") {
			return {};
		}
		const auto written_as = key ? StringUtil::Upper(text) : text;
		uint64_t number;
		if (key ? !IsIssueKey(written_as) : !ParseIssueId(written_as, number)) {
			throw InvalidInputException(Prefix() + "'" + text + "' is not the " + (key ? "key" : "id") +
			                            " of an issue");
		}
		return {key ? "key" : "id", written_as};
	}

	//! Each found issue with its id, key and project; false: Jira asks to ask again.
	static void Read(ClientContext &context, Site &site, const std::vector<std::string> &asked,
	                 std::vector<Named> &found) {
		auto answer = site.Send(context, site.Api().Fetch(asked, {"project"}));
		FetchedPage page;
		std::string error;
		if (!ReadFetchedPage(std::move(answer.body), asked, jira::Asked::KEYS, ProjectScope(), page, error)) {
			throw IOException(error);
		}
		if (!page.again.empty()) {
			throw IOException("Jira could not deliver issue " + page.again[0] + ": " + page.why +
			                  ". Nothing was staged; run the statement again");
		}
		for (auto issue : page.issues) {
			const auto project = JsonMember(JsonMember(issue, "fields"), "project");
			Named named {JsonText(issue, "id"), JsonText(issue, "key"), JsonText(project, "id")};
			if (named.project_id.empty()) {
				throw IOException("Jira's issue/bulkfetch: issue " + named.id + " came without its project");
			}
			found.push_back(std::move(named));
		}
	}

	void Resolve(ClientContext &context, ChildState &state,
	             const std::vector<std::pair<string, string>> &wanted) const {
		if (wanted.empty()) {
			return;
		}
		auto &site = state.staging.Login(context);
		for (size_t start = 0; start < wanted.size(); start += MOST_AT_A_TIME) {
			const auto end = std::min<size_t>(wanted.size(), start + MOST_AT_A_TIME);
			std::vector<std::string> asked;
			for (auto i = start; i < end; i++) {
				if (std::find(asked.begin(), asked.end(), wanted[i].second) == asked.end()) {
					asked.push_back(wanted[i].second);
				}
			}
			std::vector<Named> found;
			Read(context, site, asked, found);
			for (auto i = start; i < end; i++) {
				const bool key = wanted[i].first == "key";
				const auto &text = wanted[i].second;
				auto match = std::find_if(found.begin(), found.end(),
				                          [&](const Named &n) { return (key ? n.key : n.id) == text; });
				Named named;
				if (match != found.end()) {
					named = *match;
				} else { // a moved issue answers to its old key: alone, nobody can mistake it
					std::vector<Named> alone;
					Read(context, site, {text}, alone);
					if (alone.size() != 1) {
						throw InvalidInputException(Prefix() + "issue '" + text + "' does not exist, or secret '" +
						                            site.Login().secret_name + "' may not see it");
					}
					named = alone[0];
				}
				state.issues[wanted[i].first + " " + text] = named;
			}
		}
	}

	//! The issue that the two columns of one end name, inside PROJECTS.
	Named IssueOf(ChildState &state, const Row &row, const string &key_column, const string &id_column) const {
		Named named;
		const auto key = row.find(key_column), id = row.find(id_column);
		if (key != row.end()) {
			named = state.issues.at("key " + StringUtil::Upper(key->second.ToString()));
		}
		if (id != row.end()) {
			const auto &by_id = state.issues.at("id " + id->second.ToString());
			if (!named.id.empty() && named.id != by_id.id) {
				throw InvalidInputException(Prefix() + key_column + " '" + key->second.ToString() + "' and " +
				                            id_column + " '" + id->second.ToString() + "' name two different issues");
			}
			named = by_id;
		}
		auto &scope = target.attached.options.projects;
		if (!scope.Allows(named.project_id)) {
			string list;
			for (auto &project : scope.keys) {
				list += (list.empty() ? "'" : ", '") + project + "'";
			}
			throw InvalidInputException(Prefix() + "this catalog is attached with PROJECTS [" + list + "], and " +
			                            named.key + " is not in them");
		}
		return named;
	}

	// ---- a comment that a customer could see

	//! Only the kinds of project that are known to have no customers: a new one could have them.
	void RequireNoCustomers(ClientContext &context, ChildState &state, const Named &issue) const {
		auto &site = state.staging.Login(context);
		auto known = state.types.find(issue.project_id);
		if (known == state.types.end()) {
			const auto api = CloudWriteApi(site.Login().origin);
			const auto answer = site.Ask(context, api->Project(issue.project_id));
			string type;
			if (answer.status == 200) {
				const auto doc = ReadJson(answer.body);
				type = JsonText(JsonRoot(doc), "projectTypeKey");
			}
			known = state.types.emplace(issue.project_id, type).first;
		}
		const auto &type = known->second;
		if (type == "software" || type == "business") {
			return;
		}
		const auto why =
		    type == "service_desk"
		        ? " is in a service desk, where a new comment is shown to the customer"
		        : " is in a project of the type " + (type.empty() ? string("that Jira does not name") : "'" + type + "'") +
		              ", where a new comment may be shown to a customer";
		throw InvalidInputException(
		    Prefix() + issue.key + why + ". Nothing was staged. To write an internal one: SELECT * FROM jira_request('" +
		    StringUtil::Replace(target.attached.name, "'", "''") + "', 'POST', '/rest/api/3/issue/" + issue.key +
		    "/comment', body := '{\"body\": {\"type\": \"doc\", \"version\": 1, \"content\": [{\"type\": "
		    "\"paragraph\", \"content\": [{\"type\": \"text\", \"text\": \"...\"}]}]}, \"properties\": [{\"key\": "
		    "\"sd.public.comment\", \"value\": {\"internal\": true}}]}')");
	}

	// ---- links

	void LoadLinkTypes(ClientContext &context, ChildState &state) const {
		auto &site = state.staging.Login(context);
		const auto api = CloudWriteApi(site.Login().origin);
		const auto answer = site.Send(context, api->LinkTypes());
		const auto doc = ReadJson(answer.body);
		size_t i, n;
		yyjson_val *entry;
		yyjson_arr_foreach(JsonMember(JsonRoot(doc), "issueLinkTypes"), i, n, entry) {
			state.link_types.push_back(
			    {JsonText(entry, "name"), JsonText(entry, "outward"), JsonText(entry, "inward")});
		}
		if (state.link_types.empty()) {
			throw IOException(Prefix() + "this site names no link types. Issue linking is switched off, or this login "
			                             "may not see them");
		}
	}

	//! The type whose phrase `relation` is, and whether it is the outward one.
	void TypeOfRelation(const ChildState &state, const string &relation, StagedChange &change) const {
		std::vector<std::pair<string, bool>> matches;
		for (auto &type : state.link_types) {
			if (StringUtil::CIEquals(type.outward, relation)) {
				matches.emplace_back(type.name, true); // also if it reads the same from both ends
			} else if (StringUtil::CIEquals(type.inward, relation)) {
				matches.emplace_back(type.name, false);
			}
		}
		if (matches.size() == 1) {
			change.link_type = matches[0].first;
			change.link_outward = matches[0].second;
			return;
		}
		if (matches.empty()) {
			std::vector<string> phrases;
			for (auto &type : state.link_types) {
				for (auto &phrase : {type.outward, type.inward}) {
					if (std::find(phrases.begin(), phrases.end(), phrase) == phrases.end()) {
						phrases.push_back(phrase);
					}
				}
			}
			string list;
			for (auto &phrase : phrases) {
				list += (list.empty() ? "'" : ", '") + phrase + "'";
			}
			throw InvalidInputException(Prefix() + "no link type has the relation '" + relation +
			                            "'. The relations of this site are: " + list);
		}
		string list;
		for (size_t i = 0; i < matches.size(); i++) {
			list += (i == 0 ? "" : i + 1 == matches.size() ? " and " : ", ") + matches[i].first +
			        (matches[i].second ? " (outward)" : " (inward)");
		}
		throw InvalidInputException(Prefix() + "the relation '" + relation + "' is ambiguous: " + list +
		                            " have it. Make this link with jira_request");
	}

	// ---- one row

	void AddField(StagedChange &change, const Row &row, const string &column, const string &member,
	              const string &label, FieldKind kind) const {
		const auto value = row.find(column);
		if (value == row.end()) {
			return;
		}
		const FieldColumn field {column, member, label, kind};
		const bool document = kind == FieldKind::RICH_TEXT && target.attached.options.rich_text == RichText::ADF;
		SentField sent;
		std::string mistake;
		if (!EncodeField(field, ToWritten(field, value->second), document, sent, mistake)) {
			throw InvalidInputException(string("INSERT ") + shape.table + "." + column + ": " + mistake);
		}
		change.fields.push_back(std::move(sent));
	}

	StagedChange ChangeOf(ClientContext &context, ChildState &state, const Row &row) const {
		StagedChange change;
		change.op = shape.op;
		change.table = shape.table;
		const auto issue = IssueOf(state, row, "issue_key", "issue_id");
		change.issue_id = issue.id;
		change.key = issue.key;
		change.seen.project_id = issue.project_id;
		if (shape.op == ChangeOp::COMMENT) {
			RequireNoCustomers(context, state, issue);
			AddField(change, row, "body", "body", "Comment", FieldKind::RICH_TEXT);
		} else if (shape.op == ChangeOp::WORKLOG) {
			AddField(change, row, "time_spent_seconds", "timeSpentSeconds", "Time spent", FieldKind::NUMBER);
			AddField(change, row, "started", "started", "Started", FieldKind::TIMESTAMP);
			AddField(change, row, "comment", "comment", "Comment", FieldKind::RICH_TEXT);
		} else {
			const auto other = IssueOf(state, row, "linked_issue_key", "linked_issue_id");
			if (other.id == issue.id) {
				throw InvalidInputException(Prefix() + issue.key + " cannot be linked to itself");
			}
			change.linked_id = other.id;
			change.linked_key = other.key;
			if (state.link_types.empty()) {
				LoadLinkTypes(context, state);
			}
			TypeOfRelation(state, row.at("relation").ToString(), change);
		}
		return change;
	}

	Catalog &catalog;
	const WriteTarget target;
	const Shape &shape;
	const std::map<string, idx_t> written; //!< column name to where the child's chunk has it
};

} // namespace

bool IsChildTable(const TableCatalogEntry &table) {
	return ShapeOf(table) != nullptr;
}

void RefuseChildChange(const TableCatalogEntry &table) {
	const auto shape = ShapeOf(table);
	if (shape) {
		throw BinderException(string("Jira ") + shape->table +
		                      " can only be inserted here. Change one with jira_request; deleting one needs a catalog "
		                      "with ALLOW_DELETE");
	}
}

PhysicalOperator &PlanChildInsert(PhysicalPlanGenerator &planner, LogicalInsert &op,
                                  optional_ptr<PhysicalOperator> source, WriteTarget target) {
	const auto &shape = *ShapeOf(op.table);
	if (op.on_conflict_info.action_type != OnConflictAction::THROW) { // 2.0 makes a MERGE of it
		RefuseMerge();
	}
	if (op.return_chunk) {
		throw BinderException("RETURNING is not supported on Jira: the keys are known after COMMIT. Read them with "
		                      "SELECT key FROM jira_last_commit()");
	}
	// which columns the INSERT names: as PlanIssueInsert
	std::map<string, idx_t> written;
	idx_t i = 0;
	for (auto &column : op.table.GetColumns().Logical()) {
		auto from = i++;
		if (!source) {
			break;
		}
		if (!op.column_index_map.empty()) {
			from = op.column_index_map[PhysicalIndex(from)];
			if (from == DConstants::INVALID_INDEX) {
				continue;
			}
		} else if (from < op.bound_defaults.size() && !op.bound_defaults[from]) {
			continue;
		}
		const auto name = duckdb_compat::Str(column.Name());
		const auto is_name = [&](const std::vector<string> &names) {
			return std::find(names.begin(), names.end(), name) != names.end();
		};
		if (!is_name(shape.optional) && std::none_of(shape.needed.begin(), shape.needed.end(), is_name)) {
			throw BinderException(string("INSERT ") + shape.table + "." + name + ": cannot be written; INSERT INTO " +
			                      shape.table + " takes " + shape.takes);
		}
		written.emplace(name, from);
	}
	std::vector<string> missing;
	for (auto &group : shape.needed) {
		if (std::none_of(group.begin(), group.end(), [&](const string &name) { return written.count(name) > 0; })) {
			missing.push_back(group[0]);
		}
	}
	if (!missing.empty()) {
		string names;
		for (size_t m = 0; m < missing.size(); m++) {
			names += (m == 0 ? "" : m + 1 == missing.size() ? " and " : ", ") + missing[m];
		}
		throw BinderException(string("INSERT INTO ") + shape.table + " needs " + shape.needs + "; " + names +
		                      (missing.size() == 1 ? " is missing" : " are missing"));
	}
	auto &insert = planner.Make<ChildInsert>(op.table.ParentCatalog(), std::move(target), shape, std::move(written),
	                                         op.estimated_cardinality);
	insert.children.push_back(*source);
	return insert;
}

} // namespace jira
} // namespace duckdb
