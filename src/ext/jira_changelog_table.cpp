// The table changelog: a row per changed field. changelog/bulkfetch takes a block of issues and pages over their
// changes; its answer names the issues by id alone, so their key and project come from the listing, or from a fetch of
// the block.
#include "jira_register.hpp"

#include "jira_changelog.hpp"
#include "jira_decode.hpp"
#include "jira_issue_fetch.hpp"
#include "jira_issue_scan.hpp"
#include "jira_json.hpp"
#include "jira_pushdown.hpp"

#include "duckdb_compat.hpp"

#include <algorithm>
#include <set>
#include <unordered_map>
#include <unordered_set>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace http = datazoo::http;

namespace {

using http::PageSource;
using http::PageStep;

constexpr size_t MOST_ISSUES = 1000;    // of one changelog/bulkfetch, and of an issue/bulkfetch of simple fields
constexpr size_t MOST_FIELD_IDS = 10;   // J-44

// ------------------------------------------------------------------ the table

//! AUTHOR and CREATED are of the change, MEMBER is a text of the changed field.
enum class From { ID, ISSUE_ID, ISSUE_KEY, PROJECT_KEY, AUTHOR, CREATED, MEMBER };

struct Column {
	string name;
	From from;
	const char *member; //!< in Jira's JSON
	FieldKind kind;
};

const vector<Column> &Columns() {
	static const vector<Column> columns {{"id", From::ID, "id", FieldKind::TEXT},
	                                     {"issue_id", From::ISSUE_ID, "", FieldKind::TEXT},
	                                     {"issue_key", From::ISSUE_KEY, "", FieldKind::TEXT},
	                                     {"project_key", From::PROJECT_KEY, "", FieldKind::TEXT},
	                                     {"author", From::AUTHOR, "author", FieldKind::USER},
	                                     {"created", From::CREATED, "created", FieldKind::TIMESTAMP},
	                                     {"field_id", From::MEMBER, "fieldId", FieldKind::TEXT},
	                                     {"field", From::MEMBER, "field", FieldKind::TEXT},
	                                     {"from_id", From::MEMBER, "from", FieldKind::TEXT},
	                                     {"from_text", From::MEMBER, "fromString", FieldKind::TEXT},
	                                     {"to_id", From::MEMBER, "to", FieldKind::TEXT},
	                                     {"to_text", From::MEMBER, "toString", FieldKind::TEXT}};
	return columns;
}

LogicalType TypeOf(const Column &column) {
	return jira::TypeOf(column.kind, RichText::TEXT);
}

// ------------------------------------------------------------------ the WHERE clause

//! The columns as ToPred knows them: the issue's id and key under the names that they have in `issues`, and for the
//! others a field that no issue has.
shared_ptr<const Metadata> ColumnsForFilters() {
	auto metadata = make_shared_ptr<Metadata>();
	for (auto &column : Columns()) {
		const auto name = column.from == From::ISSUE_ID    ? string("id")
		                  : column.from == From::ISSUE_KEY ? string("key")
		                                                   : "." + column.name;
		metadata->columns.push_back({name, name, "", column.kind});
		metadata->types.push_back(TypeOf(column));
	}
	return std::move(metadata);
}

//! What a filter says about the issue. Nothing on times: a link writes into the history of both issues, and may move
//! `updated` of only one.
Pred OfIssue(Pred pred) {
	if (pred.op == PredOp::AND || pred.op == PredOp::OR) {
		for (auto &child : pred.children) {
			child = OfIssue(std::move(child));
		}
		return pred;
	}
	if (pred.field_id == "issuekey") {
		return pred;
	}
	if (pred.field_id == ".project_key") {
		pred.field_id = "project";
		pred.kind = FieldKind::PROJECT;
		pred.part = FieldPart::KEY;
		return pred;
	}
	return Pred();
}

//! A filter that says which values field_id can have.
struct FieldFilter {
	string sql; //!< empty: a part of a larger filter
	vector<string> values;
};

void ReadFieldFilters(const Pred &pred, const string &sql, vector<FieldFilter> &out) {
	if (pred.op == PredOp::AND) {
		for (auto &child : pred.children) {
			ReadFieldFilters(child, "", out);
		}
		return;
	}
	if (pred.field_id != ".field_id" || (pred.op != PredOp::EQ && pred.op != PredOp::IN)) {
		return;
	}
	FieldFilter filter {sql, {}};
	for (auto &value : pred.values) {
		if (std::find(filter.values.begin(), filter.values.end(), value) == filter.values.end()) {
			filter.values.push_back(value);
		}
	}
	out.push_back(std::move(filter));
}

//! What is sent as fieldIds.
struct SentFields {
	bool nothing = false; //!< no change can match
	vector<string> ids;
	string sql; //!< of the filter they come from, for EXPLAIN
};

struct ChangelogBind : public TableFunctionData {
	IssueScanBind issues; //!< which ones are read
	vector<FieldFilter> field_filters;
	SentFields fields; //!< as planned, for EXPLAIN
};

//! The first filter that can be sent; DuckDB applies all of them. Only ids that the site lists: what Jira does with
//! another one is not known, and it could be an error.
SentFields FieldsNow(ClientContext &context, Site &site, const ChangelogBind &bind) {
	SentFields sent;
	if (bind.field_filters.empty() || !PushdownIsOn(context)) {
		return sent;
	}
	for (auto &filter : bind.field_filters) {
		if (filter.values.empty()) {
			sent.nothing = true;
			return sent;
		}
	}
	const auto metadata = MetadataOf(context, site, bind.issues.attached.options.rich_text);
	std::unordered_set<string> known;
	for (auto &column : metadata->columns) {
		known.insert(column.field_id);
	}
	for (auto &filter : bind.field_filters) {
		const bool all_known = std::all_of(filter.values.begin(), filter.values.end(),
		                                   [&](const string &value) { return known.count(value) > 0; });
		if (all_known && filter.values.size() <= MOST_FIELD_IDS) {
			sent.ids = filter.values;
			sent.sql = filter.sql;
			break;
		}
	}
	return sent;
}

void PushFilters(ClientContext &context, LogicalGet &get, FunctionData *bind_data,
                 vector<unique_ptr<Expression>> &filters) {
	auto &bind = bind_data->Cast<ChangelogBind>();
	const auto before = bind.field_filters.size();
	ChooseIssues(context, bind.issues, filters, [&](const Expression &filter) {
		auto pred = ToPred(filter, get, *bind.issues.metadata);
		ReadFieldFilters(pred, filter.ToString(), bind.field_filters);
		return OfIssue(std::move(pred));
	});
	if (bind.field_filters.size() != before) {
		bind.fields = FieldsNow(context, *bind.issues.attached.site, bind);
	}
}

InsertionOrderPreservingMap<string> ToString(TableFunctionToStringInput &input) {
	InsertionOrderPreservingMap<string> out;
	auto &bind = input.bind_data->Cast<ChangelogBind>();
	auto &sent = bind.issues.sent;
	const bool nothing = sent.nothing || bind.fields.nothing;
	out["JQL"] = DescribeJql(bind.issues);
	if (!bind.fields.ids.empty()) {
		out["Field Ids"] = StringUtil::Join(bind.fields.ids, ", ");
	}
	const string how = "changelog: a request per 1000 issues and page of changes";
	out["Reads"] = nothing ? "nothing" : sent.ids_or_keys.empty() ? "ids from the search, then " + how : how;
	auto unsent = sent.unsent;
	unsent.erase(std::remove(unsent.begin(), unsent.end(), bind.fields.sql), unsent.end());
	if (!unsent.empty() && !nothing) {
		out["Checked by DuckDB Alone"] = StringUtil::Join(unsent, "\n");
	}
	return out;
}

// ------------------------------------------------------------------ reading a block of issues

struct Issue {
	string id, key, project_key;
};

struct Row {
	shared_ptr<const Issue> issue;
	yyjson_val *change, *item;
};

//! Rows and the answers that they point into.
struct Batch {
	std::vector<JsonDoc> docs;
	std::vector<Row> rows;
};

//! What the blocks of one scan share; the Fetching is for the issues that a filter names.
struct Reading : public Fetching {
	Reading(ClientContext &context, const shared_ptr<Site> &site, const ChangelogBind &bind, Asked asked,
	        std::vector<std::string> field_ids, const vector<ColumnIndex> &indexes)
	    : Fetching(site, bind.issues.attached.options.projects, asked), context(context),
	      field_ids(std::move(field_ids)),
	      again(make_shared_ptr<Fetching>(site, bind.issues.attached.options.projects, Asked::IDS)) {
		for (auto &index : indexes) {
			const auto column = index.IsVirtualColumn() ? nullptr : &Columns()[index.GetPrimaryIndex()];
			columns.push_back(column);
			names = names || (column && (column->from == From::ISSUE_KEY || column->from == From::PROJECT_KEY));
		}
		for (auto fetching : {static_cast<Fetching *>(this), again.get()}) {
			fetching->fields = {"project"}; // brings the key, and PROJECTS is checked with it
			fetching->rule = {MOST_ISSUES, MOST_ISSUES};
		}
	}

	ClientContext &context; //!< for Decode, which runs only while the query does
	const std::vector<std::string> field_ids;
	vector<const Column *> columns; //!< null: DuckDB only counts
	bool names = false;             //!< key or project of the issues are read
	const shared_ptr<Fetching> again; //!< for a second look at issues

	void Decode(const Row &row, DataChunk &output, idx_t at) const {
		for (idx_t i = 0; i < columns.size(); i++) {
			auto &vector = output.data[i];
			const auto column = columns[i];
			if (!column) {
				vector.SetValue(at, Value(vector.GetType()));
				continue;
			}
			switch (column->from) {
			case From::ISSUE_ID:
				vector.SetValue(at, Value(row.issue->id));
				break;
			case From::ISSUE_KEY:
				vector.SetValue(at, Value(row.issue->key));
				break;
			case From::PROJECT_KEY:
				vector.SetValue(at, Value(row.issue->project_key));
				break;
			case From::CREATED: {
				const auto value = JsonMember(row.change, column->member);
				int64_t micros;
				const bool read = ReadChangeTime(value, micros);
				vector.SetValue(at,
				                read ? Value::TIMESTAMPTZ(timestamp_tz_t(micros)) : Value(vector.GetType()));
				if (!read && value && !yyjson_is_null(value)) {
					Refused(*column, row, value, vector);
				}
				break;
			}
			default: {
				const bool of_change = column->from == From::ID || column->from == From::AUTHOR;
				const auto value = JsonMember(of_change ? row.change : row.item, column->member);
				if (!DecodeField(value, column->kind, RichText::TEXT, vector, at)) {
					Refused(*column, row, value, vector);
				}
			}
			}
		}
	}

private:
	void Refused(const Column &column, const Row &row, yyjson_val *value, const Vector &out) const {
		RecordConversionFailure(context, "changelog", column.name, JsonText(row.change, "id"), value, out.GetType());
	}
};

//! The changes of one block of issues: for issues that a filter names, first their id, key and project; then the pages of
//! changelog/bulkfetch; with PROJECTS a second look at the issues that have changes, as one can have moved out since it
//! was listed; at last the proof of the login, if an answer lacked it.
class ChangelogBlock : public PageSource {
public:
	//! Of issues that a filter names by id or key.
	ChangelogBlock(shared_ptr<Reading> scan_p, std::vector<std::string> ids_or_keys)
	    : scan(std::move(scan_p)), proof(scan->site), named(new IssueFetch(scan, std::move(ids_or_keys))) {
	}
	//! Of listed issues.
	ChangelogBlock(shared_ptr<Reading> scan_p, std::vector<IssueListing::Listed> block)
	    : scan(std::move(scan_p)), proof(scan->site) {
		const bool from_listing = scan->names && !IsLimited(scan->scope); // else the second look brings them
		for (auto &listed : block) {
			if (from_listing && (listed.key.empty() || listed.project_key.empty())) {
				throw IOException("Jira's search: issue " + listed.id + " came without its key or project");
			}
			Add(listed.id, listed.key, listed.project_key);
		}
	}

	Request Next() override {
		auto &api = scan->site->Api();
		if (named) {
			request = named->Next();
		} else if (!ids.empty() && !read_all) {
			request = api.Changelogs(ids, scan->field_ids, cursor.Token());
		} else if (second_look) {
			request = second_look->Next();
		} else {
			request = api.Myself();
		}
		return request;
	}

	PageStep Accept(Response &answer) override {
		ready = Batch();
		at = 0;
		if (named) {
			std::vector<Issue> found;
			if (!Names(*named, answer, found)) {
				return PageStep::SMALLER_PAGE;
			}
			for (auto &issue : found) {
				Add(issue.id, issue.key, issue.project_key);
			}
			if (named->IsDone()) {
				named.reset();
			}
		} else if (!ids.empty() && !read_all) {
			AcceptChanges(answer);
		} else if (second_look) {
			if (!AcceptSecondLook(answer)) {
				return PageStep::SMALLER_PAGE;
			}
		} else {
			proof.Settle(answer);
		}
		const bool done = !named && (ids.empty() || read_all) && !second_look;
		// no row before the proof: with a LIMIT nobody would ask for it
		if (!proof.IsOpen() && (done || !IsLimited(scan->scope))) {
			ready = std::move(held);
			held = Batch();
		}
		return done && !proof.IsOpen() ? PageStep::DONE : PageStep::MORE;
	}

	PageStep Failed(const Outcome &outcome) override {
		const auto fetch = named ? named.get() : read_all ? second_look.get() : nullptr;
		if (fetch && fetch->Failed(outcome)) {
			return PageStep::SMALLER_PAGE;
		}
		scan->site->NoAnswer(request, outcome);
	}

	void Decode(DataChunk &output) override {
		const auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, ready.rows.size() - at);
		for (idx_t row = 0; row < count; row++) {
			scan->Decode(ready.rows[at + row], output, row);
		}
		at += count;
		duckdb_compat::SetChildCardinality(output, count);
		if (at == ready.rows.size()) {
			ready = Batch(); // the memory of the answers; the texts are copied
			at = 0;
		}
	}

private:
	void Add(const string &id, const string &key, const string &project_key) {
		ids.push_back(id);
		issues[id] = make_shared_ptr<Issue>(Issue {id, key, project_key});
	}

	//! The issues of one answer of a fetch. False: it was too much, and the fetch asks for less.
	bool Names(IssueFetch &fetch, Response &answer, std::vector<Issue> &out) {
		FetchedPage page;
		if (!fetch.Accept(answer, proof, page)) {
			return false;
		}
		for (auto &found : page.issues) {
			Issue issue {JsonText(found, "id"), JsonText(found, "key"),
			             JsonText(JsonMember(JsonMember(found, "fields"), "project"), "key")};
			if (issue.project_key.empty()) {
				throw IOException("Jira's issue/bulkfetch: issue " + issue.id + " came without its project");
			}
			out.push_back(std::move(issue));
		}
		return true;
	}

	void AcceptChanges(Response &answer) {
		scan->site->CheckAnswer(request, answer);
		proof.Look(answer);
		ChangelogPage page;
		std::string error;
		if (!ReadBulkChangelog(answer.body, page, error)) {
			throw IOException(error);
		}
		const auto state = cursor.Advance(page);
		if (state == ChangelogCursor::State::FAILED) {
			throw IOException(cursor.Error());
		}
		for (auto &change : page.changes) {
			const auto issue = issues.find(change.issue_id);
			if (issue == issues.end()) {
				throw IOException("Jira's changelog/bulkfetch: the answer has changes of issue " + change.issue_id +
				                  ", which was not asked for");
			}
			for (auto item : change.items) {
				held.rows.push_back({issue->second, change.value, item});
			}
		}
		held.docs.push_back(std::move(page.doc));
		read_all = state == ChangelogCursor::State::DONE;
		if (read_all && IsLimited(scan->scope) && !held.rows.empty()) {
			std::set<string> changed;
			for (auto &row : held.rows) {
				changed.insert(row.issue->id);
			}
			second_look.reset(new IssueFetch(scan->again, {changed.begin(), changed.end()}));
		}
	}

	bool AcceptSecondLook(Response &answer) {
		std::vector<Issue> found;
		if (!Names(*second_look, answer, found)) {
			return false;
		}
		for (auto &issue : found) {
			*issues.at(issue.id) = issue;
			inside.insert(issue.id);
		}
		if (second_look->IsDone()) { // the others are gone, or moved out of PROJECTS
			held.rows.erase(std::remove_if(held.rows.begin(), held.rows.end(),
			                               [&](const Row &row) { return !inside.count(row.issue->id); }),
			                held.rows.end());
			second_look.reset();
		}
		return true;
	}

	const shared_ptr<Reading> scan;
	LoginProof proof;
	std::unique_ptr<IssueFetch> named; //!< until the named issues are found
	std::vector<std::string> ids;      //!< whose changes are asked for
	std::unordered_map<string, shared_ptr<Issue>> issues;
	ChangelogCursor cursor;
	bool read_all = false; //!< every page of changes
	std::unique_ptr<IssueFetch> second_look;
	std::unordered_set<string> inside; //!< seen by the second look
	Request request;                   //!< sent last
	Batch held;                        //!< not to be shown yet
	Batch ready;
	idx_t at = 0; //!< how many of them DuckDB has
};

// ------------------------------------------------------------------ the table function

struct ChangelogState : public GlobalTableFunctionState {
	unique_ptr<http::PagedScan> pages; //!< null: no row can match
	idx_t MaxThreads() const override {
		return pages ? pages->MaxThreads() : 1;
	}
};

struct ChangelogLocal : public LocalTableFunctionState {
	http::PagedScan::Local pages;
};

unique_ptr<GlobalTableFunctionState> InitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ChangelogBind>();
	auto state = make_uniq<ChangelogState>();
	const auto site = PresentSite(context, *bind.issues.attached.site); // the statement can be an old, prepared one
	const auto sent = SentNow(context, *site, bind.issues);
	if (sent.nothing) {
		return std::move(state);
	}
	const auto fields = FieldsNow(context, *site, bind);
	if (fields.nothing) {
		return std::move(state);
	}
	const auto scan = make_shared_ptr<Reading>(context, site, bind, sent.asked, fields.ids, input.column_indexes);
	auto options = site->ScanOptions(context);
	site->Me(context); // LoginProof compares with it
	GiveUpHeavyBlocks(options.policy);
	if (!sent.ids_or_keys.empty()) {
		ReadBlocks(options, *scan, bind.issues, sent, [scan](std::vector<std::string> ids_or_keys) {
			return std::unique_ptr<PageSource>(new ChangelogBlock(scan, std::move(ids_or_keys)));
		});
	} else {
		// Without PROJECTS the listing brings key and project, 100 issues a page instead of 5000.
		std::vector<std::string> listed;
		if (scan->names && !IsLimited(scan->scope)) {
			listed = {"project"};
		}
		ListIssues(options, *scan, bind.issues, sent, std::move(listed),
		           [scan](std::vector<IssueListing::Listed> block) {
			           return std::unique_ptr<PageSource>(new ChangelogBlock(scan, std::move(block)));
		           });
	}
	state->pages = make_uniq<http::PagedScan>(context, std::move(options), "Jira cannot be reached");
	return std::move(state);
}

unique_ptr<LocalTableFunctionState> InitLocal(ExecutionContext &, TableFunctionInitInput &,
                                              GlobalTableFunctionState *) {
	return make_uniq<ChangelogLocal>();
}

void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<ChangelogState>();
	if (state.pages) {
		state.pages->Read(context, input, input.local_state->Cast<ChangelogLocal>().pages, output);
	}
}

OperatorPartitionData Partition(ClientContext &, TableFunctionGetPartitionInput &input) {
	return http::PagedScan::Partition(input.local_state->Cast<ChangelogLocal>().pages);
}

} // namespace

void AddChangelogTable(vector<TableSpec> &out) {
	TableSpec spec;
	spec.name = "changelog";
	for (auto &column : Columns()) {
		spec.columns.push_back(column.name);
		spec.types.push_back(TypeOf(column));
	}
	spec.bind = [](ClientContext &, const Attached &attached) -> unique_ptr<FunctionData> {
		auto bind = make_uniq<ChangelogBind>();
		bind->issues.attached = attached;
		bind->issues.metadata = ColumnsForFilters();
		return std::move(bind);
	};
	spec.function = [] {
		TableFunction function(duckdb_compat::FunctionName("jira_changelog"), {}, Scan, nullptr, InitGlobal, InitLocal);
		function.projection_pushdown = true;
		function.pushdown_complex_filter = PushFilters;
		function.to_string = ToString;
		function.get_partition_data = Partition; // the order of the listing
		RefuseCopies(function);
		return function;
	};
	out.push_back(std::move(spec));
}

} // namespace jira
} // namespace duckdb
