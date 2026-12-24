// The WHERE clause as Preds. A Pred may be true for more rows than its SQL, and false for more rows (SQL's NULL counts
// as either), so that it can be negated too. Whatever is not certain to keep to this is OTHER.
#include "jira_pushdown.hpp"

#include "jira_expression.hpp"
#include "jira_issue_scan.hpp"
#include "jira_time.hpp"

#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"

#include <cmath>

namespace duckdb {
namespace jira {

namespace {

//! customfield_10035 for a virtual column; empty for the row id and others.
string FieldOfVirtual(column_t id) {
	const auto number = id - VIRTUAL_COLUMN_START;
	return number < VIRTUAL_COLUMN_START / 2 ? "customfield_" + std::to_string(number) : string();
}

// ------------------------------------------------------------------ the column of a filter

//! A column of issues, or a member of its struct.
struct Target {
	const FieldColumn *column = nullptr; //!< null: something else
	FieldPart part = FieldPart::VALUE;
	bool is_number = false; //!< an id cast to an integer
};

const FieldColumn *ReferencedColumn(const Expression &e, const LogicalGet &get, const Metadata &metadata) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return nullptr;
	}
	const auto &binding = shape::Binding(e.Cast<BoundColumnRefExpression>(), 0);
	const auto place = shape::Number(binding.column_index);
	auto &ids = get.GetColumnIds();
	if (!(binding.table_index == get.table_index) || place >= ids.size() || ids[place].HasChildren()) {
		return nullptr;
	}
	return ColumnOf(metadata, ids[place]);
}

const Value *ConstantOf(const Expression &e) {
	return e.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT
	           ? &duckdb_compat::ConstantValue(e.Cast<BoundConstantExpression>())
			   : nullptr;
}

//! The struct and the name of the member that is taken from it: status.category, status['category']. Null if it is
//! something else.
const Expression *StructOf(const Expression &e, string &member) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return nullptr;
	}
	auto &f = e.Cast<BoundFunctionExpression>();
	const auto name = shape::Name(f, 0);
	if (name != "struct_extract" && name != "struct_extract_at" && name != "array_extract") {
		return nullptr;
	}
	auto &children = shape::Children(f, 0);
	const auto which = children.size() == 2 ? ConstantOf(*children[1]) : nullptr;
	if (!which || which->IsNull()) {
		return nullptr;
	}
	const auto type = duckdb_compat::ReturnType(*children[0]);
	if (type.id() != LogicalTypeId::STRUCT) {
		return nullptr; // array_extract of a list
	}
	if (which->type().id() == LogicalTypeId::VARCHAR) {
		member = StringUtil::Lower(StringValue::Get(*which));
	} else if (which->type().IsIntegral()) {
		const auto place = which->GetValue<int64_t>(); // from 1
		auto &members = StructType::GetChildTypes(type);
		if (place < 1 || static_cast<idx_t>(place) > members.size()) {
			return nullptr;
		}
		member = duckdb_compat::Str(members[static_cast<idx_t>(place) - 1].first);
	}
	return children[0].get();
}

bool PartOf(const string &member, FieldPart &part) {
	static const vector<std::pair<string, FieldPart>> parts {{"id", FieldPart::ID},
	                                                         {"key", FieldPart::KEY},
	                                                         {"name", FieldPart::NAME},
	                                                         {"category", FieldPart::CATEGORY},
	                                                         {"state", FieldPart::STATE}};
	for (auto &known : parts) {
		if (known.first == member) {
			part = known.second;
			return true;
		}
	}
	return false;
}

bool IsIssueColumn(const FieldColumn &column) {
	return column.name == "id" || column.name == "key"; // no field gets these names
}

Target TargetOf(const Expression &e, const LogicalGet &get, const Metadata &metadata) {
	Target target;
	string member;
	if (const auto from = StructOf(e, member)) {
		const auto column = ReferencedColumn(*from, get, metadata);
		if (column && PartOf(member, target.part)) {
			target.column = column;
		}
		return target;
	}
	target.column = ReferencedColumn(e, get, metadata);
	if (target.column && IsIssueColumn(*target.column)) {
		target.part = target.column->name == "id" ? FieldPart::ID : FieldPart::KEY;
	}
	return target;
}

//! Also `id = 10042`, which DuckDB plans as CAST(id AS INTEGER) = 10042: Jira's ids have no leading zeros, so an equal
//! number is an equal text. A user's id is a text.
Target ComparedTarget(const Expression &e, const LogicalGet &get, const Metadata &metadata) {
	const auto inner = shape::CastOf<BoundCastExpression>(e, 0);
	if (!inner) {
		return TargetOf(e, get, metadata);
	}
	auto target = TargetOf(*inner, get, metadata);
	target.is_number = true;
	const bool is_id = target.part == FieldPart::ID && duckdb_compat::ReturnType(e).IsIntegral() &&
	                   duckdb_compat::ReturnType(*inner).id() == LogicalTypeId::VARCHAR;
	return is_id && target.column && target.column->kind != FieldKind::USER ? target : Target();
}

Pred PredOn(const Target &target, PredOp op) {
	Pred p;
	p.op = op;
	p.part = target.part;
	const bool issue = IsIssueColumn(*target.column);
	p.field_id = issue ? "issuekey" : target.column->field_id;
	p.kind = issue ? FieldKind::ISSUE : target.column->kind;
	return p;
}

// ------------------------------------------------------------------ constants

//! All microseconds: a time that is cut off could move a bound. False outside the years 1 to 9999, so for infinity too.
bool WriteTime(timestamp_t time, string &out) {
	const int64_t second = 1000000, day = 86400 * second;
	const auto days = FloorDiv(time.value, day);
	const auto micros = time.value - days * day;
	std::string date;
	if (!FormatDate(days, date)) {
		return false;
	}
	const auto seconds = micros / second;
	out = date + StringUtil::Format("T%02d:%02d:%02d.%06d+0000", seconds / 3600, seconds / 60 % 60, seconds % 60,
	                                micros % second);
	return true;
}

//! A constant of the type that the column has. DuckDB casts constants to it; where it casts the column instead, the two
//! compare in another way than Jira.
bool Literal(const Value &value, const Target &target, string &out) {
	const auto type = value.type().id();
	if (target.is_number) {
		out = value.ToString();
		return value.type().IsIntegral();
	}
	switch (target.part == FieldPart::VALUE ? target.column->kind : FieldKind::TEXT) {
	case FieldKind::TIMESTAMP:
		return type == LogicalTypeId::TIMESTAMP_TZ && WriteTime(value.GetValueUnsafe<timestamp_t>(), out);
	case FieldKind::DATE:
		return type == LogicalTypeId::DATE && FormatDate(value.GetValueUnsafe<date_t>().days, out);
	case FieldKind::NUMBER:
		out = value.ToString();
		return type == LogicalTypeId::DOUBLE && std::isfinite(value.GetValueUnsafe<double>());
	default:
		if (type != LogicalTypeId::VARCHAR || !StringType::GetCollation(value.type()).empty()) {
			return false;
		}
		out = StringValue::Get(value);
		return true;
	}
}

// ------------------------------------------------------------------ filters

bool ComparisonOf(ExpressionType type, PredOp &op) {
	switch (type) {
	case ExpressionType::COMPARE_EQUAL:
		op = PredOp::EQ;
		return true;
	case ExpressionType::COMPARE_NOTEQUAL:
		op = PredOp::NOT_IN;
		return true;
	case ExpressionType::COMPARE_LESSTHAN:
		op = PredOp::LT;
		return true;
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		op = PredOp::LE;
		return true;
	case ExpressionType::COMPARE_GREATERTHAN:
		op = PredOp::GT;
		return true;
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		op = PredOp::GE;
		return true;
	default:
		return false;
	}
}

//! The same comparison with its sides exchanged.
PredOp Mirrored(PredOp op) {
	switch (op) {
	case PredOp::LT:
		return PredOp::GT;
	case PredOp::LE:
		return PredOp::GE;
	case PredOp::GT:
		return PredOp::LT;
	case PredOp::GE:
		return PredOp::LE;
	default:
		return op;
	}
}

Pred Negated(Pred p) {
	switch (p.op) {
	case PredOp::EQ:
	case PredOp::IN:
		if (p.values.empty()) {
			return Pred(); // NOT contains([], x) is true, for a NULL too
		}
		p.op = PredOp::NOT_IN;
		return p;
	case PredOp::NOT_IN:
		p.op = p.values.size() == 1 ? PredOp::EQ : PredOp::IN;
		return p;
	case PredOp::LT:
		p.op = PredOp::GE;
		return p;
	case PredOp::LE:
		p.op = PredOp::GT;
		return p;
	case PredOp::GT:
		p.op = PredOp::LE;
		return p;
	case PredOp::GE:
		p.op = PredOp::LT;
		return p;
	case PredOp::IS_NULL:
		p.op = PredOp::IS_NOT_NULL;
		return p;
	case PredOp::IS_NOT_NULL:
		p.op = PredOp::IS_NULL;
		return p;
	case PredOp::AND:
	case PredOp::OR:
		p.op = p.op == PredOp::AND ? PredOp::OR : PredOp::AND;
		for (auto &child : p.children) {
			child = Negated(std::move(child));
		}
		return p;
	default:
		return Pred(); // no Pred says that a list lacks a value
	}
}

bool IsEquality(const Pred &p) {
	return p.op == PredOp::EQ || p.op == PredOp::IN;
}

//! key = 'SUP-7' OR key = 'SUP-8' as key IN ('SUP-7', 'SUP-8'), so that these two issues are read and not all.
Pred OneList(Pred either) {
	Pred list;
	for (auto &p : either.children) {
		if (list.op == PredOp::OTHER && IsEquality(p)) {
			list = p;
			list.op = PredOp::IN;
		} else if (IsEquality(p) && p.field_id == list.field_id && p.part == list.part) {
			list.values.insert(list.values.end(), p.values.begin(), p.values.end());
		} else {
			return either;
		}
	}
	return list;
}

struct Reader {
	const LogicalGet &get;
	const Metadata &metadata;

	Pred Compare(const Expression &side, PredOp op, const Expression &constant) const {
		const auto target = ComparedTarget(side, get, metadata);
		const auto value = ConstantOf(constant);
		string literal;
		const bool equality = op == PredOp::EQ || op == PredOp::NOT_IN;
		if (!target.column || !value || value->IsNull() || (target.is_number && !equality) ||
		    !Literal(*value, target, literal)) {
			return Pred();
		}
		auto p = PredOn(target, op);
		p.values = {literal};
		return p;
	}

	Pred Comparison(const Expression &e, PredOp op) const {
		const auto sides = shape::SidesOf<BoundComparisonExpression>(e, 0);
		if (!sides.first) {
			return Pred();
		}
		return ConstantOf(*sides.first) ? Compare(*sides.second, Mirrored(op), *sides.first)
		                                : Compare(*sides.first, op, *sides.second);
	}

	Pred Between(const Expression &e) const {
		const auto between = shape::BetweenOf<BoundBetweenExpression>(e, 0);
		if (!between.input) {
			return Pred();
		}
		Pred both;
		both.op = PredOp::AND;
		both.children = {Compare(*between.input, between.with_lower ? PredOp::GE : PredOp::GT, *between.lower),
		                 Compare(*between.input, between.with_upper ? PredOp::LE : PredOp::LT, *between.upper)};
		return both;
	}

	//! contains(['1', '2'], id), as DuckDB 1.5 plans id IN getvariable('ids'). Without a value no row
	//! matches; Negated knows that.
	Pred InList(const Expression &side, const Value &list) const {
		const auto target = list.IsNull() ? Target() : ComparedTarget(side, get, metadata);
		if (!target.column) {
			return Pred();
		}
		auto p = PredOn(target, PredOp::IN);
		for (auto &value : ListValue::GetChildren(list)) {
			string literal;
			if (value.IsNull()) {
				continue; // equals nothing
			}
			if (!Literal(value, target, literal)) {
				return Pred();
			}
			p.values.push_back(literal);
		}
		return p;
	}

	Pred In(const vector<unique_ptr<Expression>> &children, PredOp op) const {
		const auto target = children.empty() ? Target() : ComparedTarget(*children[0], get, metadata);
		if (!target.column) {
			return Pred();
		}
		auto p = PredOn(target, op);
		for (idx_t i = 1; i < children.size(); i++) {
			const auto value = ConstantOf(*children[i]);
			string literal;
			if (value && value->IsNull()) {
				continue; // equals nothing
			}
			if (!value || !Literal(*value, target, literal)) {
				return Pred();
			}
			p.values.push_back(literal);
		}
		return p;
	}

	Pred NullTest(const Expression &e, PredOp op) const {
		const auto target = TargetOf(e, get, metadata);
		return target.column ? PredOn(target, op) : Pred();
	}

	//! 'leak' IN labels, or a column in a constant list
	Pred Contains(const Expression &e) const {
		auto &f = e.Cast<BoundFunctionExpression>();
		const auto name = shape::Name(f, 0);
		const bool contains = name == "list_contains" || name == "array_contains" || name == "list_has" ||
		                      name == "array_has" || name == "contains";
		auto &children = shape::Children(f, 0);
		if (!contains || children.size() != 2 || duckdb_compat::ReturnType(*children[0]).id() != LogicalTypeId::LIST) {
			return Pred(); // contains also looks for a part of a text
		}
		const auto list = ConstantOf(*children[0]);
		return list ? InList(*children[1], *list) : Compare(*children[0], PredOp::HAS_ELEMENT, *children[1]);
	}

	Pred Read(const Expression &e) const {
		const auto type = e.GetExpressionType();
		PredOp op;
		if (ComparisonOf(type, op)) {
			return Comparison(e, op);
		}
		if (type == ExpressionType::COMPARE_BETWEEN) {
			return Between(e);
		}
		switch (e.GetExpressionClass()) {
		case ExpressionClass::BOUND_CONJUNCTION: {
			Pred p;
			p.op = type == ExpressionType::CONJUNCTION_AND ? PredOp::AND : PredOp::OR;
			for (auto &child : shape::Children(e.Cast<BoundConjunctionExpression>(), 0)) {
				p.children.push_back(Read(*child));
			}
			return p.op == PredOp::OR ? OneList(std::move(p)) : p;
		}
		case ExpressionClass::BOUND_OPERATOR: {
			auto &children = shape::Children(e.Cast<BoundOperatorExpression>(), 0);
			switch (type) {
			case ExpressionType::OPERATOR_NOT:
				return Negated(Read(*children[0]));
			case ExpressionType::OPERATOR_IS_NULL:
				return NullTest(*children[0], PredOp::IS_NULL);
			case ExpressionType::OPERATOR_IS_NOT_NULL:
				return NullTest(*children[0], PredOp::IS_NOT_NULL);
			case ExpressionType::COMPARE_IN:
				return In(children, PredOp::IN);
			case ExpressionType::COMPARE_NOT_IN:
				return In(children, PredOp::NOT_IN);
			default:
				return Pred();
			}
		}
		case ExpressionClass::BOUND_FUNCTION:
			return Contains(e);
		default:
			return Pred();
		}
	}
};

// ------------------------------------------------------------------ labels IS NULL

//! A list, or the struct of lists that a field with several values is.
bool IsList(const LogicalType &type) {
	return type.id() == LogicalTypeId::LIST || (type.id() == LogicalTypeId::STRUCT &&
	                                            StructType::GetChildTypes(type)[0].second.id() == LogicalTypeId::LIST);
}

void CheckListNulls(const Expression &e, const LogicalGet &get, const Metadata &metadata) {
	const auto type = e.GetExpressionType();
	if (type == ExpressionType::OPERATOR_IS_NULL || type == ExpressionType::OPERATOR_IS_NOT_NULL) {
		auto &tested = *shape::Children(e.Cast<BoundOperatorExpression>(), 0)[0];
		string member;
		const auto parent = StructOf(tested, member);
		const auto column = ReferencedColumn(parent ? *parent : tested, get, metadata);
		if (column && IsList(duckdb_compat::ReturnType(tested))) {
			const auto name = column->name + (parent ? "." + member : "");
			const bool is_struct = duckdb_compat::ReturnType(tested).id() == LogicalTypeId::STRUCT;
			throw BinderException("issues." + name + " is never NULL; write len(" + name + (is_struct ? ".id" : "") +
			                      (type == ExpressionType::OPERATOR_IS_NULL ? ") = 0" : ") > 0"));
		}
	}
	ExpressionIterator::EnumerateChildren(e, [&](const Expression &child) { CheckListNulls(child, get, metadata); });
}

} // namespace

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

Pred ToPred(const Expression &filter, const LogicalGet &get, const Metadata &metadata) {
	return Reader {get, metadata}.Read(filter);
}

void CheckListNulls(LogicalOperator &plan) {
	if (plan.type == LogicalOperatorType::LOGICAL_FILTER &&
	    plan.children[0]->type == LogicalOperatorType::LOGICAL_GET) {
		auto &get = plan.children[0]->Cast<LogicalGet>();
		const auto scan = dynamic_cast<const IssueScanBind *>(get.bind_data.get());
		for (auto &filter : plan.expressions) {
			if (scan) {
				CheckListNulls(*filter, get, *scan->metadata);
			}
		}
	}
	for (auto &child : plan.children) {
		CheckListNulls(*child);
	}
}

} // namespace jira
} // namespace duckdb
