// The tables comments, worklogs and attachments. Jira lists none of them for a site: the issues are listed first, and a
// block of issues brings the few comments that Jira puts into each. If an issue has more, all of them are read from its
// own list. Its files come all at once (J-195).
#include "jira_register.hpp"

#include "jira_attachments.hpp"
#include "jira_decode.hpp"
#include "jira_error.hpp"
#include "jira_issue_fetch.hpp"
#include "jira_issue_scan.hpp"
#include "jira_json.hpp"
#include "jira_pushdown.hpp"

#include "duckdb_compat.hpp"

#include <deque>
#include <unordered_map>
#include <unordered_set>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace http = datazoo::http;

namespace {

using http::PageSource;
using http::PageStep;

//! How often the list of one issue is begun, if comments are deleted while it is read.
constexpr int MOST_BEGINNINGS = 4;

// ------------------------------------------------------------------ the three tables

struct Column {
	//! MEMBER: a value of the comment that DecodeField can read.
	enum class From { ISSUE_ID, ISSUE_KEY, PROJECT_KEY, MEMBER, WHOLE, VISIBILITY };
	string name;
	From from;
	const char *member; //!< of the comment, in Jira's JSON
	FieldKind kind;
};

struct ChildTable {
	string name;       // also of the member that is the list
	const char *field; // of the issue
	vector<Column> columns;
	bool complete = false; //!< the list inside an issue is all of it, a plain list without a total
};

const ChildTable &Comments() {
	using From = Column::From;
	static const ChildTable table {"comments",
	                               "comment",
	                               {{"id", From::MEMBER, "id", FieldKind::TEXT},
	                                {"issue_id", From::ISSUE_ID, "", FieldKind::TEXT},
	                                {"issue_key", From::ISSUE_KEY, "", FieldKind::TEXT},
	                                {"project_key", From::PROJECT_KEY, "", FieldKind::TEXT},
	                                {"author", From::MEMBER, "author", FieldKind::USER},
	                                {"update_author", From::MEMBER, "updateAuthor", FieldKind::USER},
	                                {"body", From::MEMBER, "body", FieldKind::RICH_TEXT},
	                                {"created", From::MEMBER, "created", FieldKind::TIMESTAMP},
	                                {"updated", From::MEMBER, "updated", FieldKind::TIMESTAMP},
	                                {"visibility", From::VISIBILITY, "visibility", FieldKind::JSON}}};
	return table;
}

const ChildTable &Worklogs() {
	using From = Column::From;
	static const ChildTable table {"worklogs",
	                               "worklog",
	                               {{"id", From::MEMBER, "id", FieldKind::TEXT},
	                                {"issue_id", From::ISSUE_ID, "", FieldKind::TEXT},
	                                {"issue_key", From::ISSUE_KEY, "", FieldKind::TEXT},
	                                {"project_key", From::PROJECT_KEY, "", FieldKind::TEXT},
	                                {"author", From::MEMBER, "author", FieldKind::USER},
	                                {"update_author", From::MEMBER, "updateAuthor", FieldKind::USER},
	                                {"comment", From::MEMBER, "comment", FieldKind::RICH_TEXT},
	                                {"started", From::MEMBER, "started", FieldKind::TIMESTAMP},
	                                {"time_spent_seconds", From::WHOLE, "timeSpentSeconds", FieldKind::NUMBER},
	                                {"created", From::MEMBER, "created", FieldKind::TIMESTAMP},
	                                {"updated", From::MEMBER, "updated", FieldKind::TIMESTAMP}}};
	return table;
}

const ChildTable &Attachments() {
	using From = Column::From;
	static const ChildTable table {"attachments",
	                               "attachment",
	                               {{"id", From::MEMBER, "id", FieldKind::TEXT},
	                                {"issue_id", From::ISSUE_ID, "", FieldKind::TEXT},
	                                {"issue_key", From::ISSUE_KEY, "", FieldKind::TEXT},
	                                {"project_key", From::PROJECT_KEY, "", FieldKind::TEXT},
	                                {"filename", From::MEMBER, "filename", FieldKind::TEXT},
	                                {"mime_type", From::MEMBER, "mimeType", FieldKind::TEXT},
	                                {"size", From::WHOLE, "size", FieldKind::NUMBER},
	                                {"author", From::MEMBER, "author", FieldKind::USER},
	                                {"created", From::MEMBER, "created", FieldKind::TIMESTAMP}},
	                               true};
	return table;
}

LogicalType TypeOf(const Column &column) {
	switch (column.from) {
	case Column::From::WHOLE:
		return LogicalType::BIGINT;
	case Column::From::VISIBILITY:
		return LogicalType::STRUCT({{"type", LogicalType::VARCHAR}, {"value", LogicalType::VARCHAR}});
	default:
		return TypeOf(column.kind, RichText::TEXT);
	}
}

// ------------------------------------------------------------------ values

//! {type, value} of who may read a comment; absent: everybody who sees the issue. False: something else.
bool ReadVisibility(yyjson_val *value, const LogicalType &type, Value &out) {
	const auto kind = JsonMember(value, "type"), whom = JsonMember(value, "value");
	const bool named = yyjson_is_str(whom);
	if (!yyjson_is_str(kind) || !(named || !whom || yyjson_is_null(whom))) {
		return false;
	}
	out = Value::STRUCT(type, {Value(JsonText(kind)), named ? Value(JsonText(whom)) : Value(LogicalType::VARCHAR)});
	return true;
}

bool ReadWhole(yyjson_val *value, Value &out) {
	if (!yyjson_is_int(value) || (yyjson_is_uint(value) && yyjson_get_uint(value) > uint64_t(INT64_MAX))) {
		return false;
	}
	out = Value::BIGINT(yyjson_get_sint(value));
	return true;
}

//! False: the value did not fit; it is NULL then.
bool Decode(yyjson_val *value, const Column &column, RichText rich_text, Vector &out, idx_t row) {
	if (column.from == Column::From::MEMBER) {
		return DecodeField(value, column.kind, rich_text, out, row);
	}
	Value read(out.GetType());
	const bool fits =
	    !value || yyjson_is_null(value) ||
	    (column.from == Column::From::WHOLE ? ReadWhole(value, read) : ReadVisibility(value, out.GetType(), read));
	out.SetValue(row, fits ? read : Value(out.GetType()));
	return fits;
}

// ------------------------------------------------------------------ what Jira answers

struct Issue {
	string id, key, project_key;
};

struct Row {
	shared_ptr<const Issue> issue;
	yyjson_val *value;
};

//! Rows and the answers that they point into.
struct Batch {
	std::vector<JsonDoc> docs;
	std::vector<Row> rows;

	void Add(Batch &&more) {
		for (auto &doc : more.docs) {
			docs.push_back(std::move(doc));
		}
		rows.insert(rows.end(), more.rows.begin(), more.rows.end());
	}
};

//! {"comments": [...], "total": 25}, inside an issue or as a page of its own list.
struct Listed {
	std::vector<yyjson_val *> rows;
	std::vector<string> ids; //!< of the rows, each once
	uint64_t total = 0;
};

Listed ReadList(yyjson_val *holder, const ChildTable &table, const string &issue_id) {
	const auto fail = [&](const string &what) {
		throw IOException("Jira's " + table.name + " of issue " + issue_id + " " + what);
	};
	const auto list = JsonMember(holder, table.name.c_str()), total = JsonMember(holder, "total");
	if (!yyjson_is_arr(list) || !yyjson_is_uint(total)) {
		fail("came without a list or its total, so some could be missing");
	}
	Listed out;
	out.total = yyjson_get_uint(total);
	std::unordered_set<string> known;
	size_t i, n;
	yyjson_val *row;
	yyjson_arr_foreach(list, i, n, row) {
		const auto id = JsonText(row, "id");
		uint64_t number;
		if (!ParseIssueId(id, number)) { // their ids look the same
			fail("came with one that has no usable id");
		}
		if (!known.insert(id).second) {
			fail("came with " + id + " twice, so another could be missing");
		}
		out.rows.push_back(row);
		out.ids.push_back(id);
	}
	return out;
}

//! Reads the list of one issue, whose pages are told by position. Each page begins with the last comment of the one
//! before: if another one stands there, an earlier one was deleted, and one that was not read yet moved to a place
//! that was. Then the list is read from its beginning once more.
class OwnList {
public:
	OwnList(shared_ptr<const Issue> issue, const ChildTable &table) : issue(std::move(issue)), table(&table) {
	}

	size_t Start() const {
		return start;
	}
	const string &IssueId() const {
		return issue->id;
	}
	//! The body of a page. False: another one follows.
	bool Read(const string &body, Batch &out) {
		JsonDoc doc(
		    yyjson_read_opts(const_cast<char *>(body.data()), body.size(), YYJSON_READ_BIGNUM_AS_RAW, nullptr, nullptr),
		    yyjson_doc_free);
		if (!doc) {
			throw IOException("Jira's " + table->name + " of issue " + issue->id + ": the answer is not valid JSON");
		}
		const auto page = ReadList(JsonRoot(doc), *table, issue->id);
		for (size_t i = 0; i < page.rows.size(); i++) {
			if (seen.insert(page.ids[i]).second) {
				out.rows.push_back({issue, page.rows[i]});
			}
		}
		out.docs.push_back(std::move(doc));

		if (!last.empty() && (page.ids.empty() || page.ids[0] != last)) {
			if (++beginnings == MOST_BEGINNINGS) {
				throw IOException("The " + table->name + " of issue " + issue->key +
				                  " changed each time while they were read, so some could be missing. Run the "
				                  "statement again");
			}
			start = 0;
			last.clear();
			return false;
		}
		const auto end = start + page.ids.size();
		if (end >= page.total) {
			return true;
		}
		if (page.ids.size() < 2) { // nothing new, or no place for the one that the next page begins with
			throw IOException("Jira's " + table->name + " of issue " + issue->key +
			                  " ended early: " + std::to_string(end) + " of " + std::to_string(page.total) +
			                  " came; the result would be incomplete. The others may be " + table->name +
			                  " that this login may not see");
		}
		start = end - 1;
		last = page.ids.back();
		return false;
	}

private:
	shared_ptr<const Issue> issue;
	const ChildTable *table;
	size_t start = 0;                //!< of the next page
	string last;                     //!< what stood there; empty: this is a beginning
	int beginnings = 0;              //!< given up
	std::unordered_set<string> seen; //!< handed out
};

// ------------------------------------------------------------------ reading a block of issues

struct ChildBind : public FixedTableBind {
	const ChildTable *table = nullptr;
	IssueScanBind issues; //!< which ones are read
};

//! What the blocks of one scan share.
struct Reading : public Fetching {
	Reading(ClientContext &context, const shared_ptr<Site> &site, const ChildBind &bind, Asked asked,
	        const vector<ColumnIndex> &indexes)
	    : Fetching(site, bind.issues.attached.options.projects, asked), context(context), table(*bind.table),
	      rich_text(bind.issues.attached.options.rich_text),
	      projects(make_shared_ptr<Fetching>(site, bind.issues.attached.options.projects, Asked::IDS)) {
		fields = {"project", table.field}; // the project also for project_key
		rule = RuleFor({{"", table.field, "", FieldKind::JSON}});
		projects->fields = {"project"};
		std::unordered_set<string> read;
		for (auto &index : indexes) {
			const auto column = index.IsVirtualColumn() ? nullptr : &table.columns[index.GetPrimaryIndex()];
			outputs.push_back({column, column && !read.insert(column->name).second});
		}
	}

	struct Output {
		const Column *column; //!< null: DuckDB only counts
		bool again;           //!< the same one was there before
	};

	ClientContext &context; //!< for Decode, which runs only while the query does
	const ChildTable &table;
	const RichText rich_text;
	vector<Output> outputs;
	const shared_ptr<Fetching> projects; //!< for a second look at issues

	void Decode(const Row &row, DataChunk &output, idx_t at) const {
		for (idx_t i = 0; i < outputs.size(); i++) {
			auto &vector = output.data[i];
			const auto column = outputs[i].column;
			if (!column) {
				vector.SetValue(at, Value(vector.GetType()));
				continue;
			}
			switch (column->from) {
			case Column::From::ISSUE_ID:
				vector.SetValue(at, Value(row.issue->id));
				break;
			case Column::From::ISSUE_KEY:
				vector.SetValue(at, Value(row.issue->key));
				break;
			case Column::From::PROJECT_KEY:
				vector.SetValue(at, Value(row.issue->project_key));
				break;
			default: {
				const auto value = JsonMember(row.value, column->member);
				if (!jira::Decode(value, *column, rich_text, vector, at) && !outputs[i].again) {
					RecordConversionFailure(context, table.name, column->name, JsonText(row.value, "id"), value,
					                        vector.GetType());
				}
			}
			}
		}
	}
};

//! The comments of one block of issues: first the issues; then the lists of those that have more comments than came;
//! then, where it matters, a second look at these issues, as a list does not say to which project it belongs, nor
//! whether it is missing because its issue is gone; at last the proof of the login, if an answer lacked it.
class ChildBlock : public PageSource {
public:
	ChildBlock(shared_ptr<Reading> scan_p, std::vector<std::string> ids)
	    : scan(std::move(scan_p)), issues(scan, std::move(ids)), proof(scan->site) {
	}

	Request Next() override {
		auto &api = scan->site->Api();
		if (!issues.IsDone()) {
			request = issues.Next();
		} else if (!lists.empty()) {
			request = api.OfIssue(lists.front().IssueId(), &scan->table == &Comments(), lists.front().Start());
		} else if (!unsure.empty()) {
			if (!second_look) {
				std::vector<std::string> ids;
				for (auto &issue : unsure) {
					ids.push_back(issue.first);
				}
				second_look.reset(new IssueFetch(scan->projects, std::move(ids)));
			}
			request = second_look->Next();
		} else {
			request = api.Myself();
		}
		return request;
	}

	PageStep Accept(Response &answer) override {
		ready = Batch();
		at = 0;
		bool enough = true;
		if (!issues.IsDone()) {
			enough = AcceptIssues(answer);
		} else if (!lists.empty()) {
			AcceptList(answer);
		} else if (!unsure.empty()) {
			enough = AcceptSecondLook(answer);
		} else {
			proof.Settle(answer);
		}
		if (!enough) {
			return PageStep::SMALLER_PAGE;
		}
		if (!proof.IsOpen()) { // no row before: with a LIMIT nobody would ask for the proof
			ready = std::move(held);
			held = Batch();
		}
		return issues.IsDone() && lists.empty() && unsure.empty() && !proof.IsOpen() ? PageStep::DONE : PageStep::MORE;
	}

	PageStep Failed(const Outcome &outcome) override {
		const auto fetch = !issues.IsDone() ? &issues : lists.empty() ? second_look.get() : nullptr;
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
	//! An issue whose list was read, or refused, and that has to be looked at again.
	struct Unsure {
		Batch rows;
		Request asked;
		std::unique_ptr<Response> refused; //!< a 404 to `asked`
	};

	bool AcceptIssues(Response &answer) {
		FetchedPage page;
		if (!issues.Accept(answer, proof, page)) {
			return false;
		}
		for (auto &found : page.issues) {
			const auto fields = JsonMember(found, "fields");
			auto issue = make_shared_ptr<Issue>();
			issue->id = JsonText(found, "id");
			issue->key = JsonText(found, "key");
			issue->project_key = JsonText(JsonMember(fields, "project"), "key");
			if (issue->project_key.empty()) {
				throw IOException("Jira's issue/bulkfetch: issue " + issue->id + " came without its project");
			}
			if (scan->table.complete) {
				// a <> is not sent to the search, so it would not keep the project from being read
				const auto way_on =
				    ": name the other projects you need, as in WHERE project_key IN ('ABC', 'XYZ'). A <> or "
				    "NOT IN does not keep " +
				    issue->project_key + " from being read";
				for (auto &row : ReadFiles(fields, issue->id, issue->key, issue->project_key, way_on)) {
					held.rows.push_back({issue, row});
				}
				continue;
			}
			const auto inside = JsonMember(fields, scan->table.field);
			if (!inside || yyjson_is_null(inside)) { // it does not say that there are none
				lists.emplace_back(std::move(issue), scan->table);
				continue;
			}
			const auto listed = ReadList(inside, scan->table, issue->id);
			if (listed.rows.size() != listed.total) {
				lists.emplace_back(std::move(issue), scan->table); // from its start, so that it is of one piece
				continue;
			}
			for (auto &row : listed.rows) {
				held.rows.push_back({issue, row});
			}
		}
		held.docs.push_back(std::move(page.doc));
		return true;
	}

	void AcceptList(Response &answer) {
		auto &list = lists.front();
		const auto id = list.IssueId();
		if (answer.status == 404 && ParseError(404, answer.body).kind == ErrorKind::NOT_FOUND) {
			proof.Look(answer);
			auto &issue = unsure[id];
			issue.asked = request;
			issue.refused.reset(new Response(std::move(answer)));
			lists.pop_front();
			return;
		}
		scan->site->CheckAnswer(request, answer);
		proof.Look(answer);
		Batch rows;
		const bool all = list.Read(answer.body, rows);
		(IsLimited(scan->scope) ? unsure[id].rows : held).Add(std::move(rows));
		if (all) {
			lists.pop_front();
		}
	}

	bool AcceptSecondLook(Response &answer) {
		FetchedPage page;
		if (!second_look->Accept(answer, proof, page)) {
			return false;
		}
		for (auto &found : page.issues) {
			auto &issue = unsure[JsonText(found, "id")];
			if (issue.refused) { // it is there, so its comments would be missing
				scan->site->CheckAnswer(issue.asked, *issue.refused);
			}
			held.Add(std::move(issue.rows));
		}
		if (second_look->IsDone()) { // the others are gone, or moved out of PROJECTS
			unsure.clear();
		}
		return true;
	}

	const shared_ptr<Reading> scan;
	IssueFetch issues;
	std::deque<OwnList> lists; //!< still to be read
	std::unordered_map<string, Unsure> unsure;
	std::unique_ptr<IssueFetch> second_look;
	LoginProof proof;
	Request request; //!< sent last
	Batch held;      //!< not to be shown yet
	Batch ready;
	idx_t at = 0; //!< how many of them DuckDB has
};

// ------------------------------------------------------------------ the WHERE clause

//! The columns as ToPred knows them: the issue's id and key under the names that they have in `issues`, and for the
//! others a field that no issue has.
shared_ptr<const Metadata> ColumnsForFilters(const ChildTable &table) {
	auto metadata = make_shared_ptr<Metadata>();
	for (auto &column : table.columns) {
		const auto name = column.from == Column::From::ISSUE_ID    ? string("id")
		                  : column.from == Column::From::ISSUE_KEY ? string("key")
		                                                           : "." + column.name;
		metadata->columns.push_back({name, name, "", column.kind});
		metadata->types.push_back(TypeOf(column));
	}
	return std::move(metadata);
}

//! What a filter on comments says about their issue. A new comment moves `updated` of its issue (J-47), so the issue
//! was updated then or later. What editing one does is not known, so nothing follows from the comment's own `updated`.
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
	if (pred.field_id == ".created" && (pred.op == PredOp::GE || pred.op == PredOp::GT)) {
		pred.field_id = "updated";
		return pred;
	}
	return Pred();
}

void PushFilters(ClientContext &context, LogicalGet &get, FunctionData *bind_data,
                 vector<unique_ptr<Expression>> &filters) {
	auto &bind = bind_data->Cast<ChildBind>().issues;
	ChooseIssues(context, bind, filters,
	             [&](const Expression &filter) { return OfIssue(ToPred(filter, get, *bind.metadata)); });
}

InsertionOrderPreservingMap<string> ToString(TableFunctionToStringInput &input) {
	InsertionOrderPreservingMap<string> out;
	auto &bind = input.bind_data->Cast<ChildBind>();
	auto &sent = bind.issues.sent;
	out["JQL"] = DescribeJql(bind.issues);
	const auto how = bind.table->name + ": a request per 100 issues" +
	                 (bind.table->complete ? "" : ", and more for each issue that has many");
	out["Reads"] = sent.nothing ? "nothing" : sent.ids_or_keys.empty() ? "ids from the search, then " + how : how;
	if (!sent.unsent.empty() && !sent.nothing) {
		out["Checked by DuckDB Alone"] = StringUtil::Join(sent.unsent, "\n");
	}
	return out;
}

// ------------------------------------------------------------------ the table functions

struct ChildState : public GlobalTableFunctionState {
	unique_ptr<http::PagedScan> pages; //!< null: no row can match
	idx_t MaxThreads() const override {
		return pages ? pages->MaxThreads() : 1;
	}
};

struct ChildLocal : public LocalTableFunctionState {
	http::PagedScan::Local pages;
};

unique_ptr<GlobalTableFunctionState> InitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ChildBind>();
	auto state = make_uniq<ChildState>();
	const auto site = PresentSite(context, *bind.issues.attached.site); // the statement can be an old, prepared one
	const auto sent = SentNow(context, *site, bind.issues);
	const auto unread = BeginUnread(context, sent);
	if (sent.nothing) {
		return std::move(state);
	}
	const auto scan = make_shared_ptr<Reading>(context, site, bind, sent.asked, input.column_indexes);
	scan->unread = scan->projects->unread = unread;
	auto options = site->ScanOptions(context);
	site->Me(context); // LoginProof compares with it
	GiveUpHeavyBlocks(options.policy);
	ReadBlocks(options, *scan, bind.issues, sent, [scan](std::vector<std::string> ids, bool) {
		return std::unique_ptr<PageSource>(new ChildBlock(scan, std::move(ids)));
	});
	state->pages = make_uniq<http::PagedScan>(context, std::move(options), "Jira cannot be reached");
	return std::move(state);
}

unique_ptr<LocalTableFunctionState> InitLocal(ExecutionContext &, TableFunctionInitInput &,
                                              GlobalTableFunctionState *) {
	return make_uniq<ChildLocal>();
}

void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<ChildState>();
	if (state.pages) {
		state.pages->Read(context, input, input.local_state->Cast<ChildLocal>().pages, output);
	}
}

OperatorPartitionData Partition(ClientContext &, TableFunctionGetPartitionInput &input) {
	return http::PagedScan::Partition(input.local_state->Cast<ChildLocal>().pages);
}

TableSpec SpecOf(const ChildTable &table) {
	TableSpec spec;
	spec.name = table.name;
	if (table.complete) {
		spec.comment = "The files of issues, without their bytes. Their bytes: jira_attachment_content('<catalog>', "
		               "'<issue key>'). A new file: INSERT INTO <catalog>.uploads (issue_key, filename, content)";
	}
	for (auto &column : table.columns) {
		spec.columns.push_back(column.name);
		spec.types.push_back(TypeOf(column));
		if (column.kind == FieldKind::RICH_TEXT) {
			spec.rich_text.push_back(column.name);
		}
	}
	spec.bind = [&table](ClientContext &, const Attached &attached) -> unique_ptr<FunctionData> {
		auto bind = make_uniq<ChildBind>();
		bind->table = &table;
		bind->issues.attached = attached;
		bind->issues.metadata = ColumnsForFilters(table);
		return std::move(bind);
	};
	spec.function = [&table] {
		TableFunction function(duckdb_compat::FunctionName("jira_" + table.name), {}, Scan, nullptr, InitGlobal,
		                       InitLocal);
		function.projection_pushdown = true;
		function.pushdown_complex_filter = PushFilters;
		function.to_string = ToString;
		function.get_partition_data = Partition; // the order of the listing
		RefuseCopies(function);
		return function;
	};
	return spec;
}

} // namespace

void AddCommentTables(vector<TableSpec> &out) {
	out.push_back(SpecOf(Comments()));
	out.push_back(SpecOf(Worklogs()));
	out.push_back(SpecOf(Attachments()));
}

} // namespace jira
} // namespace duckdb
