#include "jira_jql.hpp"

#include <algorithm>
#include <cctype>
#include <unordered_set>

#include "jira_utf8.hpp"

namespace duckdb {
namespace jira {

const char *const MATCH_ALL_JQL = "project IS NOT EMPTY";

namespace {

const std::string CUSTOM_FIELD_PREFIX = "customfield_";

bool IsDigit(char c) {
	return c >= '0' && c <= '9';
}

//! Part of an unquoted word; every byte of a non-ASCII letter is.
bool IsWordChar(char c) {
	return IsDigit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
	       static_cast<unsigned char>(c) >= 0x80;
}

std::string Lower(std::string s) {
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
	return s;
}

std::string Trim(const std::string &s) {
	const char *blank = " \t\r\n";
	auto from = s.find_first_not_of(blank);
	return from == std::string::npos ? "" : s.substr(from, s.find_last_not_of(blank) - from + 1);
}

std::string At(size_t pos) {
	return " at character " + std::to_string(pos + 1);
}

//! Where the quoted text that starts at pos ends (behind its closing quote); npos if it does not.
size_t SkipQuoted(const std::string &s, size_t pos) {
	const char quote = s[pos++];
	for (; pos < s.size(); pos++) {
		if (s[pos] == '\\') {
			pos++;
		} else if (s[pos] == quote) {
			return pos + 1;
		}
	}
	return std::string::npos;
}

//! The end of "ORDER BY" if it stands at pos, else pos.
size_t SkipOrderBy(const std::string &s, size_t pos) {
	auto word = [&](size_t from) {
		size_t to = from;
		while (to < s.size() && IsWordChar(s[to])) {
			to++;
		}
		return s.substr(from, to - from);
	};
	if (Lower(word(pos)) != "order") {
		return pos;
	}
	auto by = s.find_first_not_of(" \t\r\n", pos + 5);
	return by != std::string::npos && by > pos + 5 && Lower(word(by)) == "by" ? by + 2 : pos;
}

} // namespace

bool QuoteJql(const std::string &value, std::string &out) {
	std::string quoted = "\"";
	for (size_t pos = 0; pos < value.size();) {
		const auto start = pos;
		uint32_t cp;
		if (!NextCodePoint(value, pos, cp)) {
			return false;
		}
		switch (cp) {
		case '"':
			quoted += "\\\"";
			continue;
		case '\\':
			quoted += "\\\\";
			continue;
		case '\n':
			quoted += "\\n";
			continue;
		case '\r':
			quoted += "\\r";
			continue;
		case '\t':
			quoted += "\\t";
			continue;
		default:
			break;
		}
		const bool control = cp < 0x20 || (cp >= 0x7F && cp < 0xA0);
		const bool noncharacter = (cp & 0xFFFE) == 0xFFFE || (cp >= 0xFDD0 && cp <= 0xFDEF);
		if (control || noncharacter) {
			return false;
		}
		quoted.append(value, start, pos - start);
	}
	out = quoted + '"';
	return true;
}

bool JqlFieldName(const std::string &field, std::string &out) {
	const auto prefix = CUSTOM_FIELD_PREFIX.size();
	if (field.size() > prefix && field.compare(0, prefix, CUSTOM_FIELD_PREFIX) == 0 &&
	    std::all_of(field.begin() + prefix, field.end(), IsDigit)) {
		out = "cf[" + field.substr(prefix) + "]";
		return true;
	}
	const bool plain = !field.empty() && !IsDigit(field[0]) && std::all_of(field.begin(), field.end(), [](char c) {
		return IsWordChar(c) && static_cast<unsigned char>(c) < 0x80;
	});
	if (plain && !IsReservedJqlWord(field)) {
		out = field;
		return true;
	}
	return QuoteJql(field, out);
}

JqlParts SplitJql(const std::string &jql) {
	JqlParts parts;
	size_t order_at = std::string::npos, order_end = 0;
	int depth = 0;
	for (size_t pos = 0; pos < jql.size();) {
		const char c = jql[pos];
		if (c == '"' || c == '\'') {
			auto end = SkipQuoted(jql, pos);
			if (end == std::string::npos) {
				parts.error = "a quoted text is not closed (it starts" + At(pos) + ")";
				return parts;
			}
			pos = end;
		} else if (c == '\\' || (c == ')' && depth == 0)) {
			parts.error = std::string("unexpected '") + c + "'" + At(pos);
			return parts;
		} else if (IsWordChar(c)) {
			auto end = depth == 0 ? SkipOrderBy(jql, pos) : pos;
			if (end != pos) {
				if (order_at != std::string::npos) {
					parts.error = "more than one ORDER BY";
					return parts;
				}
				order_at = pos;
				order_end = pos = end;
			}
			while (pos < jql.size() && IsWordChar(jql[pos])) {
				pos++;
			}
		} else {
			depth += c == '(' ? 1 : c == ')' ? -1 : 0;
			pos++;
		}
	}
	if (depth > 0) {
		parts.error = "a '(' is not closed";
		return parts;
	}
	parts.where = Trim(jql.substr(0, order_at));
	if (order_at != std::string::npos) {
		parts.order_by = Trim(jql.substr(order_end));
		if (parts.order_by.empty()) {
			parts.error = "ORDER BY without a field";
		}
	}
	return parts;
}

std::string BuildJql(const JqlParts &parts, const std::vector<std::string> &conditions) {
	std::string out = conditions.empty() || parts.where.empty() ? parts.where : "(" + parts.where + ")";
	for (auto &c : conditions) {
		out += (out.empty() ? "" : " AND ") + c;
	}
	if (out.empty()) {
		out = MATCH_ALL_JQL;
	}
	return parts.order_by.empty() ? out : out + " ORDER BY " + parts.order_by;
}

bool IsReservedJqlWord(const std::string &word) {
	// https://support.atlassian.com/jira-software-cloud/docs/what-is-advanced-search-in-jira-cloud/
	static const std::unordered_set<std::string> words {
	    "a",         "an",           "abort",      "access",     "add",       "after",     "alias",     "all",
	    "alter",     "and",          "any",        "are",        "as",        "asc",       "at",        "audit",
	    "avg",       "be",           "before",     "begin",      "between",   "boolean",   "break",     "but",
	    "by",        "byte",         "catch",      "cf",         "char",      "character", "check",     "checkpoint",
	    "collate",   "collation",    "column",     "commit",     "connect",   "continue",  "count",     "create",
	    "current",   "date",         "decimal",    "declare",    "decrement", "default",   "defaults",  "define",
	    "delete",    "delimiter",    "desc",       "difference", "distinct",  "divide",    "do",        "double",
	    "drop",      "else",         "empty",      "encoding",   "end",       "equals",    "escape",    "exclusive",
	    "exec",      "execute",      "exists",     "explain",    "false",     "fetch",     "file",      "field",
	    "first",     "float",        "for",        "from",       "function",  "go",        "goto",      "grant",
	    "greater",   "group",        "having",     "identified", "if",        "immediate", "in",        "increment",
	    "index",     "initial",      "inner",      "inout",      "input",     "insert",    "int",       "integer",
	    "intersect", "intersection", "into",       "is",         "isempty",   "isnull",    "it",        "join",
	    "last",      "left",         "less",       "like",       "limit",     "lock",      "long",      "max",
	    "min",       "minus",        "mode",       "modify",     "modulo",    "more",      "multiply",  "next",
	    "no",        "noaudit",      "not",        "notin",      "nowait",    "null",      "number",    "object",
	    "of",        "on",           "option",     "or",         "order",     "outer",     "output",    "power",
	    "previous",  "prior",        "privileges", "public",     "raise",     "raw",       "remainder", "rename",
	    "resource",  "return",       "returns",    "revoke",     "right",     "row",       "rowid",     "rownum",
	    "rows",      "select",       "session",    "set",        "share",     "size",      "sqrt",      "start",
	    "strict",    "string",       "subtract",   "such",       "sum",       "synonym",   "table",     "that",
	    "the",       "their",        "then",       "there",      "these",     "they",      "this",      "to",
	    "trans",     "transaction",  "trigger",    "true",       "uid",       "union",     "unique",    "update",
	    "user",      "validate",     "values",     "view",       "was",       "when",      "whenever",  "where",
	    "while",     "will",         "with"};
	return words.count(Lower(word)) > 0;
}

} // namespace jira
} // namespace duckdb
