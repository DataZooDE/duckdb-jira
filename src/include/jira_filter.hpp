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
	SUPERSET, //!< sent; Jira may return more, so DuckDB checks again. May be left out at any time
	EXACT     //!< sent; DuckDB does not check again. Nothing is yet: Jira's filters lag behind its values
};

enum class PredOp { EQ, LT, LE, GT, GE, IN, NOT_IN, IS_NOT_NULL, IS_NULL, HAS_ELEMENT, AND, OR, OTHER };

//! What of a field's value the filter compares.
enum class FieldPart { VALUE, ID, KEY, NAME, CATEGORY, STATE };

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

//! What is known about the site. Whatever is empty is unknown, and what needs it is refused.
struct SiteFacts {
	UtcOffsetAt offset_at; //!< without it, time bounds are widened by all offsets that exist
	//! All ids that show `name`; false if there is none or the list is not certain (language, rights).
	std::function<bool(const std::string &field_id, const std::string &name, std::vector<std::string> &ids)> ids_of;
	std::function<bool(const std::string &key, std::string &id)> project_id;
	bool empty_resolution = false, open_sprints = false, past_sprints = false; // M-4, M-16
};

struct Translation {
	Pushed pushed = Pushed::REFUSED;
	std::string jql;      //!< a complete term: can be joined with AND as it is
	bool check = false;   //!< ask /jql/parse before it is sent
	bool nothing = false; //!< no row can match
};

Translation Translate(const Pred &pred, const SiteFacts &facts);
//! Error 8 for a category that is none; empty if all is well. Looks into AND and OR. `column`: the full name, with the
//! table: "issues.status.category", "statuses.category".
std::string FindMistake(const Pred &pred, const std::string &column);

} // namespace jira
} // namespace duckdb
