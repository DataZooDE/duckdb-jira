// DuckDB filters as JQL. A filter is sent only if Jira answers with all rows that DuckDB's filter keeps; the rules and
// their reasons are in docs/decisions.md.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "jira_columns.hpp"

namespace duckdb {
namespace jira {

enum class Pushed {
	REFUSED,  //!< not sent: DuckDB filters alone
	SUPERSET, //!< sent; Jira may return more, so DuckDB checks again. May be dropped, e.g. after a 400
	EXACT     //!< sent; DuckDB does not check again. Nothing is exact until a contract test proves it on a real site
};

enum class PredOp { EQ, LT, LE, GT, GE, IN, IS_NOT_NULL, HAS_ELEMENT, AND, OR, OTHER };

//! What of a field's value the filter compares.
enum class FieldPart { VALUE, ID, KEY, NAME };

struct Pred {
	PredOp op = PredOp::OTHER;
	std::string field_id; //!< as in FieldColumn; "issuekey" for the issue itself (parts ID and KEY)
	FieldKind kind = FieldKind::JSON;
	FieldPart part = FieldPart::VALUE;
	std::vector<std::string> values; //!< timestamps with an offset, dates as 2026-01-05, numbers as DuckDB prints them
	std::vector<Pred> children;      //!< of AND and OR
};

//! Minutes that the wall clock of the Jira user's time zone is ahead of UTC at an instant (seconds since 1970); false
//! if unknown. JQL times are wall clock times in that zone.
using UtcOffsetAt = std::function<bool(int64_t utc_seconds, int &offset_minutes)>;

struct Translation {
	Pushed pushed = Pushed::REFUSED;
	std::string jql; //!< a complete term: can be joined with AND as it is
};

//! Without offset_at, time bounds are widened by all offsets that exist.
Translation Translate(const Pred &pred, const UtcOffsetAt &offset_at = nullptr);

} // namespace jira
} // namespace duckdb
