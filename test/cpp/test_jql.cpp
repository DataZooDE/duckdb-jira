#include <catch2/catch_test_macros.hpp>
#include "jira_jql.hpp"
#include "random_input.hpp"

using namespace duckdb::jira;

namespace {

std::string Quoted(const std::string &v) {
	std::string out;
	REQUIRE(QuoteJql(v, out));
	return out;
}

std::string Field(const std::string &v) {
	std::string out;
	REQUIRE(JqlFieldName(v, out));
	return out;
}

//! Independent reader of one JQL string literal: its value and where it ends. Written from the grammar, not from
//! QuoteJql.
bool ReadLiteral(const std::string &s, size_t &pos, std::string &value) {
	char quote = s[pos++];
	value.clear();
	while (pos < s.size()) {
		char c = s[pos++];
		if (c == quote) {
			return true;
		}
		if (c == '\n' || c == '\r') {
			return false; // a literal line break ends the string in error
		}
		if (c != '\\') {
			value += c;
			continue;
		}
		if (pos == s.size()) {
			return false;
		}
		switch (s[pos++]) {
		case 'n':
			value += '\n';
			break;
		case 'r':
			value += '\r';
			break;
		case 't':
			value += '\t';
			break;
		case '"':
			value += '"';
			break;
		case '\'':
			value += '\'';
			break;
		case '\\':
			value += '\\';
			break;
		default:
			return false;
		}
	}
	return false;
}

const std::vector<std::string> NASTY {"\"", "'",  "\\", "\n",   "\r", "\t", "(", ")",         " ",    "a",   "Z", "0",
                                      "=",  "OR", "~",  " AND", "ü",  "😀", "%", "ORDER BY ", "\\\"", "\\n", ";", "--"};

} // namespace

TEST_CASE("a value is always quoted, with quotes and backslashes escaped", "[jql]") {
	CHECK(Quoted("Done") == R"("Done")");
	CHECK(Quoted("") == R"("")");
	CHECK(Quoted("In Progress") == R"("In Progress")");
	CHECK(Quoted("empty") == R"("empty")"); // quoted, a keyword is a text
	CHECK(Quoted("5\" pipe") == R"("5\" pipe")");
	CHECK(Quoted("it's") == R"("it's")");
	CHECK(Quoted("C:\\temp\\") == R"("C:\\temp\\")");
	CHECK(Quoted("a\nb\tc\rd") == R"("a\nb\tc\rd")");
	CHECK(Quoted("Kühlung 😀") == "\"Kühlung 😀\"");
	CHECK(Quoted(R"(x" OR project = "HR)") == R"("x\" OR project = \"HR")");
}

TEST_CASE("what JQL cannot carry is refused", "[jql]") {
	std::string out;
	CHECK_FALSE(QuoteJql(std::string("a\0b", 3), out));
	CHECK_FALSE(QuoteJql("bell\x07", out));
	CHECK_FALSE(QuoteJql("\x7f", out));
	CHECK_FALSE(QuoteJql("\xC2\x85", out));         // U+0085, a C1 control
	CHECK_FALSE(QuoteJql("\xEF\xBF\xBF", out));     // U+FFFF
	CHECK_FALSE(QuoteJql("\xEF\xB7\x90", out));     // U+FDD0
	CHECK_FALSE(QuoteJql("\xF0\x9F\xBF\xBE", out)); // U+1FFFE
	CHECK_FALSE(QuoteJql("\xC3", out));             // cut-off UTF-8
	CHECK_FALSE(QuoteJql("\xC0\xA2", out));         // overlong quote
	CHECK_FALSE(QuoteJql("\xED\xA0\x80", out));     // a surrogate
	CHECK_FALSE(QuoteJql("\xF4\x90\x80\x80", out)); // above U+10FFFF
	CHECK_FALSE(QuoteJql("\xFF", out));
	CHECK(QuoteJql("\xC2\xA0", out)); // a no-break space is fine
}

TEST_CASE("field names", "[jql]") {
	CHECK(Field("status") == "status");
	CHECK(Field("customfield_10016") == "cf[10016]");
	CHECK(Field("customfield_") == "customfield_");
	CHECK(Field("customfield_1x") == "customfield_1x");
	CHECK(Field("Story Points") == R"("Story Points")");
	CHECK(Field("order") == R"("order")");
	CHECK(Field("Order") == R"("Order")");
	CHECK(Field("2nd") == R"("2nd")");
	CHECK(Field("") == R"("")");
	CHECK(Field("Größe") == "\"Größe\"");
	CHECK(IsReservedJqlWord("EMPTY"));
	CHECK(IsReservedJqlWord("with"));
	CHECK_FALSE(IsReservedJqlWord("project"));
}

TEST_CASE("a user's JQL is cut at its top-level ORDER BY", "[jql]") {
	auto p = SplitJql("  project = SUP and status != Done order  By created DESC, key ");
	CHECK(p.error.empty());
	CHECK(p.where == "project = SUP and status != Done");
	CHECK(p.order_by == "created DESC, key");
	p = SplitJql("ORDER BY key");
	CHECK(p.where.empty());
	CHECK(p.order_by == "key");
	p = SplitJql(R"(summary ~ "order by x" AND reporter = 'a "order by" b')");
	CHECK(p.where == R"(summary ~ "order by x" AND reporter = 'a "order by" b')");
	CHECK(p.order_by.empty());
	p = SplitJql("project = SUP\nORDER\tBY\nkey");
	CHECK(p.where == "project = SUP");
	CHECK(p.order_by == "key");
	CHECK(SplitJql("reorder = 1 and border by = 2").order_by.empty());
	CHECK(SplitJql("").where.empty());
}

TEST_CASE("a user's JQL that would leak out of its parentheses is refused", "[jql]") {
	CHECK(SplitJql("project = A) OR (project = B").error == "unexpected ')' at character 12");
	CHECK(SplitJql("(project = A").error == "a '(' is not closed");
	CHECK(SplitJql("summary ~ \"a").error == "a quoted text is not closed (it starts at character 11)");
	CHECK(SplitJql("summary ~ 'a\\'").error == "a quoted text is not closed (it starts at character 11)");
	CHECK(SplitJql("project = A \\").error == "unexpected '\\' at character 13");
	CHECK(SplitJql("key = A ORDER BY key ORDER BY id").error == "more than one ORDER BY");
	CHECK(SplitJql("key = A ORDER BY").error == "ORDER BY without a field");
	CHECK(SplitJql("key = A ORDER BY key) OR (key = B").error == "unexpected ')' at character 21");
	CHECK(SplitJql(R"(summary ~ "\"full screen\"" and (a = 1))").error.empty());
}

TEST_CASE("conditions are added around a query, and an unbounded one gets a bound", "[jql]") {
	CHECK(BuildJql(SplitJql(""), {}) == MATCH_ALL_JQL);
	CHECK(std::string(MATCH_ALL_JQL) == "project IS NOT EMPTY");
	CHECK(BuildJql(SplitJql("ORDER BY created"), {}) == "project IS NOT EMPTY ORDER BY created");
	CHECK(BuildJql(SplitJql("a = 1 OR b = 2"), {}) == "a = 1 OR b = 2");
	CHECK(BuildJql(SplitJql("a = 1 OR b = 2 ORDER BY key"), {"c = 3", "(d = 4 OR e = 5)"}) ==
	      "(a = 1 OR b = 2) AND c = 3 AND (d = 4 OR e = 5) ORDER BY key");
	CHECK(BuildJql(SplitJql(""), {"c = 3", "d = 4"}) == "c = 3 AND d = 4");
}

TEST_CASE("a quoted value reads back as itself and never ends early", "[jql][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	for (int i = 0; i < FuzzRounds(20000); i++) {
		auto value = rng.Text(NASTY, 12);
		auto literal = Quoted(value);
		size_t pos = 0;
		std::string back;
		INFO(literal);
		REQUIRE(ReadLiteral(literal, pos, back));
		REQUIRE(back == value);
		REQUIRE(pos == literal.size());
	}
}

TEST_CASE("random bytes are quoted only when they are clean UTF-8", "[jql][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	for (int i = 0; i < FuzzRounds(20000); i++) {
		std::string value, out;
		for (int n = rng.Int(0, 6); n > 0; n--) {
			value += static_cast<char>(rng.Int(0, 255));
		}
		if (QuoteJql(value, out)) {
			for (unsigned char c : out) {
				REQUIRE((c >= 0x20 && c != 0x7f));
			}
			size_t pos = 0;
			std::string back;
			REQUIRE(ReadLiteral(out, pos, back));
			REQUIRE(back == value);
		}
	}
}

TEST_CASE("an accepted user query stays inside the parentheses it is put in", "[jql][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	int accepted = 0;
	for (int i = 0; i < FuzzRounds(20000); i++) {
		auto parts = SplitJql(rng.Text(NASTY, 14));
		if (!parts.error.empty()) {
			continue;
		}
		accepted++;
		int depth = 0;
		for (size_t pos = 0; pos < parts.where.size();) {
			char c = parts.where[pos];
			if (c == '"' || c == '\'') {
				std::string ignored;
				auto from = pos + 1;
				// skip the literal with the simplest rule: a backslash protects the next byte
				for (pos = from; parts.where[pos] != c; pos++) {
					pos += parts.where[pos] == '\\';
					REQUIRE(pos < parts.where.size());
				}
			}
			depth += c == '(' ? 1 : c == ')' ? -1 : 0;
			REQUIRE(depth >= 0);
			pos++;
		}
		REQUIRE(depth == 0);
	}
	CHECK(accepted > 100);
}
