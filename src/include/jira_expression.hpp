// Reading bound expressions whose shape differs between DuckDB 1.5 and 2.0, and the columns of the issues table behind
// DuckDB's column ids.
#pragma once

#include "duckdb.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb_compat.hpp"

#include "jira_metadata.hpp"

namespace duckdb {
namespace jira {

//! The column of the metadata that a column id of DuckDB means, also under its name customfield_N; null for the row id
//! and others.
const FieldColumn *ColumnOf(const Metadata &metadata, const ColumnIndex &index);

namespace shape { // each pair: 2.0 first (int), 1.5 second (long)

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

template <class F>
auto Name(const F &f, int) -> decltype(duckdb_compat::Str(f.Function().GetName())) {
	return duckdb_compat::Str(f.Function().GetName());
}
template <class F>
auto Name(const F &f, long) -> decltype(duckdb_compat::Str(f.function.name)) {
	return duckdb_compat::Str(f.function.name);
}

//! Both null if the expression is no comparison.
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

struct Between {
	const Expression *input = nullptr, *lower = nullptr, *upper = nullptr;
	bool with_lower = false, with_upper = false;
};
template <class B>
auto BetweenOf(const Expression &e, int)
    -> decltype(B::Input(std::declval<const BoundFunctionExpression &>()), Between()) {
	if (e.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return {};
	}
	auto &f = e.Cast<BoundFunctionExpression>();
	return {&B::Input(f), &B::LowerBound(f), &B::UpperBound(f), B::LowerInclusive(f), B::UpperInclusive(f)};
}
template <class B>
auto BetweenOf(const Expression &e, long) -> decltype(std::declval<const B &>().input, Between()) {
	if (e.GetExpressionClass() != B::TYPE) {
		return {};
	}
	auto &b = e.Cast<B>();
	return {b.input.get(), b.lower.get(), b.upper.get(), b.lower_inclusive, b.upper_inclusive};
}

//! What a cast casts; null if the expression is none.
template <class C>
auto CastOf(const Expression &e, int) -> decltype(&C::Child(std::declval<const BoundFunctionExpression &>())) {
	return C::IsCast(e) ? &C::Child(e.Cast<BoundFunctionExpression>()) : nullptr;
}
template <class C>
auto CastOf(const Expression &e, long) -> decltype(std::declval<const C &>().child.get()) {
	return e.GetExpressionClass() == C::TYPE ? e.Cast<C>().child.get() : nullptr;
}

} // namespace shape

} // namespace jira
} // namespace duckdb
