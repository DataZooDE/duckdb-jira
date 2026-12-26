#include "jira_issue_scan.hpp"

#include "jira_decode.hpp"
#include "jira_expression.hpp"
#include "jira_ids.hpp"
#include "jira_issue_fetch.hpp"
#include "jira_json.hpp"
#include "jira_listing.hpp"
#include "jira_login_proof.hpp"
#include "jira_names.hpp"
#include "jira_pushdown.hpp"
#include "jira_unread.hpp"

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

constexpr size_t MOST_RECONCILED = 50;                        // in one search (J-17)
constexpr size_t MOST_KEYS = 100;                             // of those changed lately, looked up at once
constexpr const char *LISTING_ORDER = "created ASC, key ASC"; // neither an edit nor a move shifts an issue in it
constexpr size_t MOST_WHOLE = 100;                            // issues on a page that has more than their ids (J-2)
constexpr size_t MOST_IDS = 5000;                             // and on one of ids alone
constexpr int64_t SENT_HOLDS_SECONDS = 5; // a statement that starts later (a prepared one) looks at the filters again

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
struct Reading : public Fetching {
	Reading(ClientContext &context, shared_ptr<Site> site, const IssueScanBind &bind, Asked asked,
	        const vector<ColumnIndex> &indexes)
	    : Fetching(std::move(site), bind.attached.options.projects, asked), context(context), metadata(bind.metadata),
	      rich_text(bind.attached.options.rich_text), keep_order(bind.keep_order), counts(bind.counts) {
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
	const shared_ptr<const Metadata> metadata;
	const RichText rich_text;
	const bool keep_order;            //!< the rows of a block come in the order it was given in
	bool counts;                      //!< rows without values: nothing of the issues is read
	std::set<string> not_from_search; //!< a block reads them, as the search may show them as they were
	vector<Output> outputs;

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

//! The issues of one block as rows.
class IssueBlock : public PageSource {
public:
	IssueBlock(shared_ptr<Reading> scan_p, std::vector<std::string> ids)
	    : scan(std::move(scan_p)), fetch(scan, ids), proof(scan->site) {
		for (size_t i = 0; scan->keep_order && i < ids.size(); i++) {
			place.emplace(ids[i], i);
		}
	}

	Request Next() override {
		request = fetch.IsDone() ? scan->site->Api().Myself() : fetch.Next();
		return request;
	}

	PageStep Accept(Response &answer) override {
		rows = Rows();
		if (fetch.IsDone()) {
			proof.Settle(answer);
			Release();
			return PageStep::DONE;
		}
		FetchedPage page;
		if (!fetch.Accept(answer, proof, page)) {
			return PageStep::SMALLER_PAGE;
		}
		held.push_back(std::move(page));
		// After the first rows of a LIMIT nobody may ask for the others, nor for the proof that comes with them.
		if (!proof.IsOpen() && (fetch.IsDone() || !scan->keep_order)) {
			Release();
		}
		return fetch.IsDone() && !proof.IsOpen() ? PageStep::DONE : PageStep::MORE;
	}

	PageStep Failed(const Outcome &outcome) override {
		if (!fetch.IsDone() && fetch.Failed(outcome)) {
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

	const shared_ptr<Reading> scan;
	IssueFetch fetch;
	Request request; //!< sent last; once the fetch is done, that is the proof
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
			LeaveOut(next);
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
		if (IsTooMuch(outcome) && AskForLess()) {
			return PageStep::SMALLER_PAGE;
		}
		pages.Failed(outcome);
	}

	void Decode(DataChunk &output) override {
		if (!rows.Decode(*scan, output)) {
			rows = Rows();
		}
	}

private:
	//! Those that a block reads.
	void LeaveOut(ListedPage &listed) const {
		size_t kept = 0;
		for (size_t i = 0; i < listed.ids.size(); i++) {
			if (!scan->not_from_search.count(listed.ids[i])) {
				listed.ids[kept] = listed.ids[i];
				listed.issues[kept++] = listed.issues[i];
			}
		}
		listed.ids.resize(kept);
		listed.issues.resize(kept);
	}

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

//! Error 8, for each status column under its own name.
void RefuseMistakes(const Pred &pred, const Metadata &metadata) {
	for (auto &child : pred.children) {
		RefuseMistakes(child, metadata);
	}
	for (auto &column : metadata.columns) {
		const auto mistake = pred.children.empty() && column.field_id == pred.field_id
		                         ? FindMistake(pred, "issues." + column.name + ".category")
		                         : string();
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
	const bool own_jql = bind.HasOwnJql(); // it decides too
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

void PushFilters(ClientContext &context, LogicalGet &get, FunctionData *bind_data,
                 vector<unique_ptr<Expression>> &filters) {
	auto &bind = bind_data->Cast<IssueScanBind>();
	ChooseIssues(context, bind, filters, [&](const Expression &filter) {
		const auto pred = ToPred(filter, get, *bind.metadata);
		RefuseMistakes(pred, *bind.metadata); // sent or not: it does not mean what its author thinks
		return pred;
	});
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

//! One range per block of these issues, after the ranges that there are already. They count as asked at once: a
//! range that is never opened must not look as if it had been read.
void AddBlocks(PagedScanOptions &options, const std::vector<std::string> &ids, size_t size,
               const shared_ptr<UnreadScan> &unread, const MakeBlock &make) {
	const auto before = options.ranges;
	const auto open = options.open;
	const auto blocks = (ids.size() + size - 1) / size;
	options.ranges += blocks;
	if (unread) {
		unread->Expect(blocks, ids.size());
	}
	options.open = [before, open, ids, size, unread, make](size_t range) {
		if (range < before) {
			return open(range);
		}
		const auto first = (range - before) * size, end = MinValue(first + size, ids.size());
		auto block = make(std::vector<std::string>(ids.begin() + static_cast<std::ptrdiff_t>(first),
		                                           ids.begin() + static_cast<std::ptrdiff_t>(end)),
		                  false);
		return unread ? UnreadScan::Follow(unread, std::move(block)) : std::move(block);
	};
}

unique_ptr<GlobalTableFunctionState> InitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<IssueScanBind>();
	auto state = make_uniq<IssueScanState>();
	const auto site = PresentSite(context, *bind.attached.site); // the statement can be an old, prepared one
	const auto sent = SentNow(context, *site, bind);
	const auto unread = BeginUnread(context, sent);
	if (sent.nothing) {
		return std::move(state);
	}
	const auto scan = make_shared_ptr<Reading>(context, site, bind, sent.asked, input.column_indexes);
	scan->unread = unread;
	auto options = site->ScanOptions(context);
	site->Me(context); // LoginProof compares with it
	GiveUpHeavyBlocks(options.policy);
	const auto way = WayOf(bind, sent);
	const MakeBlock make = [scan](std::vector<std::string> block, bool) {
		return std::unique_ptr<PageSource>(new IssueBlock(scan, std::move(block)));
	};
	if (way == Way::SEARCH || (way == Way::COUNT && scan->counts)) {
		SearchRequest search;
		search.jql = JqlOf(bind, sent, LISTING_ORDER);
		const bool beside = !bind.HasOwnJql() && !sent.recent.empty();
		if (bind.HasOwnJql()) {
			search.reconcile = ToReconcile(sent.recent);
		} else {
			scan->not_from_search.insert(sent.recent.begin(), sent.recent.end());
		}
		ReadSearch(options, scan, std::move(search), bind);
		if (beside) {
			AddBlocks(options, sent.recent, scan->rule.first, unread, make);
		}
	} else {
		ReadBlocks(options, *scan, bind, sent, make);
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

//! Tells when every issue is listed.
class FollowedListing : public RangeListing {
public:
	FollowedListing(shared_ptr<UnreadScan> unread, std::shared_ptr<RangeListing> listing)
	    : unread(std::move(unread)), listing(std::move(listing)) {
	}
	Request Next() override {
		return listing->Next();
	}
	PageStep Accept(Response &answer, std::vector<std::unique_ptr<PageSource>> &ranges) override {
		const auto step = listing->Accept(answer, ranges);
		if (step == PageStep::DONE) {
			unread->ExpectNoMore();
		}
		return step;
	}
	PageStep Failed(const Outcome &outcome) override {
		return listing->Failed(outcome);
	}

private:
	const shared_ptr<UnreadScan> unread;
	const std::shared_ptr<RangeListing> listing;
};

template <class FN>
struct NoCopy;
template <class RESULT, class... ARGS>
struct NoCopy<RESULT (*)(ARGS...)> {
	static RESULT Refuse(ARGS...) {
		throw NotImplementedException("a scan of Jira cannot be written into a plan");
	}
};

} // namespace

bool PushdownIsOn(ClientContext &context) {
	Value on;
	return !duckdb_compat::TryGetContextSetting(context, "jira_pushdown", on) || on.IsNull() || BooleanValue::Get(on);
}

void ChooseIssues(ClientContext &context, IssueScanBind &bind, const vector<unique_ptr<Expression>> &filters,
                  const std::function<Pred(const Expression &filter)> &read) {
	bool any = false;
	for (auto &filter : filters) {
		const auto sql = filter->ToString();
		if (std::any_of(bind.filters.begin(), bind.filters.end(),
		                [&](const IssueFilter &known) { return known.sql == sql; })) {
			continue;
		}
		any = true;
		AddFilter(bind, read(*filter), sql);
	}
	if (any) {
		bind.sent = SendFilters(context, *bind.attached.site, bind);
	}
}

SentFilters SentNow(ClientContext &context, Site &site, const IssueScanBind &bind) {
	const bool holds = Now() - bind.sent.at < std::chrono::seconds(SENT_HOLDS_SECONDS) && PushdownIsOn(context);
	auto sent = holds ? bind.sent : SendFilters(context, site, bind);
	if (!sent.nothing && sent.ids_or_keys.empty()) { // else no search is asked
		sent.recent = ChangedLately(context, site);
	}
	return sent;
}

vector<string> ChangedLately(ClientContext &context, Site &site) {
	vector<string> ids;
	std::vector<std::string> keys;
	size_t place = 0; // of the ids of the keys: where the newest key stood
	uint64_t number;
	for (auto &name : site.Recent().Of(Now())) {
		if (ParseIssueId(name, number)) {
			ids.push_back(name);
		} else if (IsIssueKey(StringUtil::Upper(name))) {
			place = keys.empty() ? ids.size() : place;
			keys.push_back(StringUtil::Upper(name));
		}
	}
	if (keys.empty()) {
		return ids;
	}
	vector<string> of_keys;
	for (size_t first = 0; first < keys.size(); first += MOST_KEYS) {
		const std::vector<std::string> asked(keys.begin() + static_cast<std::ptrdiff_t>(first),
		                                     keys.begin() +
		                                         static_cast<std::ptrdiff_t>(MinValue(first + MOST_KEYS, keys.size())));
		auto answer = site.Send(context, site.Api().Fetch(asked, {"project"}));
		if (!site.Proven(answer)) { // who is not logged in finds no issue
			site.ProveLogin(context, answer.Header("x-aaccountid"));
		}
		FetchedPage page;
		string error;
		if (!ReadFetchedPage(std::move(answer.body), asked, Asked::KEYS, ProjectScope(), page, error)) {
			throw IOException(error);
		}
		for (auto &issue : page.issues) {
			of_keys.push_back(JsonText(issue, "id"));
		}
		for (auto &undelivered : page.again) { // there, so the block of the scan asks again
			if (ParseIssueId(undelivered, number)) {
				of_keys.push_back(undelivered);
			}
		}
	}
	ids.insert(ids.begin() + static_cast<std::ptrdiff_t>(place), of_keys.begin(), of_keys.end());
	std::set<string> there;
	ids.erase(std::remove_if(ids.begin(), ids.end(), [&](const string &id) { return !there.insert(id).second; }),
	          ids.end());
	return ids;
}

std::vector<std::string> ToReconcile(const vector<string> &recent) {
	return {recent.begin(),
	        recent.begin() + static_cast<std::ptrdiff_t>(MinValue<size_t>(MOST_RECONCILED, recent.size()))};
}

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

shared_ptr<UnreadScan> BeginUnread(ClientContext &context, const SentFilters &sent) {
	auto unread = UnreadIssues::Begin(context);
	if (unread && sent.nothing) {
		unread->ExpectNoMore();
	}
	return unread;
}

void ReadBlocks(PagedScanOptions &options, const Fetching &scan, const IssueScanBind &bind, const SentFilters &sent,
                const MakeBlock &make_block) {
	auto &names = sent.ids_or_keys;
	const auto unread = scan.unread;
	if (names.empty()) {
		auto make = make_block;
		if (unread) {
			make = [unread, make_block](std::vector<std::string> ids, bool listed) {
				unread->Expect(1, ids.size());
				return UnreadScan::Follow(unread, make_block(std::move(ids), listed));
			};
		}
		SearchRequest search;
		search.jql = JqlOf(bind, sent, LISTING_ORDER);
		search.max = MOST_IDS;
		std::vector<std::string> beside;
		if (bind.HasOwnJql()) {
			search.reconcile = ToReconcile(sent.recent);
		} else {
			beside.assign(sent.recent.begin(), sent.recent.end());
		}
		const auto make_range = [make](bool listed) {
			return [make, listed](std::vector<IssueListing::Listed> block) {
				std::vector<std::string> ids;
				for (auto &issue : block) {
					ids.push_back(std::move(issue.id));
				}
				return make(std::move(ids), listed);
			};
		};
		options.listing = std::make_shared<IssueListing>(scan.site, std::move(search), scan.scope, scan.rule,
		                                                 make_range(true), std::move(beside), make_range(false));
		if (unread) {
			options.listing = std::make_shared<FollowedListing>(unread, std::move(options.listing));
		}
		return;
	}
	options.ranges = 0;
	AddBlocks(options, {names.begin(), names.end()}, scan.rule.first, unread, make_block);
	if (unread) {
		unread->ExpectNoMore();
		if (sent.asked == Asked::KEYS) {
			unread->CannotTell(); // an issue can come under another key
		}
	}
}

void RefuseCopies(TableFunction &function) {
	function.serialize = NoCopy<table_function_serialize_t>::Refuse;
	function.deserialize = NoCopy<table_function_deserialize_t>::Refuse;
	function.verify_serialization = false;
}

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
	RefuseCopies(function);
	return function;
}

} // namespace jira
} // namespace duckdb
