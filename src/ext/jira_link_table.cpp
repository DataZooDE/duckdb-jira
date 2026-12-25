// The table links. Jira lists no links for a site: the issues are listed first, and a block of issues brings all links
// of each in the field issuelinks (J-53, J-67). A link is a row for each of its ends whose issue is read.
#include "jira_register.hpp"

#include "jira_decode.hpp"
#include "jira_error.hpp"
#include "jira_issue_fetch.hpp"
#include "jira_issue_scan.hpp"
#include "jira_json.hpp"
#include "jira_links.hpp"
#include "jira_pushdown.hpp"

#include "duckdb_compat.hpp"

#include <unordered_set>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace http = datazoo::http;

namespace {

using http::PageSource;
using http::PageStep;

// ------------------------------------------------------------------ the table

enum class From { ID, ISSUE_ID, ISSUE_KEY, PROJECT_KEY, TYPE, DIRECTION, RELATION, LINKED_ID, LINKED_KEY };

struct Column {
	const char *name;
	From from;
};

const vector<Column> &Columns() {
	static const vector<Column> columns {{"id", From::ID},
	                                     {"issue_id", From::ISSUE_ID},
	                                     {"issue_key", From::ISSUE_KEY},
	                                     {"project_key", From::PROJECT_KEY},
	                                     {"type", From::TYPE},
	                                     {"direction", From::DIRECTION},
	                                     {"relation", From::RELATION},
	                                     {"linked_issue_id", From::LINKED_ID},
	                                     {"linked_issue_key", From::LINKED_KEY}};
	return columns;
}

FieldKind KindOf(From from) {
	return from == From::TYPE ? FieldKind::NAMED : FieldKind::TEXT; // NAMED: {id, name}
}

LogicalType TypeOf(From from) {
	return TypeOf(KindOf(from), RichText::TEXT);
}

// ------------------------------------------------------------------ what Jira answers

struct Issue {
	string id, key, project_key;
};

struct Row {
	shared_ptr<const Issue> issue;
	IssueLink link;
};

//! Rows and the answers that they point into.
struct Batch {
	std::vector<JsonDoc> docs;
	std::vector<Row> rows;
};

// ------------------------------------------------------------------ reading a block of issues

struct LinkBind : public FixedTableBind {
	IssueScanBind issues; //!< which ones are read
};

//! What the blocks of one scan share.
struct Reading : public Fetching {
	Reading(ClientContext &context, const shared_ptr<Site> &site, const LinkBind &bind, Asked asked,
	        const vector<ColumnIndex> &indexes)
	    : Fetching(site, bind.issues.attached.options.projects, asked), context(context) {
		fields = {"project", "issuelinks"};                          // the project also for project_key
		rule = BlockRule {ISSUES_OF_ANY_FIELD, ISSUES_OF_ANY_FIELD}; // issuelinks allows no more (J-66)
		std::unordered_set<idx_t> read;
		for (auto &index : indexes) {
			const auto column = index.IsVirtualColumn() ? nullptr : &Columns()[index.GetPrimaryIndex()];
			outputs.push_back({column, column && !read.insert(index.GetPrimaryIndex()).second});
		}
	}

	struct Output {
		const Column *column; //!< null: DuckDB only counts
		bool again;           //!< the same one was there before
	};

	ClientContext &context; //!< for Decode, which runs only while the query does
	vector<Output> outputs;

	void Decode(const Row &row, DataChunk &output, idx_t at) const {
		const auto &link = row.link;
		const bool known = link.direction != LinkDirection::UNKNOWN;
		for (idx_t i = 0; i < outputs.size(); i++) {
			auto &vector = output.data[i];
			const auto column = outputs[i].column;
			const auto null = Value(vector.GetType());
			if (!column) {
				vector.SetValue(at, null);
				continue;
			}
			switch (column->from) {
			case From::ID:
				vector.SetValue(at, Value(link.id));
				break;
			case From::ISSUE_ID:
				vector.SetValue(at, Value(row.issue->id));
				break;
			case From::ISSUE_KEY:
				vector.SetValue(at, Value(row.issue->key));
				break;
			case From::PROJECT_KEY:
				vector.SetValue(at, Value(row.issue->project_key));
				break;
			case From::DIRECTION:
				vector.SetValue(at,
				                !known ? null : Value(link.direction == LinkDirection::OUTWARD ? "outward" : "inward"));
				break;
			case From::LINKED_ID:
				vector.SetValue(at, !known ? null : Value(link.linked_id));
				break;
			case From::LINKED_KEY:
				vector.SetValue(at, !known ? null : Value(link.linked_key));
				break;
			case From::TYPE:
			case From::RELATION: {
				const auto value = column->from == From::TYPE ? link.type : link.relation;
				if (!DecodeField(value, KindOf(column->from), RichText::TEXT, vector, at) && !outputs[i].again) {
					RecordConversionFailure(context, "links", column->name, link.id, value, vector.GetType());
				}
				break;
			}
			}
		}
	}
};

//! The links of one block of issues: first the issues, then the proof of the login, if an answer lacked it. A field
//! comes whole, and with its project: there is nothing to read after it.
class LinkBlock : public PageSource {
public:
	LinkBlock(shared_ptr<Reading> scan_p, std::vector<std::string> ids)
	    : scan(std::move(scan_p)), issues(scan, std::move(ids)), proof(scan->site) {
	}

	Request Next() override {
		request = issues.IsDone() ? scan->site->Api().Myself() : issues.Next();
		return request;
	}

	PageStep Accept(Response &answer) override {
		ready = Batch();
		at = 0;
		if (issues.IsDone()) {
			proof.Settle(answer);
		} else if (!AcceptIssues(answer)) {
			return PageStep::SMALLER_PAGE;
		}
		if (!proof.IsOpen()) { // no row before: with a LIMIT nobody would ask for the proof
			ready = std::move(held);
			held = Batch();
		}
		return issues.IsDone() && !proof.IsOpen() ? PageStep::DONE : PageStep::MORE;
	}

	PageStep Failed(const Outcome &outcome) override {
		if (!issues.IsDone() && issues.Failed(outcome)) {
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
			std::vector<IssueLink> links;
			std::string error;
			if (!ReadIssueLinks(JsonMember(fields, "issuelinks"), issue->id, links, error)) {
				throw IOException(error);
			}
			for (auto &link : links) {
				held.rows.push_back({issue, std::move(link)});
			}
		}
		held.docs.push_back(std::move(page.doc));
		return true;
	}

	const shared_ptr<Reading> scan;
	IssueFetch issues;
	LoginProof proof;
	Request request; //!< sent last
	Batch held;      //!< not to be shown yet
	Batch ready;
	idx_t at = 0; //!< how many of them DuckDB has
};

// ------------------------------------------------------------------ the WHERE clause

//! The columns as ToPred knows them: the issue's id and key under the names that they have in `issues`, and for the
//! others a field that no issue has.
shared_ptr<const Metadata> ColumnsForFilters() {
	auto metadata = make_shared_ptr<Metadata>();
	for (auto &column : Columns()) {
		const auto name = column.from == From::ISSUE_ID    ? string("id")
		                  : column.from == From::ISSUE_KEY ? string("key")
		                                                   : "." + string(column.name);
		metadata->columns.push_back({name, name, "", KindOf(column.from)});
		metadata->types.push_back(TypeOf(column.from));
	}
	return std::move(metadata);
}

//! What a filter on links says about the issue that shows them. Nothing follows from the other end, which PROJECTS or
//! the login may not let us read, so it is never read in its place.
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

void PushFilters(ClientContext &context, LogicalGet &get, FunctionData *bind_data,
                 vector<unique_ptr<Expression>> &filters) {
	auto &bind = bind_data->Cast<LinkBind>().issues;
	ChooseIssues(context, bind, filters,
	             [&](const Expression &filter) { return OfIssue(ToPred(filter, get, *bind.metadata)); });
}

InsertionOrderPreservingMap<string> ToString(TableFunctionToStringInput &input) {
	InsertionOrderPreservingMap<string> out;
	auto &bind = input.bind_data->Cast<LinkBind>();
	auto &sent = bind.issues.sent;
	out["JQL"] = DescribeJql(bind.issues);
	const string how = "links: a request per 100 issues";
	out["Reads"] = sent.nothing ? "nothing" : sent.ids_or_keys.empty() ? "ids from the search, then " + how : how;
	if (!sent.unsent.empty() && !sent.nothing) {
		out["Checked by DuckDB Alone"] = StringUtil::Join(sent.unsent, "\n");
	}
	return out;
}

// ------------------------------------------------------------------ the table function

struct LinkState : public GlobalTableFunctionState {
	unique_ptr<http::PagedScan> pages; //!< null: no row can match
	idx_t MaxThreads() const override {
		return pages ? pages->MaxThreads() : 1;
	}
};

struct LinkLocal : public LocalTableFunctionState {
	http::PagedScan::Local pages;
};

//! Without the field there would be no rows, as if nothing were linked.
void RequireLinking(ClientContext &context, Site &site, RichText rich_text) {
	const auto metadata = MetadataOf(context, site, rich_text);
	for (auto &column : metadata->columns) {
		if (column.field_id == "issuelinks") {
			return;
		}
	}
	throw InvalidInputException("links: this Jira site has no field 'issuelinks'. Issue linking is switched off, or "
	                            "this login may not see it");
}

unique_ptr<GlobalTableFunctionState> InitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<LinkBind>();
	auto state = make_uniq<LinkState>();
	const auto site = PresentSite(context, *bind.issues.attached.site); // the statement can be an old, prepared one
	RequireLinking(context, *site, bind.issues.attached.options.rich_text);
	const auto sent = SentNow(context, *site, bind.issues);
	const auto unread = BeginUnread(context, sent);
	if (sent.nothing) {
		return std::move(state);
	}
	const auto scan = make_shared_ptr<Reading>(context, site, bind, sent.asked, input.column_indexes);
	scan->unread = unread;
	auto options = site->ScanOptions(context);
	site->Me(context); // LoginProof compares with it
	GiveUpHeavyBlocks(options.policy);
	ReadBlocks(options, *scan, bind.issues, sent, [scan](std::vector<std::string> ids, bool) {
		return std::unique_ptr<PageSource>(new LinkBlock(scan, std::move(ids)));
	});
	state->pages = make_uniq<http::PagedScan>(context, std::move(options), "Jira cannot be reached");
	return std::move(state);
}

unique_ptr<LocalTableFunctionState> InitLocal(ExecutionContext &, TableFunctionInitInput &,
                                              GlobalTableFunctionState *) {
	return make_uniq<LinkLocal>();
}

void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<LinkState>();
	if (state.pages) {
		state.pages->Read(context, input, input.local_state->Cast<LinkLocal>().pages, output);
	}
}

OperatorPartitionData Partition(ClientContext &, TableFunctionGetPartitionInput &input) {
	return http::PagedScan::Partition(input.local_state->Cast<LinkLocal>().pages);
}

} // namespace

void AddLinkTable(vector<TableSpec> &out) {
	TableSpec spec;
	spec.name = "links";
	for (auto &column : Columns()) {
		spec.columns.push_back(column.name);
		spec.types.push_back(TypeOf(column.from));
	}
	spec.bind = [](ClientContext &, const Attached &attached) -> unique_ptr<FunctionData> {
		auto bind = make_uniq<LinkBind>();
		bind->issues.attached = attached;
		bind->issues.metadata = ColumnsForFilters();
		return std::move(bind);
	};
	spec.function = [] {
		TableFunction function(duckdb_compat::FunctionName("jira_links"), {}, Scan, nullptr, InitGlobal, InitLocal);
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
