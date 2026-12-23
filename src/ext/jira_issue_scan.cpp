#include "jira_issue_scan.hpp"

#include "jira_blocks.hpp"
#include "jira_decode.hpp"
#include "jira_expression.hpp"
#include "jira_ids.hpp"
#include "jira_json.hpp"
#include "jira_listing.hpp"
#include "jira_login_proof.hpp"
#include "jira_names.hpp"
#include "jira_pushdown.hpp"

#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb_compat.hpp"

#include <algorithm>
#include <atomic>
#include <set>
#include <unordered_map>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace http = datazoo::http;

extern std::atomic<int64_t> names_seconds_ahead; // jira_names.cpp: the clock of the tests

namespace {

constexpr std::chrono::seconds READ_TIMEOUT {60};             // the transport's: without a byte
constexpr const char *LISTING_ORDER = "created ASC, key ASC"; // neither an edit nor a move shifts an issue in it
constexpr size_t MOST_WHOLE = 100;                            // issues on a page that has more than their ids (J-2)
constexpr size_t MOST_IDS = 5000;                             // and on one of ids alone
constexpr int64_t SENT_HOLDS_SECONDS = 5; // a statement that starts later (a prepared one) looks at the filters again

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

// ------------------------------------------------------------------ requests that are too heavy

bool IsTooSlow(const http::Attempt &attempt) {
	return attempt.failure == http::Failure::RECEIVE && attempt.took >= READ_TIMEOUT - std::chrono::seconds(1); // a timer can be early
}

bool IsTooHeavy(const http::Attempt &attempt) {
	return attempt.Answered() ? attempt.response.status == 504 : IsTooSlow(attempt);
}

//! A block, or a page of whole issues, that can be halved: repeated as it is, it would only take as long again. A page
//! of bare ids is light, so it is repeated.
bool CanBeHalved(const Request &request) {
	const bool block = StringUtil::EndsWith(request.target, "/issue/bulkfetch");
	if (!block && !StringUtil::EndsWith(request.target, "/search/jql")) {
		return false;
	}
	const auto doc = ReadJson(request.body);
	const auto root = JsonRoot(doc);
	if (block) {
		return yyjson_arr_size(JsonMember(root, "issueIdsOrKeys")) > 1;
	}
	const auto fields = JsonMember(root, "fields");
	const bool ids = yyjson_arr_size(fields) == 1 && JsonText(yyjson_arr_get_first(fields)) == "id";
	return !ids && yyjson_get_uint(JsonMember(root, "maxResults")) > 1;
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

// ------------------------------------------------------------------ reading blocks of issues

//! What the blocks of one scan share.
struct Reading {
	Reading(ClientContext &context, shared_ptr<Site> site, const IssueScanBind &bind, Asked asked,
	        const vector<ColumnIndex> &indexes)
	    : context(context), site(std::move(site)), metadata(bind.metadata), rich_text(bind.attached.options.rich_text),
	      scope(bind.attached.options.projects), asked(asked), keep_order(bind.keep_order), counts(bind.counts) {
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
			counts = counts && out.from == Output::From::NOTHING; // only then are ids enough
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
	bool counts;           //!< rows without values: nothing of the issues is read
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

	void Decode(yyjson_val *issue, DataChunk &output, idx_t row) const {
		const auto fields = JsonMember(issue, "fields");
		for (idx_t i = 0; i < outputs.size(); i++) {
			auto &out = outputs[i];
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
				if (!DecodeField(value, out.column->kind, rich_text, vector, row) && !out.again) {
					RecordConversionFailure(context, "issues", out.column->name, JsonText(issue, "id"), value,
					                        vector.GetType());
				}
				break;
			}
			}
		}
	}

private:
	mutex lock;
	IdSet seen;
	size_t issues = 0, bytes = 0, most = 1000;
};

//! Issues that were read, and how many of them DuckDB has.
struct Rows {
	std::vector<yyjson_val *> issues;
	idx_t at = 0;

	//! False: all are handed over, and what they point into can go.
	bool Decode(const Reading &scan, DataChunk &output) {
		const auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, issues.size() - at);
		for (idx_t row = 0; row < count; row++) {
			scan.Decode(issues[at + row], output, row);
		}
		at += count;
		duckdb_compat::SetChildCardinality(output, count);
		return at < issues.size();
	}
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
		rows = Rows();
		if (asked.empty()) {
			proof.Settle(answer);
			Release();
			return PageStep::DONE;
		}
		if (answer.status == 504 && Halve()) {
			return PageStep::SMALLER_PAGE;
		}
		scan->site->CheckAnswer(request, answer);
		const auto bytes = answer.body.size();
		std::string error;
		FetchedPage page;
		if (!ReadFetchedPage(std::move(answer.body), asked, scan->asked, scan->scope, page, error)) {
			throw IOException(error);
		}
		scan->Weigh(page.issues.size() + page.outside, bytes);
		// always: whoever is not logged in may see an issue without some of its fields
		proof.Look(answer);
		if (!plan->Again(page.again)) {
			throw IOException(Undelivered(page));
		}
		if (scan->asked == Asked::KEYS) {
			auto &issues = page.issues;
			issues.erase(std::remove_if(issues.begin(), issues.end(),
			                            [&](yyjson_val *issue) { return !scan->IsNew(JsonText(issue, "id")); }),
			             issues.end());
		}
		held.push_back(std::move(page));
		asked = plan->Next();
		// After the first rows of a LIMIT nobody may ask for the others, nor for the proof that comes with them.
		if (!proof.IsOpen() && (asked.empty() || !scan->keep_order)) {
			Release();
		}
		return asked.empty() && !proof.IsOpen() ? PageStep::DONE : PageStep::MORE;
	}

	PageStep Failed(const Outcome &outcome) override {
		const auto &attempt = outcome.attempt;
		if ((IsTooSlow(attempt) || attempt.failure == http::Failure::TOO_LARGE) && !asked.empty() && Halve()) {
			return PageStep::SMALLER_PAGE;
		}
		scan->site->NoAnswer(request, outcome);
	}

	void Decode(DataChunk &output) override {
		if (!rows.Decode(*scan, output)) {
			rows = Rows();
			released.clear(); // the memory of the answers; the texts are copied
		}
	}

private:
	//! Hands out the answers that were held back. keep_order: an issue that is asked for again comes after the others,
	//! so these are all of the block, which are put into the order of its ids.
	void Release() {
		released = std::move(held);
		held.clear();
		for (auto &page : released) {
			rows.issues.insert(rows.issues.end(), page.issues.begin(), page.issues.end());
		}
		if (scan->keep_order) {
			std::sort(rows.issues.begin(), rows.issues.end(), [this](yyjson_val *a, yyjson_val *b) {
				return place.at(JsonText(a, "id")) < place.at(JsonText(b, "id"));
			});
		}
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

	static string Undelivered(const FetchedPage &page) {
		const auto count = page.again.size();
		return "Jira could not deliver " +
		       (count == 1 ? "issue " + page.again[0]
		                   : std::to_string(count) + " issues, among them " + page.again[0]) +
		       ", although asked several times: " + page.why + (page.why.empty() || page.why.back() == '.' ? "" : ".") +
		       " Without it the result would be incomplete. Run the statement again later";
	}

	const shared_ptr<Reading> scan;
	std::vector<std::string> ids;    //!< until the first request
	std::unique_ptr<BlockPlan> plan; //!< from then on
	std::vector<std::string> asked;  //!< by the next request, or the one under way; empty: that is the proof
	Request request;                 //!< sent last
	LoginProof proof;
	std::unordered_map<std::string, size_t> place; //!< keep_order: of each id in the block
	std::vector<FetchedPage> held;                 //!< not to be shown yet
	std::vector<FetchedPage> released;             //!< they own the issues of `rows`
	Rows rows;
};

// ------------------------------------------------------------------ reading a search

//! Whole issues, or only their ids to count them, from the pages of a search, one after another in its order.
class IssueSearch : public PageSource {
public:
	//! `first`, `most`: issues on the first page and on the others. `enough`: rows after which nobody needs more.
	IssueSearch(shared_ptr<Reading> scan_p, SearchRequest search, size_t first, size_t most, idx_t enough)
	    : scan(std::move(scan_p)), pages(scan->site, std::move(search), scan->scope, true), size(first), most(most),
	      enough(enough) {
	}

	Request Next() override {
		return pages.Next(size);
	}

	PageStep Accept(Response &answer) override {
		rows = Rows();
		if (answer.status == 504 && AskForLess()) {
			return PageStep::SMALLER_PAGE;
		}
		const bool issues = pages.AskedForIssues();
		ListedPage next;
		const auto step = pages.Accept(answer, next);
		if (issues) {
			page = std::move(next);
			CheckIssues();
			size = most;
			found += page.issues.size();
		}
		if (!pages.IsProven()) { // the answer to /myself comes first
			return step;
		}
		rows.issues = std::move(page.issues);
		return found >= enough ? PageStep::DONE : step;
	}

	PageStep Failed(const Outcome &outcome) override {
		if (IsTooSlow(outcome.attempt) || outcome.attempt.failure == http::Failure::TOO_LARGE) {
			if (AskForLess()) {
				return PageStep::SMALLER_PAGE;
			}
		}
		pages.Failed(outcome);
	}

	void Decode(DataChunk &output) override {
		if (!rows.Decode(*scan, output)) {
			rows = Rows();
		}
	}

private:
	//! What ReadFetchedPage checks in a block.
	void CheckIssues() const {
		if (scan->counts) {
			return;
		}
		for (size_t i = 0; i < page.issues.size(); i++) {
			const auto fields = JsonMember(page.issues[i], "fields");
			if (JsonText(page.issues[i], "key").empty()) {
				throw IOException("Jira's search: issue " + page.ids[i] + " came without a usable key");
			}
			if (fields && !yyjson_is_obj(fields)) { // without any (J-54): all of them are NULL
				throw IOException("Jira's search: issue " + page.ids[i] + " came with fields that cannot be read");
			}
		}
	}

	//! The same page with fewer issues: a token works with every size (J-3).
	bool AskForLess() {
		if (scan->counts || !pages.AskedForIssues() || size < 2) {
			return false;
		}
		most = size = (size + 1) / 2;
		return true;
	}

	const shared_ptr<Reading> scan;
	SearchPages pages;
	size_t size, most; //!< of the next page, and of those after it
	const idx_t enough;
	idx_t found = 0;
	ListedPage page; //!< owns the issues of `rows`
	Rows rows;
};

// ------------------------------------------------------------------ the WHERE clause

std::chrono::steady_clock::time_point Now() {
	return std::chrono::steady_clock::now() + std::chrono::seconds(names_seconds_ahead.load());
}

bool PushdownIsOn(ClientContext &context) {
	Value on;
	return !duckdb_compat::TryGetContextSetting(context, "jira_pushdown", on) || on.IsNull() || BooleanValue::Get(on);
}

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

//! Each part of an AND on its own: one that Jira cannot take does not cost the others.
void AddFilter(IssueScanBind &bind, const Pred &pred, const string &sql) {
	if (pred.op != PredOp::AND) {
		bind.filters.push_back({pred, sql});
		return;
	}
	for (auto &child : pred.children) {
		AddFilter(bind, child, sql);
	}
}

//! key = 'SUP-7', id IN ('10042', '10043')
bool NamesIssues(const Pred &pred) {
	return pred.field_id == "issuekey" && (pred.op == PredOp::EQ || pred.op == PredOp::IN);
}

void ReadById(SentFilters &sent, const Pred &pred) {
	const bool by_id = pred.part == FieldPart::ID;
	sent.asked = by_id ? Asked::IDS : Asked::KEYS;
	std::set<string> used;
	for (auto &name : pred.values) {
		uint64_t number;
		if ((by_id ? ParseIssueId(name, number) : IsIssueKey(name)) && used.insert(name).second) {
			sent.ids_or_keys.push_back(name); // no issue has another text
		}
	}
	sent.nothing = sent.ids_or_keys.empty();
}

//! A site that knows every name: what is refused even then needs no list.
SiteFacts BestFacts() {
	SiteFacts facts;
	facts.empty_resolution = facts.open_sprints = facts.past_sprints = true;
	facts.project_id = [](const std::string &, std::string &id) {
		id = "1";
		return true;
	};
	facts.ids_of = [](const std::string &, const std::string &name, std::vector<std::string> &ids) {
		uint64_t number;
		ids = {ParseIssueId(name, number) ? name : "1"}; // an id is its own name, so that it is nobody else's
		return true;
	};
	return facts;
}

//! May read the site's lists of names and ask it about terms. The filters are looked at together: a list that none of
//! them asked for is empty in the facts, which reads as "no other entry has this name".
SentFilters SendFilters(ClientContext &context, Site &site, const IssueScanBind &bind) {
	SentFilters sent;
	sent.at = Now();
	const auto leave = [&](const IssueFilter &filter) {
		if (std::find(sent.unsent.begin(), sent.unsent.end(), filter.sql) == sent.unsent.end()) {
			sent.unsent.push_back(filter.sql); // DuckDB can hand over the same filter twice
		}
	};
	const bool push = PushdownIsOn(context);
	const bool own_jql = !bind.jql.where.empty() || bind.keep_order; // it decides too
	const auto named = std::find_if(bind.filters.begin(), bind.filters.end(), [&](const IssueFilter &filter) {
		return push && !own_jql && NamesIssues(filter.pred);
	});
	if (named != bind.filters.end()) { // one such filter is enough
		ReadById(sent, named->pred);
		for (auto &filter : bind.filters) {
			if (filter.sql != named->sql) {
				leave(filter);
			}
		}
		return sent;
	}

	vector<const IssueFilter *> possible;
	vector<Pred> preds;
	const auto best = BestFacts();
	for (auto &filter : bind.filters) {
		if (push && Translate(filter.pred, best).pushed != Pushed::REFUSED) {
			possible.push_back(&filter);
			preds.push_back(filter.pred);
		} else {
			leave(filter);
		}
	}
	if (possible.empty()) {
		return sent;
	}
	const auto facts = site.Names().Facts(context, site, preds);
	vector<Translation> terms;
	vector<string> open;
	for (auto &pred : preds) {
		terms.push_back(Translate(pred, facts));
		sent.nothing = sent.nothing || terms.back().nothing;
		if (terms.back().pushed != Pushed::REFUSED && terms.back().check) {
			open.push_back(terms.back().jql);
		}
	}
	if (sent.nothing) {
		return sent;
	}
	const auto verdicts = open.empty() ? vector<bool>() : site.Names().Check(context, site, open);
	idx_t checked = 0;
	for (idx_t i = 0; i < terms.size(); i++) {
		auto &term = terms[i];
		const bool refused = term.pushed == Pushed::REFUSED;
		if (refused || (term.check && !verdicts[checked++])) {
			leave(*possible[i]);
		} else if (std::find(sent.conditions.begin(), sent.conditions.end(), term.jql) == sent.conditions.end()) {
			sent.conditions.push_back(term.jql);
		}
	}
	return sent;
}

//! All filters stay with DuckDB, which also removes what Jira finds by an old key or in another case. They can come in
//! more than one call, and DuckDB 1.5 hands over the same ones again: they need no second decision.
void PushFilters(ClientContext &context, LogicalGet &get, FunctionData *bind_data,
                 vector<unique_ptr<Expression>> &filters) {
	auto &bind = bind_data->Cast<IssueScanBind>();
	bool any = false;
	for (auto &filter : filters) {
		const auto sql = filter->ToString();
		if (std::any_of(bind.filters.begin(), bind.filters.end(),
		                [&](const IssueFilter &known) { return known.sql == sql; })) {
			continue;
		}
		any = true;
		const auto pred = ToPred(*filter, get, *bind.metadata);
		RefuseMistakes(pred, *bind.metadata); // sent or not: it does not mean what its author thinks
		AddFilter(bind, pred, sql);
	}
	if (any) {
		bind.sent = SendFilters(context, *bind.attached.site, bind);
	}
}

// ------------------------------------------------------------------ the way

Way WayOf(const IssueScanBind &bind, const SentFilters &sent) {
	if (!sent.ids_or_keys.empty()) {
		return Way::BY_ID;
	}
	if (bind.counts) {
		return Way::COUNT;
	}
	// With a filter that DuckDB checks alone, the first rows can be anywhere: then all are read, in parallel.
	return bind.limit <= MOST_WHOLE && sent.unsent.empty() ? Way::SEARCH : Way::LIST_AND_FETCH;
}

string JqlOf(const IssueScanBind &bind, const SentFilters &sent, const string &default_order) {
	auto parts = bind.jql;
	if (parts.order_by.empty()) {
		parts.order_by = default_order;
	}
	std::vector<std::string> conditions(sent.conditions.begin(), sent.conditions.end());
	const auto projects = bind.attached.options.projects.Condition();
	if (!projects.empty()) {
		conditions.push_back(projects);
	}
	return BuildJql(parts, conditions);
}

//! What EXPLAIN shows of the JQL.
string DescribeJql(const IssueScanBind &bind) {
	auto &sent = bind.sent;
	if (sent.nothing) {
		return "none (no issue can match)";
	}
	const auto way = WayOf(bind, sent);
	if (way == Way::BY_ID) {
		const auto count = sent.ids_or_keys.size();
		return "none (reads " + std::to_string(count) + (count == 1 ? " issue" : " issues") + " by " +
		       (sent.asked == Asked::IDS ? "id)" : "key)");
	}
	if (!sent.conditions.empty() || !bind.jql.where.empty()) {
		return JqlOf(bind, sent, "");
	}
	auto &keys = bind.attached.options.projects.keys;
	const auto whose =
	    keys.empty() ? string("you can see") : "of " + StringUtil::Join(vector<string>(keys.begin(), keys.end()), ", ");
	const auto all =
	    way == Way::SEARCH ? "none (reads the first issues " + whose + ")" : "none (reads every issue " + whose + ")";
	return bind.jql.order_by.empty() ? all : all + " ORDER BY " + bind.jql.order_by;
}

const char *DescribeWay(Way way) {
	switch (way) {
	case Way::BY_ID:
		return "the named issues, without a search";
	case Way::SEARCH:
		return "whole issues from the search, until LIMIT is reached";
	case Way::COUNT:
		return "only ids from the search, to count them";
	default:
		return "ids from the search, then the issues in parallel";
	}
}

InsertionOrderPreservingMap<string> ToString(TableFunctionToStringInput &input) {
	InsertionOrderPreservingMap<string> out;
	auto &bind = input.bind_data->Cast<IssueScanBind>();
	out["JQL"] = DescribeJql(bind);
	out["Reads"] = bind.sent.nothing ? "nothing" : DescribeWay(WayOf(bind, bind.sent));
	if (!bind.sent.unsent.empty() && !bind.sent.nothing) {
		out["Checked by DuckDB Alone"] = StringUtil::Join(bind.sent.unsent, "\n");
	}
	return out;
}

IssueScanBind *ScanOf(LogicalOperator &op) {
	return op.type == LogicalOperatorType::LOGICAL_GET
	           ? dynamic_cast<IssueScanBind *>(op.Cast<LogicalGet>().bind_data.get())
			   : nullptr;
}

//! LIMIT n OFFSET m as n + m; an invalid index if it is not a number that is known now.
idx_t RowsNeeded(const LogicalLimit &limit) {
	if (limit.limit_val.Type() != LimitNodeType::CONSTANT_VALUE) {
		return DConstants::INVALID_INDEX;
	}
	const auto rows = limit.limit_val.GetConstantValue();
	if (limit.offset_val.Type() == LimitNodeType::UNSET) {
		return rows;
	}
	if (limit.offset_val.Type() != LimitNodeType::CONSTANT_VALUE) {
		return DConstants::INVALID_INDEX;
	}
	const auto all = rows + limit.offset_val.GetConstantValue();
	return all < rows ? DConstants::INVALID_INDEX : all;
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

//! Lists the ids first.
void ReadListed(PagedScanOptions &options, const shared_ptr<Reading> &scan, SearchRequest search) {
	search.max = MOST_IDS;
	options.listing = std::make_shared<IssueListing>(
	    scan->site, std::move(search), scan->scope, scan->rule, [scan](std::vector<IssueListing::Listed> block) {
		    std::vector<std::string> ids;
		    for (auto &issue : block) {
			    ids.push_back(std::move(issue.id));
		    }
		    return std::unique_ptr<PageSource>(new IssueBlock(scan, std::move(ids)));
	    });
}

//! Without a filter the scan ends after the rows that LIMIT needs. If it left that to DuckDB, the page after them would
//! already be asked for. With one DuckDB may drop some, so the pages go on until it stops.
void ReadSearch(PagedScanOptions &options, const shared_ptr<Reading> &scan, SearchRequest search,
                const IssueScanBind &bind) {
	const auto most = scan->counts ? MOST_IDS : MOST_WHOLE;
	const auto enough = bind.filtered ? DConstants::INVALID_INDEX : MaxValue<idx_t>(1, bind.limit);
	const auto first = MinValue<size_t>(enough, most);
	if (!scan->counts) {
		search.fields = scan->fields;
		if (search.fields.empty()) {
			search.fields.push_back(
			    "project"); // with ids alone there is no key, and deleted issues can be listed (J-34)
		}
	}
	options.ranges = 1;
	options.open = [scan, search, first, most, enough](size_t) {
		return std::unique_ptr<PageSource>(new IssueSearch(scan, search, first, most, enough));
	};
}

unique_ptr<GlobalTableFunctionState> InitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<IssueScanBind>();
	auto state = make_uniq<IssueScanState>();
	const auto site = PresentSite(context, *bind.attached.site); // the statement can be an old, prepared one
	const bool holds = Now() - bind.sent.at < std::chrono::seconds(SENT_HOLDS_SECONDS) && PushdownIsOn(context);
	const auto sent = holds ? bind.sent : SendFilters(context, *site, bind);
	if (sent.nothing) {
		return std::move(state);
	}
	const auto scan = make_shared_ptr<Reading>(context, site, bind, sent.asked, input.column_indexes);
	auto options = site->ScanOptions(context);
	site->Me(context); // LoginProof compares with it
	GiveUpHeavyBlocks(options.policy);
	SearchRequest search;
	search.jql = JqlOf(bind, sent, LISTING_ORDER);
	const auto way = WayOf(bind, sent);
	if (way == Way::BY_ID) {
		ReadByName(options, scan, sent.ids_or_keys);
	} else if (way == Way::SEARCH || (way == Way::COUNT && scan->counts)) {
		ReadSearch(options, scan, std::move(search), bind);
	} else {
		ReadListed(options, scan, std::move(search));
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

void SetScanHints(LogicalOperator &op) {
	if (const auto scan = ScanOf(op)) {
		const auto &columns = op.Cast<LogicalGet>().GetColumnIds();
		scan->counts = std::all_of(columns.begin(), columns.end(), [](const ColumnIndex &column) {
			return column.GetPrimaryIndex() == COLUMN_IDENTIFIER_EMPTY;
		});
	}
	if (op.type == LogicalOperatorType::LOGICAL_LIMIT) {
		auto below = op.children[0].get();
		bool filtered = false;
		while (below->type == LogicalOperatorType::LOGICAL_PROJECTION ||
		       below->type == LogicalOperatorType::LOGICAL_FILTER) {
			filtered = filtered || below->type == LogicalOperatorType::LOGICAL_FILTER;
			below = below->children[0].get();
		}
		if (const auto scan = ScanOf(*below)) {
			scan->limit = RowsNeeded(op.Cast<LogicalLimit>());
			scan->filtered = filtered || !scan->filters.empty();
		}
	}
	for (auto &child : op.children) {
		SetScanHints(*child);
	}
}

TableFunction IssueScan() {
	TableFunction function("jira_issues", {}, Scan, nullptr, InitGlobal, InitLocal);
	function.projection_pushdown = true;
	function.pushdown_complex_filter = PushFilters;
	function.to_string = ToString;
	function.get_partition_data = Partition; // the order of the listing
	function.serialize = NoCopy<table_function_serialize_t>::Refuse;
	function.deserialize = NoCopy<table_function_deserialize_t>::Refuse;
	function.verify_serialization = false;
	return function;
}

} // namespace jira
} // namespace duckdb
