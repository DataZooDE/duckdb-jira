// The scan of the lists that Jira pages by startAt. A list ends only at an empty page, as a short one need not be the
// last. Rows that move towards the end while it is read come twice and are dropped. A removed row would move another
// one to a page that was read already, without a trace: so the page after a full one repeats its last row, and if
// nothing on it was seen before, rows were removed and the scan fails.
#include "jira_list_scan.hpp"

#include "jira_decode.hpp"
#include "jira_json.hpp"
#include "jira_login_proof.hpp"
#include "jira_expression.hpp"
#include "jira_pushdown.hpp"

#include "datazoo/http_duckdb/paged_scan.hpp"

#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

#include <algorithm>
#include <cstdlib>
#include <mutex>
#include <set>
#include <unordered_set>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace http = datazoo::http;
using http::PageSource;
using http::PageStep;

string IdText(yyjson_val *value) {
	return yyjson_is_uint(value) ? std::to_string(yyjson_get_uint(value)) : JsonText(value);
}

yyjson_val *MemberAt(yyjson_val *row, const string &member) {
	size_t from = 0;
	for (auto dot = member.find('.'); dot != string::npos; dot = member.find('.', from)) {
		row = JsonMember(row, member.substr(from, dot - from).c_str());
		from = dot + 1;
	}
	return JsonMember(row, member.c_str() + from);
}

namespace {

// ------------------------------------------------------------------ paging

//! The pages of one list, one after another.
class Pager {
public:
	Pager(shared_ptr<Site> site_p, ListPages pages_p, string array_p, string id_p, string skip_refusal_p, bool whole_p)
	    : site(std::move(site_p)), pages(std::move(pages_p)), array(std::move(array_p)), id(std::move(id_p)),
	      skip_refusal(std::move(skip_refusal_p)), whole(whole_p), proof(site) {
	}

	Request Next() {
		request = proof.IsOpen() ? site->Api().Myself() : pages(at);
		return request;
	}

	//! `rows`: those to hand out now, each new to this list; they live until the next call. True: the list is read.
	bool Accept(Response &answer, std::vector<yyjson_val *> &rows) {
		rows.clear();
		if (proof.IsOpen()) {
			proof.Settle(answer);
			rows.swap(held);
			return ended;
		}
		held.clear();
		if (answer.status == 400 && at == 0 && !skip_refusal.empty() &&
		    answer.body.find(skip_refusal) != string::npos) {
			site->CheckAnswer(answer);
			proof.Look(answer);
			ended = true;
			return !proof.IsOpen();
		}
		site->CheckAnswer(request, answer);
		proof.Look(answer);
		Read(answer, held);
		if (proof.IsOpen()) { // no row before the login is proven
			return false;
		}
		rows.swap(held);
		return ended;
	}

	[[noreturn]] void Failed(const http::Outcome &outcome) const {
		site->NoAnswer(request, outcome);
	}

private:
	string Path() const {
		return request.target.substr(0, request.target.find('?'));
	}

	//! How many rows a page can hold: what the answer says, else what was asked for.
	size_t PageSize(yyjson_val *root) const {
		const auto said = JsonMember(root, "maxResults");
		if (yyjson_is_uint(said)) {
			return yyjson_get_uint(said);
		}
		const auto asked = request.target.find("maxResults=");
		return asked == string::npos ? 0 : std::strtoull(request.target.c_str() + asked + 11, nullptr, 10);
	}

	void Read(Response &answer, std::vector<yyjson_val *> &rows) {
		doc = ReadJson(answer.body);
		const auto root = JsonRoot(doc);
		const auto values = array.empty() ? root : JsonMember(root, array.c_str());
		if (!yyjson_is_arr(values)) {
			throw IOException("Jira answered GET " + Path() + " without a list");
		}
		const auto count = yyjson_arr_size(values);
		bool known = false;
		size_t i, n;
		yyjson_val *row;
		yyjson_arr_foreach(values, i, n, row) {
			auto key = IdText(JsonMember(row, id.c_str()));
			if (key.empty()) {
				throw IOException("Jira answered GET " + Path() + " with a row without its " + id);
			}
			if (seen.insert(std::move(key)).second) {
				rows.push_back(row);
			} else {
				known = true;
			}
		}
		if (overlaps && !known) {
			throw IOException("Rows were removed from GET " + Path() +
			                  " while it was read, so others could be missing. Run the statement again");
		}
		if (count == 0 || whole) {
			ended = true;
			return;
		}
		// A server that does not page would send the same rows for ever. One such page can be rows that moved.
		if (!overlaps) {
			stale = rows.empty() ? stale + 1 : 0;
			if (stale == 2) {
				throw IOException("Jira brought the same rows twice for GET " + Path());
			}
		}
		// only after a full page: a shorter one is most likely the last, and repeating its row would cost a request
		overlaps = !rows.empty() && count > 1 && count >= PageSize(root);
		at += count - (overlaps ? 1 : 0);
	}

	const shared_ptr<Site> site;
	const ListPages pages;
	const string array, id, skip_refusal;
	const bool whole;
	Request request; //!< sent last
	LoginProof proof;
	JsonDoc doc {nullptr, yyjson_doc_free};
	std::vector<yyjson_val *> held; //!< not to be shown before the proof
	std::unordered_set<std::string> seen;
	size_t at = 0, stale = 0;
	bool overlaps = false; //!< the next page begins with the last row of this one
	bool ended = false;
};

// ------------------------------------------------------------------ the columns

LogicalType TypeOfColumn(ListKind kind) {
	switch (kind) {
	case ListKind::FLAG:
		return LogicalType::BOOLEAN;
	case ListKind::DATE:
		return TypeOf(FieldKind::DATE, RichText::TEXT);
	case ListKind::TIMESTAMP:
		return TypeOf(FieldKind::TIMESTAMP, RichText::TEXT);
	case ListKind::USER:
		return TypeOf(FieldKind::USER, RichText::TEXT);
	default:
		return LogicalType::VARCHAR;
	}
}

//! False: the value did not fit; it is NULL then.
bool DecodeColumn(yyjson_val *value, ListKind kind, const string &of, Vector &out, idx_t row) {
	const bool absent = !value || yyjson_is_null(value);
	switch (kind) {
	case ListKind::RANGE:
		out.SetValue(row, Value(of));
		return true;
	case ListKind::FLAG: {
		const bool fits = absent || yyjson_is_bool(value);
		out.SetValue(row, fits ? Value::BOOLEAN(yyjson_is_true(value)) : Value(LogicalType::BOOLEAN));
		return fits;
	}
	case ListKind::ID: {
		const auto text = IdText(value);
		out.SetValue(row, text.empty() ? Value(LogicalType::VARCHAR) : Value(text));
		return absent || !text.empty();
	}
	case ListKind::DATE:
		return DecodeField(value, FieldKind::DATE, RichText::TEXT, out, row);
	case ListKind::TIMESTAMP:
		return DecodeField(value, FieldKind::TIMESTAMP, RichText::TEXT, out, row);
	case ListKind::USER:
		return DecodeField(value, FieldKind::USER, RichText::TEXT, out, row);
	default:
		return DecodeField(value, FieldKind::TEXT, RichText::TEXT, out, row);
	}
}

// ------------------------------------------------------------------ the scan

struct ListBind : public TableFunctionData {
	shared_ptr<const ListTable> table;
	Attached attached;
	bool filtered = false;
	std::set<string> only; //!< if filtered
};

//! What the lists of one scan share.
struct Reading {
	ClientContext &context; //!< for Decode, which runs only while the query does
	const shared_ptr<const ListTable> table;
	const Attached attached;
	const vector<column_t> columns; //!< of the output
	const std::map<string, string> looked_up; //!< for the LOOKUP columns
	std::mutex lock;
	std::unordered_set<std::string> shown; //!< ids of all lists

	bool IsNew(yyjson_val *row) {
		std::lock_guard<std::mutex> guard(lock);
		return shown.insert(IdText(JsonMember(row, table->id.c_str()))).second;
	}

	void Decode(yyjson_val *row, const string &of, DataChunk &output, idx_t at) const {
		for (idx_t i = 0; i < columns.size(); i++) {
			auto &out = output.data[i];
			if (columns[i] >= table->columns.size()) { // a virtual column: nothing is asked of it (count(*))
				out.SetValue(at, Value(out.GetType()));
				continue;
			}
			auto &column = table->columns[columns[i]];
			const auto value = MemberAt(row, column.member);
			if (column.kind == ListKind::LOOKUP) { // a value that is no id is noted at the column that shows the id
				const auto found = looked_up.find(IdText(value));
				out.SetValue(at, found == looked_up.end() ? Value(LogicalType::VARCHAR) : Value(found->second));
				continue;
			}
			if (!DecodeColumn(value, column.kind, of, out, at)) {
				RecordConversionFailure(context, table->name, column.name, IdText(JsonMember(row, table->id.c_str())),
				                        value, out.GetType());
			}
		}
	}
};

class ListSource : public PageSource {
public:
	ListSource(shared_ptr<Reading> scan_p, const ListRange &range)
	    : scan(std::move(scan_p)), of(range.of), pager(scan->attached.site, range.pages, scan->table->array,
	                                                  scan->table->id, scan->table->skip_refusal, scan->table->whole) {
	}

	Request Next() override {
		return pager.Next();
	}

	PageStep Accept(Response &answer) override {
		std::vector<yyjson_val *> all;
		const bool ended = pager.Accept(answer, all);
		rows.clear();
		at = 0;
		auto &keep = scan->table->keep;
		for (auto row : all) {
			if ((!keep || keep(scan->attached, row)) && scan->IsNew(row)) {
				rows.push_back(row);
			}
		}
		return ended ? PageStep::DONE : PageStep::MORE;
	}

	PageStep Failed(const http::Outcome &outcome) override {
		pager.Failed(outcome);
	}

	void Decode(DataChunk &output) override {
		const auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, rows.size() - at);
		for (idx_t i = 0; i < count; i++) {
			scan->Decode(rows[at + i], of, output, i);
		}
		at += count;
		duckdb_compat::SetChildCardinality(output, count);
	}

private:
	const shared_ptr<Reading> scan;
	const string of;
	Pager pager;
	std::vector<yyjson_val *> rows; //!< of the pager's page
	idx_t at = 0;
};

// ------------------------------------------------------------------ the filter on one column

//! The column of the table behind an expression, also behind a cast of an id to an integer: Jira's ids have no leading
//! zeros, so an equal number is an equal text.
bool IsFilterColumn(const Expression &e, const LogicalGet &get, const ListTable &table) {
	auto column = &e;
	if (const auto inner = shape::CastOf<BoundCastExpression>(e, 0)) {
		if (!duckdb_compat::ReturnType(e).IsIntegral()) {
			return false;
		}
		column = &*inner;
	}
	if (column->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return false;
	}
	const auto &binding = shape::Binding(column->Cast<BoundColumnRefExpression>(), 0);
	const auto place = shape::Number(binding.column_index);
	auto &ids = get.GetColumnIds();
	if (!(binding.table_index == get.table_index) || place >= ids.size() || ids[place].IsVirtualColumn()) {
		return false;
	}
	auto &found = table.columns[ids[place].GetPrimaryIndex()];
	return found.name == table.filter && (column == &e || found.kind == ListKind::ID);
}

//! False: no constant, or one that does not compare as the text does (a collation).
bool AddConstant(const Expression &e, std::set<string> &values) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		return false;
	}
	auto &value = duckdb_compat::ConstantValue(e.Cast<BoundConstantExpression>());
	if (value.IsNull()) {
		return true; // equals nothing
	}
	const bool text = value.type().id() == LogicalTypeId::VARCHAR && StringType::GetCollation(value.type()).empty();
	if (!text && !value.type().IsIntegral()) {
		return false;
	}
	values.insert(value.ToString());
	return true;
}

//! Whether the filter lets only some values of the column pass; `values` are those.
bool ValuesOf(const Expression &e, const LogicalGet &get, const ListTable &table, std::set<string> &values) {
	const auto type = e.GetExpressionType();
	if (type == ExpressionType::COMPARE_EQUAL) {
		const auto sides = shape::SidesOf<BoundComparisonExpression>(e, 0);
		if (!sides.first) {
			return false;
		}
		const bool left = IsFilterColumn(*sides.first, get, table);
		return (left || IsFilterColumn(*sides.second, get, table)) &&
		       AddConstant(left ? *sides.second : *sides.first, values);
	}
	if (type == ExpressionType::COMPARE_IN) {
		auto &children = shape::Children(e.Cast<BoundOperatorExpression>(), 0);
		if (!IsFilterColumn(*children[0], get, table)) {
			return false;
		}
		for (idx_t i = 1; i < children.size(); i++) {
			if (!AddConstant(*children[i], values)) {
				return false;
			}
		}
		return true;
	}
	if (type == ExpressionType::CONJUNCTION_OR) {
		auto &children = shape::Children(e.Cast<BoundConjunctionExpression>(), 0);
		return std::all_of(children.begin(), children.end(), [&](const unique_ptr<Expression> &child) {
			return ValuesOf(*child, get, table, values);
		});
	}
	return false;
}

void Refuse(Pred pred, const ListTable &table) {
	for (auto &child : pred.children) {
		Refuse(child, table);
	}
	for (auto &column : table.columns) {
		if (column.kind != ListKind::CATEGORY || !pred.children.empty() || pred.field_id != column.name) {
			continue;
		}
		pred.kind = FieldKind::STATUS;
		pred.part = FieldPart::CATEGORY;
		const auto mistake = FindMistake(pred, table.name + "." + column.name);
		if (!mistake.empty()) {
			throw BinderException(mistake);
		}
	}
}

//! Error 8 for a CATEGORY column, as for issues: `category <> 'Done'` would silently keep the closed ones. The filters
//! are read as those of issues are, so each column is described as a text field of its own name.
void RefuseMistakes(const LogicalGet &get, const ListTable &table, const vector<unique_ptr<Expression>> &filters) {
	if (std::none_of(table.columns.begin(), table.columns.end(),
	                 [](const ListColumn &column) { return column.kind == ListKind::CATEGORY; })) {
		return;
	}
	Metadata described;
	for (auto &column : table.columns) {
		described.columns.push_back({column.name, column.name, column.name, FieldKind::TEXT});
	}
	for (auto &filter : filters) {
		Refuse(ToPred(*filter, get, described), table);
	}
}

//! The filters stay with DuckDB; they only choose which lists are read.
void PushFilters(ClientContext &context, LogicalGet &get, FunctionData *bind_data,
                 vector<unique_ptr<Expression>> &filters) {
	auto &bind = bind_data->Cast<ListBind>();
	RefuseMistakes(get, *bind.table, filters); // sent or not: it does not mean what its author thinks
	Value on;
	if (bind.table->filter.empty() || (duckdb_compat::TryGetContextSetting(context, "jira_pushdown", on) &&
	                                   !on.IsNull() && !BooleanValue::Get(on))) {
		return;
	}
	for (auto &filter : filters) {
		std::set<string> values;
		if (!ValuesOf(*filter, get, *bind.table, values)) {
			continue;
		}
		if (bind.filtered) { // all of the filters hold
			std::set<string> both;
			std::set_intersection(values.begin(), values.end(), bind.only.begin(), bind.only.end(),
			                      std::inserter(both, both.begin()));
			values.swap(both);
		}
		bind.filtered = true;
		bind.only = std::move(values);
	}
}

struct ListState : public GlobalTableFunctionState {
	unique_ptr<http::PagedScan> pages; //!< null: there is no list to read
	idx_t MaxThreads() const override {
		return pages ? pages->MaxThreads() : 1;
	}
};

struct ListLocal : public LocalTableFunctionState {
	http::PagedScan::Local pages;
};

unique_ptr<GlobalTableFunctionState> InitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ListBind>();
	auto state = make_uniq<ListState>();
	if (bind.filtered && bind.only.empty()) {
		return std::move(state);
	}
	auto attached = bind.attached;
	attached.site = PresentSite(context, *attached.site); // the statement can be an old, prepared one
	attached.site->Me(context);                           // LoginProof compares with it
	std::map<string, string> looked_up;
	if (std::any_of(input.column_ids.begin(), input.column_ids.end(), [&](column_t id) {
		    return id < bind.table->columns.size() && bind.table->columns[id].kind == ListKind::LOOKUP;
	    })) {
		looked_up = bind.table->lookup(context, attached);
	}
	auto ranges = make_shared_ptr<vector<ListRange>>(
	    bind.table->ranges(context, attached, vector<string>(bind.only.begin(), bind.only.end())));
	if (ranges->empty()) {
		return std::move(state);
	}
	const auto scan = shared_ptr<Reading>(new Reading {context, bind.table, attached, input.column_ids,
	                                                    std::move(looked_up), {}, {}});
	auto options = attached.site->ScanOptions(context);
	options.ranges = ranges->size();
	options.open = [scan, ranges](size_t range) {
		return std::unique_ptr<PageSource>(new ListSource(scan, (*ranges)[range]));
	};
	state->pages = make_uniq<http::PagedScan>(context, std::move(options), "Jira cannot be reached");
	return std::move(state);
}

unique_ptr<LocalTableFunctionState> InitLocal(ExecutionContext &, TableFunctionInitInput &,
                                              GlobalTableFunctionState *) {
	return make_uniq<ListLocal>();
}

void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<ListState>();
	if (state.pages) {
		state.pages->Read(context, input, input.local_state->Cast<ListLocal>().pages, output);
	}
}

OperatorPartitionData Partition(ClientContext &, TableFunctionGetPartitionInput &input) {
	return http::PagedScan::Partition(input.local_state->Cast<ListLocal>().pages);
}

//! As for the scan of issues: a plan is not to be copied by writing it.
template <class FN>
struct NoCopy;
template <class RESULT, class... ARGS>
struct NoCopy<RESULT (*)(ARGS...)> {
	static RESULT Refuse(ARGS...) {
		throw NotImplementedException("a scan of Jira cannot be written into a plan");
	}
};

TableFunction ListFunction() {
	TableFunction function("jira_list", {}, Scan, nullptr, InitGlobal, InitLocal);
	function.projection_pushdown = true;
	function.pushdown_complex_filter = PushFilters;
	function.get_partition_data = Partition;
	function.serialize = NoCopy<table_function_serialize_t>::Refuse;
	function.deserialize = NoCopy<table_function_deserialize_t>::Refuse;
	function.verify_serialization = false;
	return function;
}

} // namespace

TableSpec ListSpec(ListTable table) {
	TableSpec spec;
	spec.name = table.name;
	for (auto &column : table.columns) {
		spec.columns.push_back(column.name);
		spec.types.push_back(TypeOfColumn(column.kind));
	}
	const auto shared = make_shared_ptr<const ListTable>(std::move(table));
	spec.bind = [shared](ClientContext &, const Attached &attached) {
		auto bind = make_uniq<ListBind>();
		bind->table = shared;
		bind->attached = attached;
		return unique_ptr<FunctionData>(std::move(bind));
	};
	spec.function = ListFunction;
	return spec;
}

void ReadList(ClientContext &context, const shared_ptr<Site> &site, const ListPages &pages, const string &array, const string &id,
              const std::function<void(yyjson_val *row)> &each,
              const std::function<void(const Request &request, Response &answer)> &look) {
	Pager pager(site, pages, array, id, string(), false);
	std::vector<yyjson_val *> rows;
	for (bool ended = false; !ended;) {
		const auto request = pager.Next();
		auto answer = site->Ask(context, request);
		if (look) {
			look(request, answer);
		}
		ended = pager.Accept(answer, rows);
		for (auto row : rows) {
			each(row);
		}
	}
}

} // namespace jira
} // namespace duckdb
