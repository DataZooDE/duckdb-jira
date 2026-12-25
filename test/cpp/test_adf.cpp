#include <catch2/catch_test_macros.hpp>
#include "jira_adf.hpp"
#include "random_input.hpp"

using namespace duckdb::jira;

namespace {

std::string Doc(const std::string &content) {
	return R"({"type":"doc","version":1,"content":[)" + content + "]}";
}

std::string Text(const std::string &content) {
	std::string out;
	INFO(content);
	REQUIRE(AdfToText(Doc(content), out));
	return out;
}

std::string Para(const std::string &text) {
	return R"({"type":"paragraph","content":[{"type":"text","text":")" + text + "\"}]}";
}

std::string Node(const std::string &type, const std::string &content) {
	return R"({"type":")" + type + R"(","content":[)" + content + "]}";
}

std::string Adf(const std::string &text) {
	std::string out;
	REQUIRE(TextToAdf(text, out));
	return out;
}

} // namespace

TEST_CASE("paragraphs, headings and line breaks", "[adf]") {
	CHECK(Text("") == "");
	CHECK(Text(Para("Pumpe läuft heiß 🔥")) == "Pumpe läuft heiß 🔥");
	CHECK(Text(R"({"type":"heading","attrs":{"level":2},"content":[{"type":"text","text":"Steps"}]},)" + Para("one")) ==
	      "Steps\n\none");
	CHECK(Text(Node("paragraph", R"({"type":"text","text":"a"},{"type":"hardBreak"},{"type":"text","text":"b"})")) ==
	      "a\nb");
	CHECK(Text(R"({"type":"paragraph"},)" + Para("b")) == "\n\nb");
	CHECK(Text(Para("a") + R"(,{"type":"rule"},)" + Para("b")) == "a\n\n---\n\nb");
}

TEST_CASE("lists", "[adf]") {
	auto nested = Node("bulletList", Node("listItem", Para("inner")));
	CHECK(Text(Node("bulletList", Node("listItem", Para("a")) + "," + Node("listItem", Para("b") + "," + nested))) ==
	      "- a\n- b\n  - inner");
	CHECK(Text(R"({"type":"orderedList","attrs":{"order":9},"content":[)" + Node("listItem", Para("nine")) + "," +
	           Node("listItem", Para("ten") + "," + Para("more")) + "]}") == "9. nine\n10. ten\n    more");
	CHECK(
	    Text(
	        R"({"type":"taskList","content":[{"type":"taskItem","attrs":{"state":"DONE"},"content":[{"type":"text","text":"a"}]},)"
	        R"({"type":"taskItem","attrs":{"state":"TODO"},"content":[{"type":"text","text":"b"}]}]})") ==
	    "[x] a\n[ ] b");
}

TEST_CASE("tables, panels, quotes and code", "[adf]") {
	auto row = [](const std::string &a, const std::string &b) {
		return Node("tableRow", Node("tableHeader", Para(a)) + "," + Node("tableCell", Para(b)));
	};
	CHECK(Text(Node("table", row("Batch", "4711") + "," + row("Rate", "3 %"))) == "Batch\t4711\nRate\t3 %");
	CHECK(Text(Node("panel", Para("careful"))) == "careful");
	CHECK(Text(Node("blockquote", Para("a") + "," + Para("b"))) == "a\n\nb");
	CHECK(
	    Text(
	        R"({"type":"codeBlock","attrs":{"language":"sql"},"content":[{"type":"text","text":"SELECT 1;\n  -- x"}]})") ==
	    "SELECT 1;\n  -- x");
	CHECK(Text(R"({"type":"expand","attrs":{"title":"Log"},"content":[)" + Para("line") + "]}") == "Log\n\nline");
}

TEST_CASE("inline nodes", "[adf]") {
	auto inline_text = [](const std::string &node) {
		return Text(Node("paragraph", node));
	};
	CHECK(inline_text(R"({"type":"mention","attrs":{"id":"5b10","text":"@Mara Lindqvist"}})") == "@Mara Lindqvist");
	CHECK(inline_text(R"({"type":"mention","attrs":{"id":"5b10"}})") == "@5b10");
	CHECK(inline_text(R"({"type":"emoji","attrs":{"shortName":":fire:","text":"🔥"}})") == "🔥");
	CHECK(inline_text(R"({"type":"emoji","attrs":{"shortName":":partyparrot:"}})") == ":partyparrot:");
	CHECK(inline_text(R"({"type":"date","attrs":{"timestamp":"1767571200000"}})") == "2026-01-05");
	CHECK(inline_text(R"({"type":"date","attrs":{"timestamp":"soon"}})") == "soon");
	CHECK(inline_text(R"({"type":"status","attrs":{"text":"BLOCKED","color":"red"}})") == "BLOCKED");
	CHECK(inline_text(R"({"type":"inlineCard","attrs":{"url":"https://example.com/a"}})") == "https://example.com/a");
	CHECK(Text(R"({"type":"mediaSingle","content":[{"type":"media","attrs":{"id":"x","alt":"photo.jpg"}}]})") ==
	      "photo.jpg");
}

TEST_CASE("a link shows its address when its text does not", "[adf]") {
	auto link = [](const std::string &text) {
		return Node("paragraph",
		            R"({"type":"text","text":")" + text +
		                R"(","marks":[{"type":"strong"},{"type":"link","attrs":{"href":"https://example.com/a"}}]})");
	};
	CHECK(Text(link("manual")) == "manual (https://example.com/a)");
	CHECK(Text(link("https://example.com/a")) == "https://example.com/a");
}

TEST_CASE("unknown nodes give the text inside them", "[adf]") {
	CHECK(Text(Node("somethingNew", Para("a") + "," + Para("b"))) == "a\n\nb");
	CHECK(Text(R"({"type":"somethingNew"})") == "");
	CHECK(Text(Para("a") + R"(,{"type":"extension"},)" + Para("b")) == "a\n\nb");
}

TEST_CASE("values that are no document", "[adf]") {
	std::string out;
	CHECK((AdfToText(R"("plain \"old\" text")", out) && out == "plain \"old\" text"));
	for (auto bad : {"", "{", "null", "[]", "5", R"({"type":"paragraph"})", R"({"content":[]})"}) {
		INFO(bad);
		CHECK_FALSE(AdfToText(bad, out));
	}
}

TEST_CASE("absurd nesting is refused, not a crash", "[adf]") {
	std::string open, close, out;
	const auto nest = [&](const std::vector<std::string> &types, int times) {
		open = close = "";
		for (int i = 0; i < times; i++) {
			for (auto &type : types) {
				open += R"({"type":")" + type + R"(","content":[)";
				close += "]}";
			}
		}
		return Doc(open + Para("deep") + close);
	};
	// every way from a node to the ones inside it
	const std::vector<std::vector<std::string>> ways {{"blockquote"},
	                                                  {"panel"},
	                                                  {"somethingNew"},
	                                                  {"table"},
	                                                  {"tableRow"},
	                                                  {"tableCell"},
	                                                  {"table", "tableRow", "tableCell"},
	                                                  {"taskList"},
	                                                  {"taskList", "taskItem"},
	                                                  {"taskList", "bulletList"},
	                                                  {"bulletList"},
	                                                  {"bulletList", "listItem"},
	                                                  {"orderedList", "listItem"},
	                                                  {"decisionList", "decisionItem"},
	                                                  {"listItem"},
	                                                  {"expand", "taskList", "taskList"}};
	for (auto &way : ways) {
		INFO(way[0] << " " << way.back() << " " << way.size());
		CHECK_FALSE(AdfToText(nest(way, 100000), out));
		CHECK_FALSE(AdfToText(nest(way, 1000), out));
		CHECK((AdfToText(nest(way, 20), out) && out.find("deep") != std::string::npos));
	}
}

TEST_CASE("plain text becomes a document", "[adf]") {
	CHECK(Adf("") == R"({"version":1,"type":"doc","content":[]})");
	CHECK(
	    Adf("a \"b\" \\ {c}") ==
	    R"({"version":1,"type":"doc","content":[{"type":"paragraph","content":[{"type":"text","text":"a \"b\" \\ {c}"}]}]})");
	CHECK(
	    Adf("a\r\nb\n\nc") ==
	    R"({"version":1,"type":"doc","content":[{"type":"paragraph","content":[{"type":"text","text":"a"},{"type":"hardBreak"},)"
	    R"({"type":"text","text":"b"}]},{"type":"paragraph","content":[{"type":"text","text":"c"}]}]})");
	CHECK(Adf(std::string("a\0\x07\tb", 5)) ==
	      R"({"version":1,"type":"doc","content":[{"type":"paragraph","content":[{"type":"text","text":"a\tb"}]}]})");
	std::string out;
	CHECK_FALSE(TextToAdf("\xC3", out));
}

TEST_CASE("text written and read back is the same", "[adf][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	for (int i = 0; i < FuzzRounds(5000); i++) {
		auto text =
		    rng.Text({"a", " ", "\n", "\n\n", "- ", "1. ", "ü", "😀", "\"", "\\", "\t", "{", "}", "*bold*"}, 15);
		std::string back;
		REQUIRE(AdfToText(Adf(text), back));
		REQUIRE(back == text);
	}
}

TEST_CASE("any JSON is read without a crash", "[adf][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	const std::vector<std::string> pieces {"{",
	                                       "}",
	                                       "[",
	                                       "]",
	                                       ",",
	                                       R"("type":"text")",
	                                       R"("type":"paragraph")",
	                                       R"("type":"tableRow")",
	                                       R"("type":"listItem")",
	                                       R"("content":)",
	                                       R"("content":[)",
	                                       R"("text":"x")",
	                                       R"("text":5)",
	                                       R"("attrs":{"text":1})",
	                                       R"("marks":[5,{}])",
	                                       "null",
	                                       "1"};
	for (int i = 0; i < FuzzRounds(20000); i++) {
		std::string out;
		AdfToText(Doc(rng.Text(pieces, 12)), out);
	}
	const std::vector<std::string> nodes {R"({"type":"tableRow","content":[null,5,"x"]})",
	                                      R"({"type":"orderedList","content":{}})",
	                                      R"({"type":"orderedList","attrs":{"order":"x"},"content":[{}]})",
	                                      R"({"type":7})",
	                                      "7",
	                                      R"({"type":"text"})",
	                                      R"({"type":"date"})",
	                                      R"({"type":"taskItem","attrs":[]})"};
	for (auto &n : nodes) {
		std::string out;
		CHECK(AdfToText(Doc(n), out));
	}
}

TEST_CASE("plain text is what a text can replace without loss", "[adf]") {
	const std::string hard_break = R"({"type":"hardBreak"})";
	const std::string plain_text = R"({"type":"text","text":"a"})";
	for (auto &plain : {std::string("null"), std::string(""), std::string("\"a text field\""), Doc(""), Doc(Para("a")),
	                    Doc(R"({"type":"paragraph"})"), Doc(Para("a") + "," + Para("b")),
	                    Doc(Node("paragraph", plain_text + "," + hard_break + "," + plain_text)),
	                    Doc(R"({"type":"paragraph","attrs":{"localId":"1"},"content":[{"type":"text","text":"a","marks":[]}]})"),
	                    Adf("a \"b\" \\ c\n\n\nd\n")}) {
		INFO(plain);
		CHECK(IsPlainText(plain));
	}
	for (auto &rich : {
	         Doc(R"({"type":"heading","attrs":{"level":2},"content":[{"type":"text","text":"a"}]})"),
	         Doc(Node("bulletList", Node("listItem", Para("a")))),
	         Doc(Para("a") + R"(,{"type":"rule"})"),
	         Doc(Node("paragraph", R"({"type":"text","text":"a","marks":[{"type":"strong"}]})")),
	         Doc(Node("paragraph",
	                  R"({"type":"text","text":"a","marks":[{"type":"link","attrs":{"href":"https://example.com"}}]})")),
	         Doc(Node("paragraph", R"({"type":"mention","attrs":{"id":"5b","text":"@Ben"}})")),
	         Doc(Node("paragraph", R"({"type":"emoji","attrs":{"shortName":":fire:"}})")),
	         Doc(Node("paragraph", R"({"type":"inlineCard","attrs":{"url":"https://example.com"}})")),
	         Doc(R"({"type":"paragraph","marks":[{"type":"alignment","attrs":{"align":"center"}}]})"),
	         Doc(R"({"type":"paragraph","attrs":{"indent":1}})"),
	         Doc(R"({"type":"mediaSingle","content":[{"type":"media","attrs":{"id":"x"}}]})"),
	         Doc(Node("paragraph", Para("nested"))),
	         Doc(R"({"type":"paragraph","content":"a"})"),
	         Doc(R"("a")"),
	         std::string(R"({"type":"doc","content":{}})"),
	         std::string(R"({"type":"paragraph"})"),
	         std::string("{}"),
	         std::string("[]"),
	         std::string("7"),
	         std::string("{\"type\":\"doc\""),
	     }) {
		INFO(rich);
		CHECK_FALSE(IsPlainText(rich));
	}
}
