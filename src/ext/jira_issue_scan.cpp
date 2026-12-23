#include "jira_issue_scan.hpp"

#include "jira_blocks.hpp"
#include "jira_decode.hpp"
#include "jira_ids.hpp"
#include "jira_json.hpp"
#include "jira_listing.hpp"
#include "jira_login_proof.hpp"

#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb_compat.hpp"

#include <algorithm>
#include <set>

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

//! customfield_10035 for a virtual column; empty for the row id and others.
string FieldOfVirtual(column_t id) {
	const auto number = id - VIRTUAL_COLUMN_START;
	return number < VIRTUAL_COLUMN_START / 2 ? "customfield_" + std::to_string(number) : string();
}

//! The column of the metadata that a column id of DuckDB means; null for the row id and others.
const FieldColumn *ColumnOf(const Metadata &metadata, const ColumnIndex &index) {
	const auto id = index.GetPrimaryIndex();
	if (!index.IsVirtualColumn()) {
		return id < metadata.columns.size() ? &metadata.columns[id] : nullptr;
	}
	const auto field = FieldOfVirtual(id);
	for (auto &column : metadata.columns) {
		if (!field.empty() && column.field_id == field) {
			return &column;
		}
	}
	return nullptr;
}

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
	      scope(bind.attached.options.projects), asked(bind.asked) {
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
		if (!ReadFetchedPage(std::move(answer.body), asked, scan->asked, scan->scope, !scan->fields.empty(), page,
		                     error)) {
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
	idx_t at = 0; //!< of the page, the next to decode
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

// ------------------------------------------------------------------ key = 'SUP-7', id IN ('10042', '10043')

namespace shape { // the same expressions on DuckDB 1.5 and 2.0

template <class E>
auto Children(const E &e, int) -> decltype((e.GetChildren())) {
	return e.GetChildren();
}
template <class E>
auto Children(const E &e, long) -> decltype((e.children)) {
	return e.children;
}
template <class E>
auto Binding(const E &e, int) -> decltype((e.Binding())) {
	return e.Binding();
}
template <class E>
auto Binding(const E &e, long) -> decltype((e.binding)) {
	return e.binding;
}
inline idx_t Number(idx_t index) {
	return index;
}
template <class INDEX>
auto Number(const INDEX &index) -> decltype(index.GetIndex()) {
	return index.GetIndex();
}
using Sides = std::pair<const Expression *, const Expression *>;
template <class C>
auto SidesOf(const Expression &e, int) -> decltype(C::Left(std::declval<const BoundFunctionExpression &>()), Sides()) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return {nullptr, nullptr};
	}
	auto &f = e.Cast<BoundFunctionExpression>();
	return {&C::Left(f), &C::Right(f)};
}
template <class C>
auto SidesOf(const Expression &e, long) -> decltype(std::declval<const C &>().left, Sides()) {
	if (e.GetExpressionClass() != C::TYPE) {
		return {nullptr, nullptr};
	}
	auto &c = e.Cast<C>();
	return {c.left.get(), c.right.get()};
}

} // namespace shape

//! `id` or `key` itself, without a cast or a function around it.
const FieldColumn *NameColumn(const Expression &e, const LogicalGet &get, const Metadata &metadata) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return nullptr;
	}
	const auto place = shape::Number(shape::Binding(e.Cast<BoundColumnRefExpression>(), 0).column_index);
	auto &ids = get.GetColumnIds();
	const auto column = place < ids.size() ? ColumnOf(metadata, ids[place]) : nullptr;
	return column && (column->name == "id" || column->name == "key") ? column : nullptr;
}

//! A constant that is no text means: not one of these filters. NULL equals nothing and is left out.
bool AddText(const Expression &e, vector<string> &out) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		return false;
	}
	auto &value = duckdb_compat::ConstantValue(e.Cast<BoundConstantExpression>());
	if (value.type().id() != LogicalTypeId::VARCHAR) {
		return false;
	}
	if (!value.IsNull()) {
		out.push_back(StringValue::Get(value));
	}
	return true;
}

//! The texts that the filter compares `id` or `key` with; null if it is another filter.
const FieldColumn *NamesOf(const Expression &filter, const LogicalGet &get, const Metadata &metadata,
                           vector<string> &names) {
	if (filter.GetExpressionType() == ExpressionType::COMPARE_EQUAL) {
		const auto sides = shape::SidesOf<BoundComparisonExpression>(filter, 0);
		if (!sides.first) {
			return nullptr;
		}
		const auto left = NameColumn(*sides.first, get, metadata);
		const auto column = left ? left : NameColumn(*sides.second, get, metadata);
		return column && AddText(left ? *sides.second : *sides.first, names) ? column : nullptr;
	}
	if (filter.GetExpressionType() != ExpressionType::COMPARE_IN ||
	    filter.GetExpressionClass() != ExpressionClass::BOUND_OPERATOR) {
		return nullptr;
	}
	auto &children = shape::Children(filter.Cast<BoundOperatorExpression>(), 0);
	const auto column = children.empty() ? nullptr : NameColumn(*children[0], get, metadata);
	for (idx_t i = 1; column && i < children.size(); i++) {
		if (!AddText(*children[i], names)) {
			return nullptr;
		}
	}
	return column;
}

//! Reads the issues that the WHERE clause names without a search. All filters stay with DuckDB, which also removes what
//! Jira finds by an old key or in another case.
void PushFilters(ClientContext &context, LogicalGet &get, FunctionData *bind_data,
                 vector<unique_ptr<Expression>> &filters) {
	auto &bind = bind_data->Cast<IssueScanBind>();
	Value on;
	if (duckdb_compat::TryGetContextSetting(context, "jira_pushdown", on) && !on.IsNull() && !BooleanValue::Get(on)) {
		return;
	}
	if (!bind.jql.where.empty() || bind.keep_order) {
		return; // the user's own JQL decides too
	}
	for (auto &filter : filters) {
		vector<string> names;
		const auto column = NamesOf(*filter, get, *bind.metadata, names);
		if (!column || bind.way == Way::BY_ID) { // one such filter is enough
			continue;
		}
		const bool by_id = column->name == "id";
		bind.way = Way::BY_ID;
		bind.asked = by_id ? Asked::IDS : Asked::KEYS;
		std::set<string> used;
		for (auto &name : names) {
			uint64_t number;
			if ((by_id ? ParseIssueId(name, number) : IsIssueKey(name)) && used.insert(name).second) {
				bind.ids_or_keys.push_back(name); // no issue has another text
			}
		}
		bind.nothing = bind.ids_or_keys.empty();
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
