#include "jira_filter.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <locale>
#include <map>
#include <sstream>

#include "jira_jql.hpp"
#include "jira_time.hpp"
#include "jira_utf8.hpp"

namespace duckdb {
namespace jira {

namespace {

const double MAX_WHOLE_NUMBER = 9007199254740992.0; // 2^53: beyond it a double skips whole numbers
const int MIN_OFFSET = -12 * 60;                    // of all time zones, in minutes
const int MAX_OFFSET = 14 * 60;
const int64_t WHOLE_MINUTE_OFFSETS = 94694400; // 1973-01-01: before it, some offsets had seconds
const std::string FIRST_DAY = "1900-01-01";    // what Jira's calendar does with earlier days is not known

const Translation NOT_SENT;

bool IsCustom(const std::string &field_id) {
	return field_id.compare(0, 12, "customfield_") == 0;
}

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
	return IsCustom(field_id) && JqlFieldName(field_id, clause) && clause.compare(0, 3, "cf[") == 0;
}

std::string Lower(std::string v) {
	std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return std::tolower(c); });
	return v;
}

std::string Commas(const std::vector<std::string> &items) {
	std::string list;
	for (auto &item : items) {
		list += (list.empty() ? "" : ", ") + item;
	}
	return list;
}

bool IsDigits(const std::string &v) {
	return !v.empty() && v.find_first_not_of("0123456789") == std::string::npos;
}

//! An issue id as Jira writes it.
bool IsId(const std::string &v) {
	return IsDigits(v) && v[0] != '0' && v.size() <= 18;
}

bool IsIssueKey(const std::string &v) {
	const auto dash = v.find('-');
	return dash != std::string::npos && dash >= 2 && v[0] >= 'A' && v[0] <= 'Z' &&
	       v.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == dash && IsId(v.substr(dash + 1));
}

bool IsAccountId(const std::string &v) {
	return !v.empty() && std::all_of(v.begin(), v.end(), [](char c) {
		return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == ':' || c == '-';
	});
}

//! White space of any kind, which Jira may cut off at the ends of a text.
bool IsBlank(uint32_t c) {
	return c <= 0x20 || c == 0x85 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200F) ||
	       (c >= 0x2028 && c <= 0x202F) || c == 0x205F || c == 0x2060 || c == 0x3000 || c == 0xFEFF;
}

//! A name that JQL can only read as this name: not as an id, a keyword or a trimmed text.
bool IsName(const std::string &v) {
	uint32_t first = 0, last = 0;
	for (size_t pos = 0; pos < v.size();) {
		const bool at_start = pos == 0;
		if (!NextCodePoint(v, pos, last) || last == 0xFFFD) {
			return false; // the scan writes U+FFFD for half a character, so Jira may hold another text
		}
		first = at_start ? last : first;
	}
	if (v.empty() || IsDigits(v) || IsBlank(first) || IsBlank(last)) {
		return false;
	}
	const auto low = Lower(v);
	return low != "empty" && low != "null";
}

//! Whether an equality on this value finds at least the issues that hold it; and how the value is written.
bool Literal(const Pred &p, const std::string &value, std::string &out) {
	switch (p.kind) {
	case FieldKind::OPTION:
	case FieldKind::OPTION_LIST:
	case FieldKind::NAMED_LIST:
		return p.part == FieldPart::NAME && IsName(value) && QuoteJql(value, out);
	case FieldKind::TEXT_LIST:
		return p.part == FieldPart::VALUE && IsName(value) && QuoteJql(value, out);
	case FieldKind::USER:
		// Names wait for M-22: then the ids that show them (SiteFacts::ids_of) are sent as if they had been written.
		return p.part == FieldPart::ID && IsAccountId(value) && QuoteJql(value, out);
	case FieldKind::ISSUE:
		if (p.part == FieldPart::ID && IsId(value)) {
			out = value;
			return true;
		}
		return p.part == FieldPart::KEY && IsIssueKey(value) && QuoteJql(value, out);
	default:
		return false;
	}
}

bool IsList(FieldKind kind) {
	return kind == FieldKind::TEXT_LIST || kind == FieldKind::NAMED_LIST || kind == FieldKind::OPTION_LIST ||
	       kind == FieldKind::USER_LIST || kind == FieldKind::SPRINT_LIST;
}

Translation Term(const std::string &jql, bool check = false) {
	return {Pushed::SUPERSET, jql, check};
}

//! No row can match: the scan needs no request.
Translation Nothing() {
	return {Pushed::SUPERSET, "", false, true};
}

Translation InList(const std::string &clause, const std::vector<std::string> &literals, bool check = false) {
	return Term(clause + " IN (" + Commas(literals) + ")", check);
}

//! AND may lose a part that is not sent, OR may not.
Translation Join(PredOp op, const std::vector<Translation> &parts) {
	const bool all = op == PredOp::OR;
	Translation joined;
	joined.pushed = Pushed::EXACT;
	size_t terms = 0;
	bool nothing = false;
	for (auto &part : parts) {
		if (part.pushed == Pushed::REFUSED) {
			if (all) {
				return NOT_SENT;
			}
			joined.pushed = Pushed::SUPERSET;
		} else if (part.nothing) {
			if (!all) {
				return part;
			}
			nothing = true;
		} else {
			joined.pushed = std::min(joined.pushed, part.pushed);
			joined.check = joined.check || part.check;
			joined.jql += (terms++ == 0 ? "" : all ? " OR " : " AND ") + part.jql;
		}
	}
	if (terms == 0) {
		return nothing ? Nothing() : NOT_SENT;
	}
	joined.jql = terms == 1 ? joined.jql : "(" + joined.jql + ")";
	return joined;
}

//! Values that no list of the site has confirmed, so /jql/parse is asked.
Translation Equality(const Pred &p, const std::string &clause) {
	const bool only_system =
	    p.kind == FieldKind::TEXT_LIST || p.kind == FieldKind::NAMED_LIST || p.kind == FieldKind::ISSUE;
	if (only_system && IsCustom(p.field_id)) {
		return NOT_SENT; // of apps, or pickers that nobody has measured
	}
	std::vector<std::string> literals;
	std::vector<Translation> terms;
	for (auto &v : p.values) {
		std::string literal;
		if (!Literal(p, v, literal)) {
			return NOT_SENT;
		}
		literals.push_back(literal);
		terms.push_back(Term(clause + " = " + literal, true));
	}
	// /jql/parse is silent about a hidden issue in a list, not about one alone (J-6). An issue may show a hidden
	// parent.
	const bool alone = p.kind == FieldKind::USER || p.field_id == "parent";
	return p.op != PredOp::IN || alone ? Join(PredOp::OR, terms) : InList(clause, literals, true);
}

//! Whether JQL could take the id for the name of another entry, as in a list of priorities named 1 to 5.
bool IsNameOfAnother(const Pred &p, const std::string &id, const SiteFacts &facts) {
	std::vector<std::string> named;
	return facts.ids_of(p.field_id, id, named) && named != std::vector<std::string> {id};
}

//! Statuses, types, priorities, resolutions: a name as all ids that show it. An id needs the list too: see above.
Translation ByIds(const Pred &p, const std::string &clause, const SiteFacts &facts) {
	const bool by_name = p.part == FieldPart::NAME;
	if (IsCustom(p.field_id) || !facts.ids_of || (!by_name && p.part != FieldPart::ID)) {
		return NOT_SENT;
	}
	std::vector<std::string> ids;
	for (auto &v : p.values) {
		std::vector<std::string> found {v};
		if (by_name && (!facts.ids_of(p.field_id, v, found) || found.empty())) {
			return NOT_SENT;
		}
		for (auto &id : found) {
			if (!IsId(id) || IsNameOfAnother(p, id, facts)) {
				return NOT_SENT;
			}
			if (std::find(ids.begin(), ids.end(), id) == ids.end()) {
				ids.push_back(id);
			}
		}
	}
	return InList(clause, ids, !by_name);
}

Translation Project(const Pred &p, const SiteFacts &facts) {
	if (IsCustom(p.field_id) || (p.part != FieldPart::ID && (p.part != FieldPart::KEY || !facts.project_id))) {
		return NOT_SENT; // a key wins over a name: another project's key can be this project's name
	}
	std::vector<std::string> ids;
	for (auto &v : p.values) {
		std::string id = v;
		if (p.part == FieldPart::KEY && !facts.project_id(v, id)) {
			continue; // the user cannot see it, nor its issues
		}
		if (!IsId(id)) {
			return NOT_SENT;
		}
		ids.push_back(id);
	}
	return ids.empty() ? Nothing() : InList("project", ids, p.part == FieldPart::ID);
}

struct Category {
	std::string key;
	std::string id;
	std::string on_screen; //!< what Jira shows in English
};

const std::string NO_CATEGORY = "undefined"; // of a status without one

const std::vector<Category> &Categories() {
	static const std::vector<Category> categories {
	    {NO_CATEGORY, "1", ""}, {"new", "2", "to do"}, {"done", "3", "done"}, {"indeterminate", "4", "in progress"}};
	return categories;
}

bool IsCategory(const std::string &v) {
	return std::any_of(Categories().begin(), Categories().end(), [&](const Category &c) { return v == c.key; });
}

//! The category that a word on Jira's screen, in any case, stands for; empty if none.
std::string CategoryMeant(const std::string &v) {
	const auto low = Lower(v);
	for (auto &c : Categories()) {
		if (low == c.key || (!c.on_screen.empty() && low == c.on_screen)) {
			return c.key;
		}
	}
	return "";
}

Translation StatusCategory(const Pred &p) {
	if (!std::all_of(p.values.begin(), p.values.end(), IsCategory)) {
		return NOT_SENT; // FindMistake has reported it
	}
	const bool negated = p.op == PredOp::NOT_IN;
	std::vector<std::string> ids;
	for (auto &c : Categories()) {
		const bool named = std::find(p.values.begin(), p.values.end(), c.key) != p.values.end();
		if (named != negated || (negated && c.key == NO_CATEGORY)) {
			ids.push_back(c.id);
		}
	}
	return InList("statusCategory", ids);
}

//! Both wait for M-16.
Translation Sprint(const Pred &p, const SiteFacts &facts) {
	auto &value = p.values[0];
	if (p.part == FieldPart::ID && facts.past_sprints && IsId(value)) {
		return Term("sprint = " + value, true);
	}
	if (p.part == FieldPart::STATE && facts.open_sprints && value == "active") {
		return Term("sprint IN openSprints()", true);
	}
	return NOT_SENT;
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
	const bool usable = offset_at && utc_seconds >= WHOLE_MINUTE_OFFSETS;
	for (int hours : {-3, 0, 3}) {
		int minutes;
		if (!usable || !offset_at(utc_seconds + hours * 3600, minutes)) {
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
	if (p.values[0] < FIRST_DAY || !ParseTimestamp(p.values[0], micros)) {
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
	if (p.values[0] < FIRST_DAY || !ParseDate(p.values[0], days) || !FormatDate(int64_t(days) - 1, below) ||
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
	std::vector<std::string> literals;
	std::vector<Translation> terms;
	bool whole = true;
	for (auto &v : p.values) {
		double number;
		if (!ReadNumber(v, number)) {
			return NOT_SENT;
		}
		const auto below = Whole(std::floor(number)), above = Whole(std::ceil(number));
		if (p.op != PredOp::EQ && p.op != PredOp::IN) {
			return Range(p.op, clause, below, above);
		}
		literals.push_back("\"" + below + "\"");
		terms.push_back(below == above ? Term(clause + " = " + literals.back())
		                               : Range(PredOp::EQ, clause, below, above));
		whole = whole && below == above;
	}
	return p.op == PredOp::IN && whole ? InList(clause, literals) : Join(PredOp::OR, terms);
}

//! A text or a list can be empty for Jira while its column is not NULL. Status, type and project are never NULL. What
//! Jira does with an empty parent is not measured.
bool IsNullWhereEmpty(FieldKind kind) {
	return kind == FieldKind::NUMBER || kind == FieldKind::DATE || kind == FieldKind::TIMESTAMP ||
	       kind == FieldKind::USER || kind == FieldKind::NAMED || kind == FieldKind::OPTION;
}

Translation Simple(const Pred &p, const std::string &clause, const SiteFacts &facts) {
	if (p.op == PredOp::IS_NOT_NULL) {
		return IsNullWhereEmpty(p.kind) ? Term(clause + " IS NOT EMPTY") : NOT_SENT;
	}
	if (p.op == PredOp::IS_NULL) {
		const bool sent = facts.empty_resolution && p.field_id == "resolution" && p.part == FieldPart::VALUE;
		return sent ? Term(clause + " IS EMPTY") : NOT_SENT; // Jira's empty is not always our NULL
	}
	const bool several = p.op == PredOp::IN || p.op == PredOp::NOT_IN;
	if (p.values.empty() || (!several && p.values.size() != 1)) {
		return NOT_SENT;
	}
	switch (p.kind) {
	case FieldKind::TIMESTAMP:
		return TimeRange(p, clause, facts.offset_at);
	case FieldKind::DATE:
		return DateRange(p, clause);
	case FieldKind::NUMBER:
		return p.op == PredOp::NOT_IN ? NOT_SENT : NumberFilter(p, clause);
	default:
		break;
	}
	const bool category = p.kind == FieldKind::STATUS && p.part == FieldPart::CATEGORY;
	const bool equality = IsList(p.kind)
	                          ? p.op == PredOp::HAS_ELEMENT
	                          : p.op == PredOp::EQ || p.op == PredOp::IN || (category && p.op == PredOp::NOT_IN);
	if (!equality) {
		return NOT_SENT; // <> leaves out empty values in Jira, and ranges compare something else
	}
	if (category) {
		return StatusCategory(p);
	}
	switch (p.kind) {
	case FieldKind::STATUS:
	case FieldKind::ISSUE_TYPE:
	case FieldKind::NAMED:
		return ByIds(p, clause, facts);
	case FieldKind::PROJECT:
		return Project(p, facts);
	case FieldKind::SPRINT_LIST:
		return Sprint(p, facts);
	default:
		return Equality(p, clause);
	}
}

} // namespace

Translation Translate(const Pred &p, const SiteFacts &facts) {
	if (p.op == PredOp::AND || p.op == PredOp::OR) {
		std::vector<Translation> parts;
		for (auto &child : p.children) {
			parts.push_back(Translate(child, facts));
		}
		return Join(p.op, parts);
	}
	std::string clause;
	if (!ClauseOf(p.field_id, clause)) {
		return NOT_SENT;
	}
	auto t = Simple(p, clause, facts);
	t.check = t.pushed != Pushed::REFUSED && (t.check || IsCustom(p.field_id));
	return t;
}

std::string FindMistake(const Pred &p, const std::string &column) {
	if (p.op == PredOp::AND || p.op == PredOp::OR) {
		for (auto &child : p.children) {
			auto mistake = FindMistake(child, column);
			if (!mistake.empty()) {
				return mistake;
			}
		}
		return "";
	}
	const bool compared = p.op == PredOp::EQ || p.op == PredOp::IN || p.op == PredOp::NOT_IN;
	if (p.kind != FieldKind::STATUS || p.part != FieldPart::CATEGORY || !compared) {
		return "";
	}
	const auto wrong = std::find_if_not(p.values.begin(), p.values.end(), IsCategory);
	if (wrong == p.values.end()) {
		return "";
	}
	const auto mistake = column + " is 'new', 'indeterminate' or 'done', not '" + *wrong + "'";
	const auto name = column.substr(column.find('.') + 1); // as one writes it: without the table
	std::vector<std::string> meant;
	for (auto &v : p.values) {
		const auto category = CategoryMeant(v);
		if (category.empty()) {
			return mistake; // there is no right SQL to show
		}
		if (std::find(meant.begin(), meant.end(), "'" + category + "'") == meant.end()) {
			meant.push_back("'" + category + "'");
		}
	}
	const bool negated = p.op == PredOp::NOT_IN;
	const auto right = p.values.size() == 1 ? (negated ? " <> " : " = ") + meant[0]
	                                        : (negated ? " NOT IN (" : " IN (") + Commas(meant) + ")";
	return mistake + ". Write " + name + right;
}

} // namespace jira
} // namespace duckdb
