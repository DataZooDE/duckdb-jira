// What ToPred makes of every way to write a filter, seen by a table function with made-up rows that stands for the
// issues table: no mock. The random filters at the end check that no Pred is stricter than its SQL.
#include "../cpp/random_input.hpp"

#include "jira_issue_scan.hpp"
#include "jira_pushdown.hpp"
#include "jira_register.hpp"
#include "jira_time.hpp"

#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb_compat.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <functional>
#include <map>
#include <set>

using namespace duckdb;
using namespace duckdb::jira;

namespace {

shared_ptr<const Metadata> Columns() {
	static const shared_ptr<const Metadata> columns = [] {
		auto metadata = make_shared_ptr<Metadata>();
		metadata->columns = {{"id", "id", "ID", FieldKind::TEXT},
		                     {"key", "key", "Key", FieldKind::TEXT},
		                     {"summary", "summary", "", FieldKind::TEXT},
		                     {"issue_type", "issuetype", "", FieldKind::ISSUE_TYPE},
		                     {"status", "status", "", FieldKind::STATUS},
		                     {"priority", "priority", "", FieldKind::NAMED},
		                     {"resolution", "resolution", "", FieldKind::NAMED},
		                     {"project", "project", "", FieldKind::PROJECT},
		                     {"parent", "parent", "", FieldKind::ISSUE},
		                     {"assignee", "assignee", "", FieldKind::USER},
		                     {"created", "created", "", FieldKind::TIMESTAMP},
		                     {"due_date", "duedate", "", FieldKind::DATE},
		                     {"labels", "labels", "", FieldKind::TEXT_LIST},
		                     {"components", "components", "", FieldKind::NAMED_LIST},
		                     {"story_points", "customfield_10016", "", FieldKind::NUMBER},
		                     {"sprint", "customfield_10020", "", FieldKind::SPRINT_LIST},
		                     {"severity", "customfield_10035", "", FieldKind::OPTION}};
		for (auto &column : metadata->columns) {
			metadata->types.push_back(TypeOf(column.kind, RichText::TEXT));
		}
		return metadata;
	}();
	return columns;
}

// ------------------------------------------------------------------ made-up rows

Value Maybe(Rng &rng, Value value) {
	return rng.Int(0, 3) == 0 ? Value(value.type()) : value;
}

//! Texts of few kinds, so that filters find something.
string TextOf(Rng &rng, const string &member) {
	static const std::map<string, std::vector<string>> pools {
	    {"id", {"1", "2", "3", "10001"}},       {"key", {"DEV-1", "DEV-2", "SUP-1"}},
	    {"name", {"High", "high", "Low", "3"}}, {"category", {"new", "indeterminate", "done", "undefined"}},
	    {"state", {"active", "closed"}},        {"", {"leak", "Leak", "3", ""}}};
	return rng.Pick(pools.at(member));
}

Value RandomValue(Rng &rng, const LogicalType &type, const string &member) {
	switch (type.id()) {
	case LogicalTypeId::VARCHAR:
		return Value(TextOf(rng, member));
	case LogicalTypeId::INTEGER:
		return Value::INTEGER(rng.Int(-1, 1));
	case LogicalTypeId::DOUBLE:
		return Value::DOUBLE(rng.Int(-4, 8) / 2.0);
	case LogicalTypeId::DATE:
		return Value::DATE(date_t(20455 + rng.Int(0, 4))); // 2026-01-02
	case LogicalTypeId::TIMESTAMP_TZ:
		return Value::TIMESTAMPTZ(timestamp_tz_t(1767312000000000LL + rng.Int(0, 8) * 43200000000LL)); // 2026-01-02
	case LogicalTypeId::LIST: {
		vector<Value> values;
		for (int n = rng.Int(0, 2); n > 0; n--) {
			values.push_back(RandomValue(rng, ListType::GetChildType(type), member));
		}
		return Value::LIST(ListType::GetChildType(type), std::move(values));
	}
	default: {
		child_list_t<Value> members;
		for (auto &child : StructType::GetChildTypes(type)) {
			const auto name = duckdb_compat::Str(child.first);
			auto value = RandomValue(rng, child.second, name);
			members.emplace_back(child.first, name == "name" && child.second.id() != LogicalTypeId::LIST
			                                      ? Maybe(rng, std::move(value))
												  : std::move(value));
		}
		return Value::STRUCT(std::move(members));
	}
	}
}

using Row = vector<Value>;

const vector<Row> &Rows() {
	static const vector<Row> rows = [] {
		Rng rng;
		vector<Row> out;
		for (int number = 1; number <= 60; number++) {
			Row row {Value(std::to_string(number)), Value("DEV-" + std::to_string(number))};
			for (idx_t i = 2; i < Columns()->columns.size(); i++) {
				auto value = RandomValue(rng, Columns()->types[i], "");
				const auto &name = Columns()->columns[i].name;
				const bool never_null = value.type().id() == LogicalTypeId::LIST || name == "status" ||
				                        name == "project" || name == "sprint" || name == "components";
				row.push_back(never_null ? std::move(value) : Maybe(rng, std::move(value)));
			}
			out.push_back(std::move(row));
		}
		return out;
	}();
	return rows;
}

// ------------------------------------------------------------------ the table function

vector<Pred> &Seen() {
	static vector<Pred> seen;
	return seen;
}

struct ProbeState : public GlobalTableFunctionState {
	explicit ProbeState(vector<ColumnIndex> columns) : columns(std::move(columns)) {
	}
	const vector<ColumnIndex> columns;
	idx_t at = 0;
};

idx_t PlaceOf(const ColumnIndex &index) {
	if (!index.IsVirtualColumn()) {
		return index.GetPrimaryIndex();
	}
	const auto field = "customfield_" + std::to_string(index.GetPrimaryIndex() - VIRTUAL_COLUMN_START);
	for (idx_t i = 0; i < Columns()->columns.size(); i++) {
		if (Columns()->columns[i].field_id == field) {
			return i;
		}
	}
	return 0;
}

TableFunction Probe() {
	TableFunction function(
	    "issues", {},
	    [](ClientContext &, TableFunctionInput &input, DataChunk &output) {
		    auto &state = input.global_state->Cast<ProbeState>();
		    const auto count = state.at == 0 ? Rows().size() : 0;
		    for (idx_t row = 0; row < count; row++) {
			    for (idx_t i = 0; i < state.columns.size(); i++) {
				    output.data[i].SetValue(
				        row, Rows()[row][PlaceOf(state.columns[i])].DefaultCastAs(output.data[i].GetType()));
			    }
		    }
		    state.at += count;
		    duckdb_compat::SetChildCardinality(output, count);
	    },
	    [](ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
		   duckdb_compat::BindNames &names) -> unique_ptr<FunctionData> {
		    auto bind = make_uniq<IssueScanBind>();
		    bind->metadata = Columns();
		    types = Columns()->types;
		    for (auto &column : Columns()->columns) {
			    names.emplace_back(column.name);
		    }
		    return std::move(bind);
	    },
	    [](ClientContext &, TableFunctionInitInput &input) -> unique_ptr<GlobalTableFunctionState> {
		    return make_uniq<ProbeState>(input.column_indexes);
	    });
	function.projection_pushdown = true;
	function.pushdown_complex_filter = [](ClientContext &, LogicalGet &get, FunctionData *,
	                                      vector<unique_ptr<Expression>> &filters) {
		Seen().clear(); // DuckDB can ask twice, then with all filters again
		for (auto &filter : filters) {
			Seen().push_back(ToPred(*filter, get, *Columns()));
		}
	};
	function.get_virtual_columns = [](ClientContext &, optional_ptr<FunctionData>) {
		virtual_column_map_t out;
		out.insert({COLUMN_IDENTIFIER_ROW_ID, TableColumn(duckdb_compat::FunctionName("rowid"), LogicalType::VARCHAR)});
		out.insert({VIRTUAL_COLUMN_START + 10016,
		            TableColumn(duckdb_compat::FunctionName("customfield_10016"), LogicalType::DOUBLE)});
		return out;
	};
	return function;
}

// ------------------------------------------------------------------ a Pred as text and as SQL would read it

string Show(const Pred &p) {
	static const std::map<PredOp, string> ops {{PredOp::EQ, "="},
	                                           {PredOp::LT, "<"},
	                                           {PredOp::LE, "<="},
	                                           {PredOp::GT, ">"},
	                                           {PredOp::GE, ">="},
	                                           {PredOp::IN, "IN"},
	                                           {PredOp::NOT_IN, "NOT IN"},
	                                           {PredOp::IS_NOT_NULL, "IS NOT NULL"},
	                                           {PredOp::IS_NULL, "IS NULL"},
	                                           {PredOp::HAS_ELEMENT, "HAS"}};
	static const std::map<FieldPart, string> parts {{FieldPart::VALUE, ""},       {FieldPart::ID, ".id"},
	                                                {FieldPart::KEY, ".key"},     {FieldPart::NAME, ".name"},
	                                                {FieldPart::STATE, ".state"}, {FieldPart::CATEGORY, ".category"}};
	if (p.op == PredOp::OTHER) {
		return "OTHER";
	}
	string out;
	if (p.op == PredOp::AND || p.op == PredOp::OR) {
		for (auto &child : p.children) {
			out += (out.empty() ? "" : p.op == PredOp::AND ? " AND " : " OR ") + Show(child);
		}
		return "(" + out + ")";
	}
	out = p.field_id + parts.at(p.part) + " " + ops.at(p.op);
	for (auto &value : p.values) {
		out += " " + value;
	}
	return out;
}

int Compare(const Value &cell, const string &text, FieldKind kind) {
	const auto order = [](auto a, auto b) {
		return a < b ? -1 : a > b ? 1 : 0;
	};
	if (kind == FieldKind::NUMBER) {
		return order(cell.GetValue<double>(), std::stod(text));
	}
	if (kind == FieldKind::DATE) {
		int32_t days;
		REQUIRE(ParseDate(text, days));
		return order(cell.GetValueUnsafe<date_t>().days, days);
	}
	if (kind == FieldKind::TIMESTAMP) {
		int64_t micros;
		REQUIRE(ParseTimestamp(text, micros));
		return order(cell.GetValueUnsafe<timestamp_t>().value, micros);
	}
	return order(StringValue::Get(cell), text);
}

//! Whether the Pred keeps the row. OTHER keeps every row.
bool Keeps(const Pred &p, const Row &row) {
	const auto keeps = [&](const Pred &child) {
		return Keeps(child, row);
	};
	if (p.op == PredOp::OTHER) {
		return true;
	}
	if (p.op == PredOp::AND) {
		return std::all_of(p.children.begin(), p.children.end(), keeps);
	}
	if (p.op == PredOp::OR) {
		return std::any_of(p.children.begin(), p.children.end(), keeps);
	}
	Value cell;
	if (p.field_id == "issuekey") {
		REQUIRE(p.kind == FieldKind::ISSUE);
		cell = row[p.part == FieldPart::ID ? 0 : 1];
	} else {
		for (idx_t i = 0; i < row.size(); i++) {
			if (Columns()->columns[i].field_id == p.field_id) {
				REQUIRE(Columns()->columns[i].kind == p.kind);
				cell = row[i];
			}
		}
		static const std::map<FieldPart, string> members {{FieldPart::ID, "id"},
		                                                  {FieldPart::KEY, "key"},
		                                                  {FieldPart::NAME, "name"},
		                                                  {FieldPart::STATE, "state"},
		                                                  {FieldPart::CATEGORY, "category"}};
		if (p.part != FieldPart::VALUE && !cell.IsNull()) {
			const auto &types = StructType::GetChildTypes(cell.type());
			const auto parent = cell;
			cell = Value();
			for (idx_t i = 0; i < types.size(); i++) {
				if (duckdb_compat::Str(types[i].first) == members.at(p.part)) {
					cell = StructValue::GetChildren(parent)[i];
				}
			}
		}
	}
	if (p.op == PredOp::IS_NULL || p.op == PredOp::IS_NOT_NULL) {
		return cell.IsNull() == (p.op == PredOp::IS_NULL);
	}
	if (cell.IsNull()) {
		return false;
	}
	if (p.op == PredOp::HAS_ELEMENT) {
		auto &elements = ListValue::GetChildren(cell);
		return std::any_of(elements.begin(), elements.end(),
		                   [&](const Value &element) { return StringValue::Get(element) == p.values.at(0); });
	}
	if (p.op == PredOp::IN || p.op == PredOp::NOT_IN) {
		const bool found = std::any_of(p.values.begin(), p.values.end(),
		                               [&](const string &value) { return Compare(cell, value, p.kind) == 0; });
		return found == (p.op == PredOp::IN);
	}
	const auto order = Compare(cell, p.values.at(0), p.kind);
	return p.op == PredOp::EQ   ? order == 0
	       : p.op == PredOp::LT ? order < 0
	       : p.op == PredOp::LE ? order <= 0
	       : p.op == PredOp::GT ? order > 0
	                            : order >= 0;
}

struct Db {
	DuckDB db;
	Connection con;
	Db() : db(nullptr), con(db) {
		ExtensionLoader loader(*db.instance, "jira");
		loader.RegisterFunction(Probe());
		RegisterOptimizer(loader);
	}
	void Do(const string &sql) {
		const auto result = con.Query(sql);
		INFO(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
	}
	string ErrorOf(const string &sql) {
		const auto result = con.Query(sql);
		return result->HasError() ? result->GetError() : "no error";
	}
	//! The filters as they reach the scan, each part of an AND on its own as in the scan, sorted: how DuckDB cuts and
	//! orders them differs between 1.5 and 2.0.
	string Of(const string &where) {
		Seen().clear();
		Do("SELECT id FROM issues() WHERE " + where);
		return Shown();
	}
	//! Runs the filter and checks that its Preds keep every row that SQL keeps; how many rows, or -1 if DuckDB refuses
	//! it.
	int KeepsAll(const string &where) {
		Seen().clear();
		const auto result = con.Query("SELECT id FROM issues() WHERE " + where);
		INFO(where << "\nseed " << FuzzSeed());
		if (result->HasError()) {
			// 1.5 cannot compare DATE '-infinity' with a time
			if (StringUtil::Contains(result->GetError(), "infinite")) {
				return -1;
			}
			FAIL(result->GetError());
		}
		const auto preds = Seen();
		int kept = 0;
		for (auto &found : *result) {
			auto &row = Rows()[std::stoul(found.template GetValue<string>(0)) - 1];
			kept++;
			for (auto &pred : preds) {
				INFO(Show(pred) << "\nrow " << found.template GetValue<string>(0));
				REQUIRE(Keeps(pred, row));
			}
		}
		return kept;
	}
	string Shown() {
		std::set<string> shown;
		std::function<void(const Pred &)> add = [&](const Pred &pred) {
			if (pred.op != PredOp::AND) {
				shown.insert(Show(pred));
			}
			for (auto &child : pred.op == PredOp::AND ? pred.children : std::vector<Pred>()) {
				add(child);
			}
		};
		for (auto &pred : Seen()) {
			add(pred);
		}
		return StringUtil::Join(vector<string>(shown.begin(), shown.end()), "; ");
	}
};

} // namespace

TEST_CASE("comparisons with a text", "[pushdown]") {
	Db db;
	CHECK(db.Of("priority.name = 'High'") == "priority.name = High");
	CHECK(db.Of("'High' = priority.name") == "priority.name = High");
	CHECK(db.Of("priority.name <> 'High'") == "priority.name NOT IN High");
	CHECK(db.Of("NOT (priority.name = 'High')") == "priority.name NOT IN High");
	CHECK(db.Of("NOT (priority.name <> 'High')") == "priority.name = High");
	CHECK(db.Of("priority.name IN ('High', 'Low')") == "priority.name IN High Low");
	CHECK(db.Of("priority.name = 'High' OR priority.name = 'Low'") == "priority.name IN High Low");
	CHECK(db.Of("priority.name = 'High' OR priority.name IN ('Low', 'x') OR 'y' = priority.name") ==
	      "priority.name IN High Low x y");
	CHECK(db.Of("priority.name = 'High' OR priority.id = '3'") == "(priority.name = High OR priority.id = 3)");
	CHECK(db.Of("priority.name = 'High' OR priority.name > 'Low'") == "(priority.name = High OR priority.name > Low)");
	CHECK(db.Of("priority.name NOT IN ('High', 'Low')") == "priority.name NOT IN High Low");
	CHECK(db.Of("NOT (priority.name IN ('High', 'Low'))") == "priority.name NOT IN High Low");
	CHECK(db.Of("priority.name IN ('High', 'Low', NULL)") == "priority.name IN High Low");
	CHECK(db.Of("priority.name LIKE 'High'") == "priority.name = High");
	CHECK(db.Of("priority.name = 'Hi' || 'gh'") == "priority.name = High");
	CHECK(db.Of("priority.name = 'it''s 😀'") == "priority.name = it's 😀");
	CHECK(db.Of("summary = 'x'") == "summary = x");
	CHECK(db.Of("priority.name > 'High'") == "priority.name > High");
	CHECK(db.Of("'High' >= priority.name") == "priority.name <= High");
}

TEST_CASE("each member of each struct", "[pushdown]") {
	Db db;
	CHECK(db.Of("status.id = '3'") == "status.id = 3");
	CHECK(db.Of("status.category = 'done'") == "status.category = done");
	CHECK(db.Of("status.Category <> 'done'") == "status.category NOT IN done");
	CHECK(db.Of("status['category'] = 'done'") == "status.category = done");
	CHECK(db.Of("struct_extract(status, 'category') = 'done'") == "status.category = done");
	CHECK(db.Of("issue_type.name = 'Bug'") == "issuetype.name = Bug");
	CHECK(db.Of("issue_type.level = 1") == "OTHER");
	CHECK(db.Of("project.key = 'DEV'") == "project.key = DEV");
	CHECK(db.Of("project.name = 'DEV'") == "project.name = DEV");
	CHECK(db.Of("parent.key = 'DEV-1'") == "parent.key = DEV-1");
	CHECK(db.Of("parent.id = '1'") == "parent.id = 1");
	CHECK(db.Of("assignee.id = '712020:a'") == "assignee.id = 712020:a");
	CHECK(db.Of("severity.name = 'High'") == "customfield_10035.name = High");
	CHECK(db.Of("priority = {'id': '1', 'name': 'High'}") == "OTHER");
}

TEST_CASE("the issue itself", "[pushdown]") {
	Db db;
	CHECK(db.Of("key = 'DEV-1'") == "issuekey.key = DEV-1");
	CHECK(db.Of("id = '1'") == "issuekey.id = 1");
	CHECK(db.Of("key IN ('DEV-1', 'DEV-2')") == "issuekey.key IN DEV-1 DEV-2");
	CHECK(db.Of("rowid = '1'") == "OTHER");
}

TEST_CASE("ids as numbers", "[pushdown]") {
	Db db;
	CHECK(db.Of("id = 42") == "issuekey.id = 42");
	CHECK(db.Of("42 = id") == "issuekey.id = 42");
	CHECK(db.Of("id IN (1, 2)") == "issuekey.id IN 1 2");
	CHECK(db.Of("id::BIGINT = 42") == "issuekey.id = 42");
	CHECK(db.Of("TRY_CAST(id AS UINTEGER) = 42") == "issuekey.id = 42");
	CHECK(db.Of("priority.id = 3") == "priority.id = 3");
	CHECK(db.Of("project.id IN (3, 4)") == "project.id IN 3 4");
	// not the same as the text, or not certain
	CHECK(db.Of("CAST(id AS DOUBLE) = 42") == "OTHER");
	CHECK(db.Of("CAST(id AS DECIMAL(18,3)) = 42") == "OTHER");
	CHECK(db.Of("id::INTEGER > 42") == "OTHER");
	CHECK(db.Of("id::INTEGER BETWEEN 1 AND 5") == "OTHER");
	CHECK(db.Of("TRY_CAST(assignee.id AS INTEGER) = 1") == "OTHER");
	CHECK(db.Of("TRY_CAST(priority.name AS INTEGER) = 3") == "OTHER");
	CHECK(db.Of("TRY_CAST(key AS INTEGER) = 3") == "OTHER");
	CHECK(db.Of("CAST(id AS INTEGER) + 1 = 3") == "issuekey.id = 2"); // DuckDB moves the constant
	CHECK(db.Of("CAST(id AS INTEGER) % 2 = 1") == "OTHER");
}

TEST_CASE("elements of lists", "[pushdown]") {
	Db db;
	CHECK(db.Of("'leak' IN labels") == "labels HAS leak");
	CHECK(db.Of("list_contains(labels, 'leak')") == "labels HAS leak");
	CHECK(db.Of("contains(labels, 'leak')") == "labels HAS leak");
	CHECK(db.Of("array_has(labels, 'leak')") == "labels HAS leak");
	CHECK(db.Of("'High' IN components.name") == "components.name HAS High");
	CHECK(db.Of("'active' IN sprint.state") == "customfield_10020.state HAS active");
	CHECK(db.Of("'12' IN sprint.id") == "customfield_10020.id HAS 12");
	CHECK(db.Of("'leak' IN labels OR 'Leak' IN labels") == "(labels HAS leak OR labels HAS Leak)");
	CHECK(db.Of("NOT ('leak' IN labels)") == "OTHER");
	CHECK(db.Of("contains(summary, 'leak')") == "OTHER"); // a part of a text, not an element
	CHECK(db.Of("summary LIKE '%leak%'") == "OTHER");
	CHECK(db.Of("len(labels) = 0") == "OTHER");
	CHECK(db.Of("labels[1] = 'leak'") == "OTHER");
	CHECK(db.Of("labels = '[leak]'::VARCHAR[]") == "OTHER");
	CHECK(db.Of("summary IN labels") == "OTHER");
}

TEST_CASE("a column in a list from a variable", "[pushdown]") {
	Db db; // 1.5 plans x IN getvariable('v') as contains(<list>, x), 2.0 as x IN (...)
	db.Do("SET VARIABLE ids = '[1, NULL, 2]'::VARCHAR[]");
	db.Do("SET VARIABLE numbers = '[1, 2]'::INTEGER[]");
	db.Do("SET VARIABLE names = '[High, Low]'::VARCHAR[]");
	db.Do("SET VARIABLE none = '[]'::VARCHAR[]");
	db.Do("SET VARIABLE nulls = '[NULL]'::VARCHAR[]");
	db.Do("SET VARIABLE lists = '[[leak], [Leak, 3]]'::VARCHAR[][]");
	CHECK(db.Of("id IN getvariable('ids')") == "issuekey.id IN 1 2");
	CHECK(db.Of("contains(getvariable('ids'), id)") == "issuekey.id IN 1 2");
	CHECK(db.Of("list_contains('[1, 2]'::VARCHAR[], id)") == "issuekey.id IN 1 2");
	CHECK(db.Of("id IN getvariable('ids') OR id = '7'") == "issuekey.id IN 1 2 7");
	CHECK(db.Of("contains(getvariable('numbers'), id::INTEGER)") == "issuekey.id IN 1 2");
	CHECK(db.Of("contains(getvariable('numbers'), id::DOUBLE)") == "OTHER");
	CHECK(db.Of("priority.name IN getvariable('names')") == "priority.name IN High Low");
	CHECK(db.Of("contains('[2026-01-05, 2026-01-07]'::DATE[], due_date)") == "duedate IN 2026-01-05 2026-01-07");
	CHECK(db.Of("NOT contains(getvariable('names'), priority.name)") == "priority.name NOT IN High Low");
	for (string list : {"ids", "names", "none", "nulls"}) {
		for (string column : {"id", "priority.name", "summary"}) {
			const auto contains = "contains(getvariable('" + list + "'), " + column + ")";
			db.KeepsAll(contains);
			db.KeepsAll("NOT " + contains);
			db.KeepsAll("NOT (" + contains + " OR severity.name = 'High')");
			db.KeepsAll(column + " NOT IN getvariable('" + list + "')");
		}
	}
	CHECK(db.KeepsAll("NOT contains(getvariable('none'), id)") == 60);
	CHECK(db.KeepsAll("contains(getvariable('lists'), labels)") > 0);
	CHECK(db.KeepsAll("contains('[NULL]'::VARCHAR[][], labels)") == 0);
	db.KeepsAll("contains(NULL::VARCHAR[], id)");
	db.KeepsAll("contains('[high]'::VARCHAR[], priority.name COLLATE NOCASE)");
	db.Do("SET default_collation = 'NOCASE'");
	db.KeepsAll("contains('[high]'::VARCHAR[], priority.name)");
	db.KeepsAll("priority.name IN getvariable('names')");
	db.KeepsAll("NOT contains('[high]'::VARCHAR[], priority.name)");
}

TEST_CASE("times, dates and numbers", "[pushdown]") {
	Db db;
	const string noon = "TIMESTAMPTZ '2026-01-05 12:00:00+00'";
	CHECK(db.Of("created >= " + noon) == "created >= 2026-01-05T12:00:00.000000+0000");
	CHECK(db.Of(noon + " > created") == "created < 2026-01-05T12:00:00.000000+0000");
	CHECK(db.Of("created = TIMESTAMPTZ '1969-12-31 23:59:59.999999+00'") ==
	      "created = 1969-12-31T23:59:59.999999+0000");
	CHECK(db.Of("created <= TIMESTAMPTZ 'infinity'") == "OTHER");
	CHECK(db.Of("created < TIMESTAMPTZ '12026-01-05 12:00:00+00'") == "OTHER");
	CHECK(db.Of("NOT (created >= " + noon + ")") == "created < 2026-01-05T12:00:00.000000+0000");
	CHECK(db.Of("due_date = DATE '2026-01-05'") == "duedate = 2026-01-05");
	CHECK(db.Of("due_date IN (DATE '2026-01-05', DATE '2026-01-07')") == "duedate IN 2026-01-05 2026-01-07");
	CHECK(db.Of("due_date > DATE '-infinity'") == "OTHER");
	CHECK(db.Of("due_date BETWEEN DATE '2026-01-05' AND DATE '2026-01-07'") ==
	      "duedate <= 2026-01-07; duedate >= 2026-01-05");
	CHECK(db.Of("due_date >= DATE '2026-01-05' AND due_date < DATE '2026-01-07'") ==
	      "duedate < 2026-01-07; duedate >= 2026-01-05");
	CHECK(db.Of("story_points > 2") == "customfield_10016 > 2.0");
	CHECK(db.Of("customfield_10016 > 2.5") == "customfield_10016 > 2.5");
	CHECK(db.Of("story_points IN (1, 2.5)") == "customfield_10016 IN 1.0 2.5");
	CHECK(db.Of("story_points < 'inf'::DOUBLE") == "OTHER");
	CHECK(db.Of("story_points + 1 > 2") == "OTHER");
}

TEST_CASE("NULL tests", "[pushdown]") {
	Db db;
	CHECK(db.Of("resolution IS NULL") == "resolution IS NULL");
	CHECK(db.Of("resolution IS NOT NULL") == "resolution IS NOT NULL");
	CHECK(db.Of("NOT (resolution IS NULL)") == "resolution IS NOT NULL");
	CHECK(db.Of("resolution.name IS NOT NULL") == "resolution.name IS NOT NULL");
	CHECK(db.Of("assignee IS NOT DISTINCT FROM NULL").find("OR") == string::npos);
	CHECK(db.Of("priority.name IS DISTINCT FROM 'High'") == "OTHER");
}

TEST_CASE("AND, OR and NOT", "[pushdown]") {
	Db db;
	CHECK(db.Of("priority.name = 'High' AND severity.name = 'Low'") ==
	      "customfield_10035.name = Low; priority.name = High");
	CHECK(db.Of("priority.name = 'High' OR severity.name = 'Low'") ==
	      "(priority.name = High OR customfield_10035.name = Low)");
	CHECK(db.Of("priority.name = 'High' OR length(summary) > 3") == "(priority.name = High OR OTHER)");
	CHECK(db.Of("NOT (priority.name = 'High' OR severity.name = 'Low')") ==
	      "customfield_10035.name NOT IN Low; priority.name NOT IN High");
	CHECK(db.Of("NOT (priority.name = 'High' AND length(summary) > 3)").find("priority.name NOT IN High OR") !=
	      string::npos);
}

TEST_CASE("collations", "[pushdown]") {
	Db db;
	CHECK(db.Of("priority.name = 'high' COLLATE NOCASE") == "OTHER");
	CHECK(db.Of("priority.name COLLATE NOCASE = 'high'") == "OTHER");
	CHECK(db.Of("priority.name COLLATE NOCASE IN ('high', 'low')") == "OTHER");
	CHECK(db.Of("(priority.name COLLATE NOCASE) BETWEEN 'high' AND 'low'").find("priority") == string::npos);
	db.KeepsAll("'LEAK' COLLATE NOCASE IN labels"); // what it means differs between 1.5 and 2.0
	db.KeepsAll("'leak' COLLATE NOCASE IN labels");
	db.Do("SET default_collation = 'NOCASE'");
	CHECK(db.Of("priority.name = 'high'") == "OTHER");
	CHECK(db.Of("priority.name IN ('high', 'low')") == "OTHER");
	CHECK(db.Of("key = 'dev-1'") == "OTHER");
}

TEST_CASE("prepared statements and joins", "[pushdown]") {
	Db db;
	db.Do("PREPARE p AS SELECT id FROM issues() WHERE priority.name = $1 AND created >= $2");
	db.Do("EXECUTE p('High', TIMESTAMPTZ '2026-01-05 12:00:00+00')");
	CHECK(db.Shown() == "created >= 2026-01-05T12:00:00.000000+0000; priority.name = High");
	db.Do("EXECUTE p('Low', TIMESTAMPTZ '2026-01-06 12:00:00+00')");
	CHECK(db.Shown() == "created >= 2026-01-06T12:00:00.000000+0000; priority.name = Low");
	db.Do("CREATE TABLE names AS SELECT 'x' AS name, 'y' AS other");
	db.Do("SELECT * FROM names LEFT JOIN issues() i ON i.priority.name = names.name WHERE i.priority.name IS NULL");
	CHECK(db.Shown() == "");
	db.Do("SELECT * FROM names LEFT JOIN issues() i ON i.id = names.name AND i.severity.name = 'High'");
	CHECK(db.Shown() == "customfield_10035.name = High");
	db.Do("SELECT * FROM names, issues() i WHERE i.priority.name IN (names.name, 'High')");
	CHECK(db.Shown().find("priority.name") == string::npos);
}

TEST_CASE("NULL tests on lists", "[pushdown]") {
	Db db;
	const auto error = [&](const string &where) {
		return db.ErrorOf("SELECT id FROM issues() WHERE " + where);
	};
	CHECK(error("labels IS NULL") == "Binder Error: issues.labels is never NULL; write len(labels) = 0");
	CHECK(error("labels IS NOT NULL") == "Binder Error: issues.labels is never NULL; write len(labels) > 0");
	CHECK(error("components IS NULL") == "Binder Error: issues.components is never NULL; write len(components.id) = 0");
	CHECK(error("components IS NOT NULL") ==
	      "Binder Error: issues.components is never NULL; write len(components.id) > 0");
	CHECK(error("components.name IS NULL") ==
	      "Binder Error: issues.components.name is never NULL; write len(components.name) = 0");
	CHECK(error("priority.name = 'High' AND (id = '1' OR labels IS NULL)") ==
	      "Binder Error: issues.labels is never NULL; write len(labels) = 0");
	CHECK(error("NOT (labels IS NULL)") == "Binder Error: issues.labels is never NULL; write len(labels) = 0");
	CHECK(db.ErrorOf("EXPLAIN SELECT id FROM issues() WHERE labels IS NULL") ==
	      "Binder Error: issues.labels is never NULL; write len(labels) = 0");
	CHECK(db.ErrorOf("SELECT 1 WHERE EXISTS (SELECT id FROM issues() WHERE labels IS NULL)") ==
	      "Binder Error: issues.labels is never NULL; write len(labels) = 0");
	CHECK(error("priority IS NULL") == "no error");
	CHECK(error("labels[1] IS NULL") == "no error");
	CHECK(db.ErrorOf("SELECT labels IS NULL FROM issues()") == "no error");
	CHECK(db.ErrorOf("SELECT count(*) FILTER (labels IS NOT NULL) FROM issues()") == "no error");
	db.Do("CREATE TABLE names AS SELECT 'x' AS name, '[y]'::VARCHAR[] AS labels");
	CHECK(db.ErrorOf("SELECT * FROM names WHERE labels IS NULL") == "no error");
	for (string test : {"i.labels IS NULL", "i.labels IS NOT NULL", "i.components IS NOT NULL"}) {
		INFO(test);
		CHECK(db.ErrorOf("SELECT * FROM names LEFT JOIN issues() i ON i.id = names.name WHERE " + test) == "no error");
	}
}

// ------------------------------------------------------------------ random filters

namespace {

string RandomFilter(Rng &rng, int depth) {
	static const std::vector<string> texts {
	    "priority.name",   "priority.id", "status.category", "status.name",   "status.id", "project.key", "parent.key",
	    "parent.id",       "assignee.id", "assignee.name",   "severity.name", "summary",   "id",          "key",
	    "issue_type.name", "rowid"};
	static const std::vector<string> words {"'High'", "'high'", "'3'",  "'1'",   "'done'", "'new'",  "'DEV-1'",
	                                        "'leak'", "''",     "NULL", "'low'", "'Low'",  "'10001'"};
	static const std::vector<string> lists {"labels", "components.name", "components.id", "sprint.state", "sprint.id"};
	static const std::vector<string> compare {
	    "=", "<>", "<", "<=", ">", ">=", "IS DISTINCT FROM", "IS NOT DISTINCT FROM"};
	static const std::vector<string> scalars {"created", "due_date", "story_points", "customfield_10016"};
	static const std::vector<string> structs {"resolution",   "priority",        "assignee",  "created",
	                                          "story_points", "resolution.name", "parent.id", "summary"};
	static const std::vector<string> collations {"", "", "", " COLLATE NOCASE", " COLLATE NOACCENT"};
	static const std::vector<string> times {"TIMESTAMPTZ '2026-01-03 12:00:00+00'",
	                                        "TIMESTAMPTZ '2026-01-03 11:59:59.9999+00'", "NULL",
	                                        "TIMESTAMPTZ '2026-01-04 00:00:00+00'", "TIMESTAMPTZ 'infinity'"};
	static const std::vector<string> dates {"DATE '2026-01-03'", "DATE '2026-01-04'",
	                                        "DATE '-infinity'",  "TIMESTAMP '2026-01-03 12:00:00'",
	                                        "'2026-01-05'",      "NULL"};
	static const std::vector<string> numbers {"1", "2.5", "0", "-1.5", "'nan'::DOUBLE", "1::HUGEINT", "NULL"};
	const auto collated_word = [&] {
		const auto word = rng.Pick(words);
		return word == "NULL" ? word : word + rng.Pick(collations);
	};
	const auto pick_scalar = [&](const string &column) {
		return rng.Pick(column == "created" ? times : column == "due_date" ? dates : numbers);
	};
	if (depth > 0 && rng.Int(0, 2) > 0) {
		const auto a = RandomFilter(rng, depth - 1);
		if (rng.Int(0, 3) == 0) {
			return "NOT (" + a + ")";
		}
		return "((" + a + ")" + (rng.Int(0, 1) ? " AND " : " OR ") + "(" + RandomFilter(rng, depth - 1) + "))";
	}
	switch (rng.Int(0, 9)) {
	case 0:
	case 1:
		return rng.Pick(texts) + " " + rng.Pick(compare) + " " + collated_word();
	case 2:
		return rng.Pick(texts) + rng.Pick(collations) + (rng.Int(0, 1) ? " IN (" : " NOT IN (") + rng.Pick(words) +
		       ", " + rng.Pick(words) + ", " + rng.Pick(words) + ")";
	case 3:
		return collated_word() + (rng.Int(0, 1) ? " IN " : " NOT IN ") + rng.Pick(lists);
	case 4: {
		const auto column = rng.Pick(scalars);
		return column + " " + rng.Pick(compare) + " " + pick_scalar(column);
	}
	case 5: {
		const auto column = rng.Pick(scalars);
		return column + (rng.Int(0, 1) ? " BETWEEN " : " NOT BETWEEN ") + pick_scalar(column) + " AND " +
		       pick_scalar(column);
	}
	case 6:
		return rng.Pick(structs) + (rng.Int(0, 1) ? " IS NULL" : " IS NOT NULL");
	case 7:
		return "TRY_CAST(" + rng.Pick(std::vector<string> {"id", "priority.id", "status.id", "priority.name"}) +
		       " AS " + rng.Pick(std::vector<string> {"INTEGER", "TINYINT", "DOUBLE", "HUGEINT"}) + ") " +
		       rng.Pick(compare) + " " + rng.Pick(std::vector<string> {"3", "1", "2.0", "-1", "NULL"});
	case 8:
		return "contains('" + rng.Pick(std::vector<string> {"[]", "[NULL]", "[High, low]", "[3, NULL, 1]", "[done]"}) +
		       "'::VARCHAR[], " + rng.Pick(texts) + rng.Pick(collations) + ")";
	default:
		return rng.Pick(texts) + " LIKE " + rng.Pick(std::vector<string> {"'High'", "'3'", "'H%'", "'%o%'"});
	}
}

} // namespace

TEST_CASE("no Pred is stricter than its SQL", "[pushdown][property]") {
	Db db;
	Rng rng;
	int read = 0, understood = 0, kept = 0;
	const auto rounds = FuzzRounds(6000);
	for (int round = 0; round < rounds; round++) {
		if (round == rounds * 9 / 10) {
			db.Do("SET default_collation = 'NOCASE'");
		}
		const auto rows = db.KeepsAll(RandomFilter(rng, 3));
		if (rows < 0) {
			continue;
		}
		read++;
		kept += rows;
		const auto &preds = Seen();
		understood += std::any_of(preds.begin(), preds.end(), [](const Pred &p) { return p.op != PredOp::OTHER; });
	}
	CHECK(read * 10 > rounds * 9);
	CHECK(understood * 2 > read);
	CHECK(kept > read);
}
