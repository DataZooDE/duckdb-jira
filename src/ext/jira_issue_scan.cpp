#include "jira_issue_scan.hpp"

#include "jira_blocks.hpp"
#include "jira_decode.hpp"
#include "jira_expression.hpp"
#include "jira_ids.hpp"
#include "jira_json.hpp"
#include "jira_listing.hpp"
#include "jira_login_proof.hpp"
#include "jira_pushdown.hpp"

#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb_compat.hpp"

#include <algorithm>
#include <set>
#include <unordered_map>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace http = datazoo::http;

namespace {

constexpr std::chrono::seconds READ_TIMEOUT {60};             // the transport's: without a byte
constexpr const char *LISTING_ORDER = "created ASC, key ASC"; // neither an edit nor a move shifts an issue in it

bool IsLimited(const ProjectScope &scope) {
	return !scope.ids.empty() || !scope.keys.empty();
}

// ------------------------------------------------------------------ columns

//! Where one column of the result comes from.
struct Output {
	enum class From { ID, KEY, ROW_ID, FIELD, NOTHING };
	From from = From::NOTHING;
	const FieldColumn *column = nullptr; //!< of a FIELD
	bool again = false;                  //!< the same field under its other name
};

Output OutputOf(const Metadata &metadata, const ColumnIndex &index) {
	Output out;
	out.column = ColumnOf(metadata, index);
	if (!out.column) {
		if (!index.IsVirtualColumn()) {
			throw InternalException("jira: column %llu of issues is not known", index.GetPrimaryIndex());
		}
		out.from = index.IsRowIdColumn() ? Output::From::ROW_ID : Output::From::NOTHING;
	} else if (out.column->name == "id") {
		out.from = Output::From::ID;
	} else if (out.column->name == "key") {
		out.from = Output::From::KEY;
	} else {
		out.from = Output::From::FIELD;
	}
	return out;
}

// ------------------------------------------------------------------ reading blocks of issues

//! What the blocks of one scan share.
struct Reading {
	Reading(ClientContext &context, shared_ptr<Site> site, const IssueScanBind &bind,
	        const vector<ColumnIndex> &indexes)
	    : context(context), site(std::move(site)), metadata(bind.metadata), rich_text(bind.attached.options.rich_text),
	      scope(bind.attached.options.projects), asked(bind.asked), keep_order(bind.keep_order) {
		std::set<string> asked_for;
		vector<FieldColumn> columns;
		for (auto &index : indexes) {
			auto out = OutputOf(*metadata, index);
			if (out.from == Output::From::FIELD) {
				out.again = !asked_for.insert(out.column->field_id).second;
				if (!out.again) {
					fields.push_back(out.column->field_id);
					columns.push_back(*out.column);
				}
			}
			outputs.push_back(out);
		}
		if (IsLimited(scope) && asked_for.insert("project").second) {
			fields.push_back("project"); // an issue can have moved away since its filter saw it
		}
		rule = RuleFor(columns);
	}

	ClientContext &context; //!< for Decode, which runs only while the query does
	const shared_ptr<Site> site;
	const shared_ptr<const Metadata> metadata;
	const RichText rich_text;
	const ProjectScope scope;
	const Asked asked;
	const bool keep_order; //!< the rows of a block come in the order it was given in
	vector<Output> outputs;
	vector<string> fields;
	BlockRule rule;

	//! How many issues a block asks for at a time, by the weight of those seen so far.
	size_t AtATime() {
		lock_guard<mutex> guard(lock);
		return NextBlock({MinValue(rule.first, most), MinValue(rule.most, most)}, issues, bytes);
	}
	void Weigh(size_t more_issues, size_t more_bytes) {
		lock_guard<mutex> guard(lock);
		issues += more_issues;
		bytes += more_issues > 0 ? more_bytes : 0;
	}
	//! So many at a time were too much: the blocks that begin from now on ask for fewer.
	void TooMany(size_t count) {
		lock_guard<mutex> guard(lock);
		most = MinValue(most, MaxValue<size_t>(1, count / 2));
	}
	//! False: another answer brought the issue already. Two keys can lead to one issue.
	bool IsNew(const string &id) {
		uint64_t number;
		if (!ParseIssueId(id, number)) {
			throw InternalException("jira: an issue without a usable id was read");
		}
		lock_guard<mutex> guard(lock);
		return seen.Insert(number);
	}

private:
	mutex lock;
	IdSet seen;
	size_t issues = 0, bytes = 0, most = 1000;
};

//! Reads the issues of one block, in as many requests as it takes until each is brought or known to be gone.
class IssueBlock : public PageSource {
public:
	IssueBlock(shared_ptr<Reading> scan_p, std::vector<std::string> ids_p)
	    : scan(std::move(scan_p)), ids(std::move(ids_p)), proof(scan->site) {
		for (size_t i = 0; scan->keep_order && i < ids.size(); i++) {
			place.emplace(ids[i], i);
		}
	}

	Request Next() override {
		if (!plan) { // not earlier: until now the weight of the issues may have become known
			plan.reset(new BlockPlan(std::move(ids), scan->AtATime()));
			asked = plan->Next();
		}
		auto &api = scan->site->Api();
		request = asked.empty() ? api.Myself() : api.Fetch(asked, scan->fields);
		return request;
	}

	PageStep Accept(Response &answer) override {
		page = FetchedPage();
		at = 0;
		if (asked.empty()) {
			proof.Settle(answer);
			return PageStep::DONE;
		}
		if (answer.status == 504 && Halve()) {
			return PageStep::SMALLER_PAGE;
		}
		scan->site->CheckAnswer(request, answer);
		const auto bytes = answer.body.size();
		std::string error;
		if (!ReadFetchedPage(std::move(answer.body), asked, scan->asked, scan->scope, page, error)) {
			throw IOException(error);
		}
		scan->Weigh(page.issues.size() + page.outside, bytes);
		// always: whoever is not logged in may see an issue without some of its fields
		proof.Look(answer);
		if (!plan->Again(page.again)) {
			throw IOException(Undelivered());
		}
		if (scan->asked == Asked::KEYS) {
			auto &issues = page.issues;
			issues.erase(std::remove_if(issues.begin(), issues.end(),
			                            [&](yyjson_val *issue) { return !scan->IsNew(JsonText(issue, "id")); }),
			             issues.end());
		}
		asked = plan->Next();
		if (scan->keep_order) {
			HoldBack();
		}
		return asked.empty() && !proof.IsOpen() ? PageStep::DONE : PageStep::MORE;
	}

	PageStep Failed(const Outcome &outcome) override {
		const auto &attempt = outcome.attempt;
		const bool too_slow = attempt.failure == http::Failure::RECEIVE && attempt.took >= READ_TIMEOUT;
		if ((too_slow || attempt.failure == http::Failure::TOO_LARGE) && !asked.empty() && Halve()) {
			return PageStep::SMALLER_PAGE;
		}
		scan->site->NoAnswer(request, outcome);
	}

	void Decode(DataChunk &output) override {
		const auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, page.issues.size() - at);
		for (idx_t row = 0; row < count; row++) {
			DecodeIssue(page.issues[at + row], output, row);
		}
		at += count;
		if (at == page.issues.size()) {
			page = FetchedPage(); // its memory; the texts are copied
			at = 0;
		}
		duckdb_compat::SetChildCardinality(output, count);
	}

private:
	//! An issue that is asked for again comes after the others: the rows of the block are only handed out when all of
	//! them are there, in the order of its ids.
	void HoldBack() {
		held.push_back(std::move(page));
		page = FetchedPage();
		if (!asked.empty()) {
			return;
		}
		for (auto &part : held) {
			page.issues.insert(page.issues.end(), part.issues.begin(), part.issues.end());
		}
		std::sort(page.issues.begin(), page.issues.end(), [this](yyjson_val *a, yyjson_val *b) {
			return place.at(JsonText(a, "id")) < place.at(JsonText(b, "id"));
		});
	}

	bool Halve() {
		const auto count = asked.size();
		if (!plan->Halve()) {
			return false;
		}
		scan->TooMany(count);
		asked = plan->Next();
		return true;
	}

	string Undelivered() const {
		const auto count = page.again.size();
		return "Jira could not deliver " +
		       (count == 1 ? "issue " + page.again[0]
		                   : std::to_string(count) + " issues, among them " + page.again[0]) +
		       ", although asked several times: " + page.why + (page.why.empty() || page.why.back() == '.' ? "" : ".") +
		       " Without it the result would be incomplete. Run the statement again later";
	}

	void DecodeIssue(yyjson_val *issue, DataChunk &output, idx_t row) const {
		const auto fields = JsonMember(issue, "fields");
		for (idx_t i = 0; i < scan->outputs.size(); i++) {
			auto &out = scan->outputs[i];
			auto &vector = output.data[i];
			switch (out.from) {
			case Output::From::ID:
			case Output::From::KEY:
				vector.SetValue(row, Value(JsonText(issue, out.from == Output::From::ID ? "id" : "key")));
				break;
			case Output::From::ROW_ID:
				vector.SetValue(row, Value(JsonText(issue, "id")).DefaultCastAs(vector.GetType()));
				break;
			case Output::From::NOTHING:
				vector.SetValue(row, Value(vector.GetType()));
				break;
			case Output::From::FIELD: {
				auto value = JsonMember(fields, out.column->field_id.c_str());
				if (!DecodeField(value, out.column->kind, scan->rich_text, vector, row) && !out.again) {
					RecordConversionFailure(scan->context, "issues", out.column->name, JsonText(issue, "id"), value,
					                        vector.GetType());
				}
				break;
			}
			}
		}
	}

	const shared_ptr<Reading> scan;
	std::vector<std::string> ids;    //!< until the first request
	std::unique_ptr<BlockPlan> plan; //!< from then on
	std::vector<std::string> asked;  //!< by the next request, or the one under way; empty: that is the proof
	Request request;                 //!< sent last
	LoginProof proof;
	FetchedPage page;
	idx_t at = 0;                                  //!< of the page, the next to decode
	std::unordered_map<std::string, size_t> place; //!< keep_order: of each id in the block
	std::vector<FetchedPage> held;                 //!< keep_order: the answers so far, which own the issues
};

// ------------------------------------------------------------------ requests that are too heavy

//! A block that can be halved: repeated as it is, it would only take as long again.
bool CanBeHalved(const Request &request) {
	const string path = "/issue/bulkfetch";
	if (!StringUtil::EndsWith(request.target, path)) {
		return false;
	}
	const auto doc = ReadJson(request.body);
	return yyjson_arr_size(JsonMember(JsonRoot(doc), "issueIdsOrKeys")) > 1;
}

bool IsTooHeavy(const http::Attempt &attempt) {
	return attempt.Answered() ? attempt.response.status == 504
	                          : attempt.failure == http::Failure::RECEIVE && attempt.took >= READ_TIMEOUT;
}

//! The library asks give_up without the request, but calls observe with it right before, on the same thread.
bool &ToBeHalved() {
	static thread_local bool to_be_halved = false;
	return to_be_halved;
}

void GiveUpHeavyBlocks(http::Policy &policy) {
	const auto observe = policy.observe;
	const auto give_up = policy.give_up;
	policy.observe = [observe](const Request &request, const http::Attempt &attempt) {
		ToBeHalved() = IsTooHeavy(attempt) && CanBeHalved(request);
		if (observe) {
			observe(request, attempt);
		}
	};
	policy.give_up = [give_up](const http::Attempt &attempt, int number) {
		return ToBeHalved() || (give_up && give_up(attempt, number));
	};
}

// ------------------------------------------------------------------ the table function

struct IssueScanState : public GlobalTableFunctionState {
	unique_ptr<http::PagedScan> pages; //!< null: no row can match
	idx_t MaxThreads() const override {
		return pages ? pages->MaxThreads() : 1;
	}
};

struct IssueScanLocal : public LocalTableFunctionState {
	http::PagedScan::Local pages;
};

//! Blocks of ids or keys that are known already.
void ReadByName(PagedScanOptions &options, const shared_ptr<Reading> &scan, const vector<string> &names) {
	const auto size = scan->rule.first;
	options.ranges = (names.size() + size - 1) / size;
	options.open = [scan, names, size](size_t range) {
		const auto first = range * size, end = MinValue(first + size, names.size());
		return std::unique_ptr<PageSource>(
		    new IssueBlock(scan, std::vector<std::string>(names.begin() + static_cast<std::ptrdiff_t>(first),
			                                              names.begin() + static_cast<std::ptrdiff_t>(end))));
	};
}

//! Lists the ids first. Way B (SEARCH) is only faster, and not there yet.
void ReadListed(PagedScanOptions &options, const shared_ptr<Reading> &scan, const IssueScanBind &bind) {
	auto parts = bind.jql;
	if (parts.order_by.empty()) {
		parts.order_by = LISTING_ORDER;
	}
	std::vector<std::string> conditions(bind.conditions.begin(), bind.conditions.end());
	const auto projects = scan->scope.Condition();
	if (!projects.empty()) {
		conditions.push_back(projects);
	}
	SearchRequest search;
	search.jql = BuildJql(parts, conditions);
	options.listing = std::make_shared<IssueListing>(
	    scan->site, std::move(search), scan->scope, scan->rule, [scan](std::vector<IssueListing::Listed> block) {
		    std::vector<std::string> ids;
		    for (auto &issue : block) {
			    ids.push_back(std::move(issue.id));
		    }
		    return std::unique_ptr<PageSource>(new IssueBlock(scan, std::move(ids)));
	    });
}

unique_ptr<GlobalTableFunctionState> InitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<IssueScanBind>();
	auto state = make_uniq<IssueScanState>();
	const auto site = PresentSite(context, *bind.attached.site); // the statement can be an old, prepared one
	if (bind.nothing) {
		return std::move(state);
	}
	const auto scan = make_shared_ptr<Reading>(context, site, bind, input.column_indexes);
	auto options = site->ScanOptions(context);
	site->Me(context); // LoginProof compares with it
	GiveUpHeavyBlocks(options.policy);
	if (bind.way == Way::BY_ID) {
		ReadByName(options, scan, bind.ids_or_keys);
	} else {
		ReadListed(options, scan, bind);
	}
	state->pages = make_uniq<http::PagedScan>(context, std::move(options), "Jira cannot be reached");
	return std::move(state);
}

unique_ptr<LocalTableFunctionState> InitLocal(ExecutionContext &, TableFunctionInitInput &,
                                              GlobalTableFunctionState *) {
	return make_uniq<IssueScanLocal>();
}

void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<IssueScanState>();
	if (state.pages) {
		state.pages->Read(context, input, input.local_state->Cast<IssueScanLocal>().pages, output);
	}
}

OperatorPartitionData Partition(ClientContext &, TableFunctionGetPartitionInput &input) {
	return http::PagedScan::Partition(input.local_state->Cast<IssueScanLocal>().pages);
}

// ------------------------------------------------------------------ the WHERE clause

//! Error 8, for each status column under its own name.
void RefuseMistakes(const Pred &pred, const Metadata &metadata) {
	for (auto &child : pred.children) {
		RefuseMistakes(child, metadata);
	}
	for (auto &column : metadata.columns) {
		const auto mistake =
		    pred.children.empty() && column.field_id == pred.field_id ? FindMistake(pred, column.name) : string();
		if (!mistake.empty()) {
			throw BinderException(mistake);
		}
	}
}

//! key = 'SUP-7', id IN ('10042', '10043'): these issues are read without a search.
void ReadById(IssueScanBind &bind, const Pred &pred) {
	const bool by_id = pred.part == FieldPart::ID;
	bind.way = Way::BY_ID;
	bind.asked = by_id ? Asked::IDS : Asked::KEYS;
	std::set<string> used;
	for (auto &name : pred.values) {
		uint64_t number;
		if ((by_id ? ParseIssueId(name, number) : IsIssueKey(name)) && used.insert(name).second) {
			bind.ids_or_keys.push_back(name); // no issue has another text
		}
	}
	bind.nothing = bind.nothing || bind.ids_or_keys.empty();
}

//! Each part of an AND on its own: one that Jira cannot take does not cost the others.
void Push(IssueScanBind &bind, const Pred &pred) {
	if (pred.op == PredOp::AND) {
		for (auto &child : pred.children) {
			Push(bind, child);
		}
		return;
	}
	const bool names_issues = pred.field_id == "issuekey" && (pred.op == PredOp::EQ || pred.op == PredOp::IN);
	const bool own_jql = !bind.jql.where.empty() || bind.keep_order; // it decides too
	if (names_issues && !own_jql) {
		if (bind.way != Way::BY_ID) { // one such filter is enough
			ReadById(bind, pred);
		}
		return;
	}
	// 2D: SiteNames::Facts for all of these filters at once (a list that was not asked for says "no such name", which
	// reads as "no collision"), and SiteNames::Check. Until then only what needs neither is sent.
	const auto term = Translate(pred, SiteFacts());
	if (term.nothing) {
		bind.nothing = true;
	} else if (term.pushed != Pushed::REFUSED && !term.check &&
	           std::find(bind.conditions.begin(), bind.conditions.end(), term.jql) == bind.conditions.end()) {
		bind.conditions.push_back(term.jql); // DuckDB can hand over the same filter twice
	}
}

//! All filters stay with DuckDB, which also removes what Jira finds by an old key or in
//! another case.
void PushFilters(ClientContext &context, LogicalGet &get, FunctionData *bind_data,
                 vector<unique_ptr<Expression>> &filters) {
	auto &bind = bind_data->Cast<IssueScanBind>();
	Value on;
	const bool push =
	    !duckdb_compat::TryGetContextSetting(context, "jira_pushdown", on) || on.IsNull() || BooleanValue::Get(on);
	for (auto &filter : filters) {
		const auto pred = ToPred(*filter, get, *bind.metadata);
		RefuseMistakes(pred, *bind.metadata); // sent or not: it does not mean what its author thinks
		if (push) {
			Push(bind, pred);
		}
	}
}

//! What a scan reads is known from its bind data alone, and DuckDB copies plans, and on 1.5 compares them, by writing
//! them: this error tells it not to. A precaution, as in ServiceNow's scan: no wrong result has been seen here without
//! it.
template <class FN>
struct NoCopy;
template <class RESULT, class... ARGS>
struct NoCopy<RESULT (*)(ARGS...)> {
	static RESULT Refuse(ARGS...) {
		throw NotImplementedException("a scan of Jira cannot be written into a plan");
	}
};

} // namespace

unique_ptr<IssueScanBind> BindIssues(ClientContext &context, const Attached &attached) {
	auto bind = make_uniq<IssueScanBind>();
	bind->attached = attached;
	bind->attached.site = PresentSite(context, *attached.site);
	bind->metadata = MetadataOf(context, *bind->attached.site, attached.options.rich_text);
	return bind;
}

TableFunction IssueScan() {
	TableFunction function("jira_issues", {}, Scan, nullptr, InitGlobal, InitLocal);
	function.projection_pushdown = true;
	function.pushdown_complex_filter = PushFilters;
	function.get_partition_data = Partition; // the order of the listing
	function.serialize = NoCopy<table_function_serialize_t>::Refuse;
	function.deserialize = NoCopy<table_function_deserialize_t>::Refuse;
	function.verify_serialization = false;
	return function;
}

} // namespace jira
} // namespace duckdb
