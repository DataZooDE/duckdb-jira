#include "jira_filter.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <locale>
#include <map>
#include <sstream>
#include <stdexcept>

#include "jira_jql.hpp"
#include "jira_time.hpp"

namespace duckdb {
namespace jira {

namespace {

const double MAX_WHOLE_NUMBER = 9007199254740992.0; // 2^53: beyond it a double skips whole numbers
const int MIN_OFFSET = -12 * 60;                    // of all time zones, in minutes
const int MAX_OFFSET = 14 * 60;

const Translation NOT_SENT;

//! The system fields whose clauses are known to compare the same value that the field shows. timespent is not one: its
//! clause reads a bare number as minutes.
bool ClauseOf(const std::string &field_id, std::string &clause) {
	static const std::map<std::string, std::string> clauses {
	    {"issuekey", "issuekey"},
	    {"project", "project"},
	    {"parent", "parent"},
	    {"status", "status"},
	    {"issuetype", "issuetype"},
	    {"priority", "priority"},
	    {"resolution", "resolution"},
	    {"assignee", "assignee"},
	    {"reporter", "reporter"},
	    {"creator", "creator"},
	    {"created", "created"},
	    {"updated", "updated"},
	    {"resolutiondate", "resolutiondate"},
	    {"duedate", "duedate"},
	    {"labels", "labels"},
	    {"fixVersions", "fixVersion"},
	    {"versions", "affectedVersion"},
	    {"components", "component"},
	};
	auto known = clauses.find(field_id);
	if (known != clauses.end()) {
		clause = known->second;
		return true;
	}
	return JqlFieldName(field_id, clause) && clause.compare(0, 3, "cf[") == 0;
}

bool IsDigits(const std::string &v) {
	return !v.empty() && v.find_first_not_of("0123456789") == std::string::npos;
}

//! An issue id as Jira writes it.
bool IsId(const std::string &v) {
	return IsDigits(v) && v[0] != '0' && v.size() <= 18;
}

bool IsProjectKey(const std::string &v) {
	return v.size() >= 2 && v[0] >= 'A' && v[0] <= 'Z' &&
	       v.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == std::string::npos;
}

bool IsIssueKey(const std::string &v) {
	auto dash = v.find('-');
	return dash != std::string::npos && IsProjectKey(v.substr(0, dash)) && IsId(v.substr(dash + 1));
}

bool IsAccountId(const std::string &v) {
	return !v.empty() && std::all_of(v.begin(), v.end(), [](char c) {
		return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == ':' || c == '-';
	});
}

//! A name that JQL can only read as a name: not as an id, a keyword or a trimmed text.
bool IsName(const std::string &v, const std::string &field_id) {
	if (v.empty() || IsDigits(v) || std::isspace(static_cast<unsigned char>(v.front())) ||
	    std::isspace(static_cast<unsigned char>(v.back()))) {
		return false;
	}
	std::string low = v;
	std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return std::tolower(c); });
	return low != "empty" && low != "null" && !(field_id == "resolution" && low == "unresolved");
}

//! Whether an equality on this value finds at least the issues that hold it; and how the value is written.
bool Literal(const Pred &p, const std::string &value, std::string &out) {
	switch (p.kind) {
	case FieldKind::NAMED_LIST:
		if (p.field_id.compare(0, 12, "customfield_") == 0) {
			return false; // sprints: their names are not unique, and which one JQL takes is not known
		}
		return p.part == FieldPart::NAME && IsName(value, p.field_id) && QuoteJql(value, out);
	case FieldKind::NAMED:
	case FieldKind::OPTION:
	case FieldKind::OPTION_LIST:
		return p.part == FieldPart::NAME && IsName(value, p.field_id) && QuoteJql(value, out);
	case FieldKind::TEXT_LIST:
		return p.part == FieldPart::VALUE && IsName(value, p.field_id) && QuoteJql(value, out);
	case FieldKind::USER:
	case FieldKind::USER_LIST:
		return p.part == FieldPart::ID && IsAccountId(value) && QuoteJql(value, out);
	case FieldKind::PROJECT:
		// A key wins over a name: another project's key can be this project's name, so names are not sent.
		return p.part == FieldPart::KEY && IsProjectKey(value) && QuoteJql(value, out);
	case FieldKind::ISSUE:
		if (p.part == FieldPart::ID && IsId(value)) {
			out = value;
			return true;
		}
		return p.part == FieldPart::KEY && IsIssueKey(value) && QuoteJql(value, out);
	default:
		// Also STATUS, ISSUE_TYPE and SPRINT_LIST: their names become ids first (package 2A).
		return false;
	}
}

bool IsList(FieldKind kind) {
	return kind == FieldKind::TEXT_LIST || kind == FieldKind::NAMED_LIST || kind == FieldKind::OPTION_LIST ||
	       kind == FieldKind::USER_LIST || kind == FieldKind::SPRINT_LIST;
}

Translation Term(const std::string &jql) {
	return {Pushed::SUPERSET, jql};
}

Translation InList(const std::string &clause, const std::vector<std::string> &literals) {
	std::string list;
	for (auto &l : literals) {
		list += (list.empty() ? "" : ", ") + l;
	}
	return Term(clause + " IN (" + list + ")");
}

Translation Equality(const Pred &p, const std::string &clause) {
	std::vector<std::string> literals;
	for (auto &v : p.values) {
		std::string literal;
		if (!Literal(p, v, literal)) {
			return NOT_SENT;
		}
		literals.push_back(literal);
	}
	return p.op == PredOp::IN ? InList(clause, literals) : Term(clause + " = " + literals[0]);
}

//! The bounds of a comparison, given the widened literals below and above its value.
Translation Range(PredOp op, const std::string &clause, const std::string &below, const std::string &above) {
	const auto from = clause + " >= \"" + below + "\"";
	const auto to = clause + " <= \"" + above + "\"";
	switch (op) {
	case PredOp::GT:
	case PredOp::GE:
		return Term(from);
	case PredOp::LT:
	case PredOp::LE:
		return Term(to);
	case PredOp::EQ:
		return Term("(" + from + " AND " + to + ")");
	default:
		return NOT_SENT;
	}
}

//! The offsets that can apply around an instant: both of them near a clock change, all that exist if none is known.
void OffsetsNear(int64_t utc_seconds, const UtcOffsetAt &offset_at, int &lowest, int &highest) {
	lowest = MAX_OFFSET;
	highest = MIN_OFFSET;
	for (int hours : {-3, 0, 3}) {
		int minutes;
		if (!offset_at || !offset_at(utc_seconds + hours * 3600, minutes)) {
			lowest = MIN_OFFSET;
			highest = MAX_OFFSET;
			return;
		}
		lowest = std::min(lowest, minutes);
		highest = std::max(highest, minutes);
	}
}

Translation TimeRange(const Pred &p, const std::string &clause, const UtcOffsetAt &offset_at) {
	int64_t micros;
	if (!ParseTimestamp(p.values[0], micros)) {
		return NOT_SENT;
	}
	int lowest, highest;
	OffsetsNear(FloorDiv(micros, 1000000), offset_at, lowest, highest);
	const int64_t minute = 60000000;
	std::string below, above;
	if (!FormatJqlMinute(FloorDiv(micros, minute) + lowest, below) ||
	    !FormatJqlMinute(FloorDiv(micros + minute - 1, minute) + highest, above)) {
		return NOT_SENT;
	}
	return Range(p.op, clause, below, above);
}

Translation DateRange(const Pred &p, const std::string &clause) {
	int32_t days;
	std::string below, above;
	if (!ParseDate(p.values[0], days) || !FormatDate(int64_t(days) - 1, below) ||
	    !FormatDate(int64_t(days) + 1, above)) {
		return NOT_SENT;
	}
	return Range(p.op, clause, below, above);
}

bool ReadNumber(const std::string &text, double &out) {
	if (text.empty() || text.find_first_not_of("0123456789+-.eE") != std::string::npos) {
		return false;
	}
	std::istringstream in(text);
	in.imbue(std::locale::classic()); // strtod would follow the process's locale
	in >> out;
	return !in.fail() && in.eof() && std::fabs(out) < MAX_WHOLE_NUMBER;
}

std::string Whole(double v) {
	return std::to_string(static_cast<int64_t>(v));
}

Translation NumberFilter(const Pred &p, const std::string &clause) {
	std::vector<double> numbers;
	std::vector<std::string> literals;
	bool whole = true;
	for (auto &v : p.values) {
		double number;
		if (!ReadNumber(v, number)) {
			return NOT_SENT;
		}
		whole = whole && std::floor(number) == number;
		numbers.push_back(number);
		literals.push_back("\"" + Whole(number) + "\"");
	}
	if (p.op == PredOp::IN) {
		return whole ? InList(clause, literals) : NOT_SENT;
	}
	if (p.op == PredOp::EQ && whole) {
		return Term(clause + " = " + literals[0]);
	}
	return Range(p.op, clause, Whole(std::floor(numbers[0])), Whole(std::ceil(numbers[0])));
}

Translation Simple(const Pred &p, const UtcOffsetAt &offset_at) {
	std::string clause;
	if (!ClauseOf(p.field_id, clause)) {
		return NOT_SENT;
	}
	if (p.op == PredOp::IS_NOT_NULL) {
		// A text or a list can be empty for Jira while its column is not NULL.
		const bool empty_is_null = p.kind == FieldKind::NUMBER || p.kind == FieldKind::DATE ||
		                           p.kind == FieldKind::TIMESTAMP || p.kind == FieldKind::USER ||
		                           p.kind == FieldKind::NAMED || p.kind == FieldKind::OPTION ||
		                           p.kind == FieldKind::STATUS || p.kind == FieldKind::ISSUE_TYPE;
		return empty_is_null ? Term(clause + " IS NOT EMPTY") : NOT_SENT;
	}
	if (p.values.empty() || (p.op != PredOp::IN && p.values.size() != 1)) {
		return NOT_SENT;
	}
	switch (p.kind) {
	case FieldKind::TIMESTAMP:
		return TimeRange(p, clause, offset_at);
	case FieldKind::DATE:
		return DateRange(p, clause);
	case FieldKind::NUMBER:
		return NumberFilter(p, clause);
	default:
		break;
	}
	const bool equality = IsList(p.kind) ? p.op == PredOp::HAS_ELEMENT : p.op == PredOp::EQ || p.op == PredOp::IN;
	return equality ? Equality(p, clause) : NOT_SENT;
}

} // namespace

Translation Translate(const Pred &p, const SiteFacts &facts) {
	if (p.op != PredOp::AND && p.op != PredOp::OR) {
		return Simple(p, facts.offset_at);
	}
	const bool all = p.op == PredOp::OR;
	Pushed pushed = Pushed::EXACT;
	std::string jql;
	size_t terms = 0;
	for (auto &child : p.children) {
		auto t = Translate(child, facts);
		if (t.pushed == Pushed::REFUSED) {
			if (all) {
				return NOT_SENT;
			}
			pushed = Pushed::SUPERSET;
			continue;
		}
		pushed = std::min(pushed, t.pushed);
		jql += (terms++ == 0 ? "" : all ? " OR " : " AND ") + t.jql;
	}
	if (terms == 0) {
		return NOT_SENT;
	}
	return {pushed, terms == 1 ? jql : "(" + jql + ")"};
}

std::string FindMistake(const Pred &, const std::string &) {
	throw std::logic_error("jira: not implemented yet (package 2A)");
}

} // namespace jira
} // namespace duckdb
