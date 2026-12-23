#include <catch2/catch_test_macros.hpp>

#include "jira_json.hpp"
#include "jira_surrogates.hpp"
#include "random_input.hpp"

using namespace duckdb::jira;

static std::string Replaced(std::string json, size_t expected) {
	CHECK(ReplaceHalfSurrogates(json) == expected);
	return json;
}

TEST_CASE("half a character becomes U+FFFD, everything else stays", "[surrogates]") {
	CHECK(Replaced("", 0).empty());
	CHECK(Replaced(R"({"a": "\ud83d\ude00 \u00e4 \n"})", 0) == R"({"a": "\ud83d\ude00 \u00e4 \n"})");
	CHECK(Replaced(R"(["\ud83d"])", 1) == R"(["\ufffd"])");
	CHECK(Replaced(R"(["\uDE00x"])", 1) == R"(["\ufffdx"])");
	CHECK(Replaced(R"(["\ud83d\n"])", 1) == R"(["\ufffd\n"])");
	CHECK(Replaced(R"(["\ud83d\u0041"])", 1) == R"(["\ufffd\u0041"])");
	CHECK(Replaced(R"(["\ud83d\ud83d\ude00"])", 1) == R"(["\ufffd\ud83d\ude00"])");
	CHECK(Replaced(R"(["\ude00\ud83d"])", 2) == R"(["\ufffd\ufffd"])");
	// a backslash and the letters ud83d
	CHECK(Replaced(R"(["\\ud83d"])", 0) == R"(["\\ud83d"])");
	CHECK(Replaced(R"(["\\\ud83d"])", 1) == R"(["\\\ufffd"])");
	// cut off, or no JSON at all: for the reader to refuse
	for (auto text : {R"(["\ud83)", R"(["\)", R"(["\ud83g"])", R"(["\u)"}) {
		CHECK(Replaced(text, 0) == text);
	}
}

TEST_CASE("what is left can always be read", "[surrogates][property]") {
	const std::vector<std::string> pieces {"\\ud83d", "\\ude00", "\\uDBFF", "\\uDC00", "\\\\",
	                                       "\\u0041", "ud83d",   "\\n",     "x"};
	Rng rng;
	for (int round = 0; round < FuzzRounds(2000); round++) {
		auto json = "[\"" + rng.Text(pieces, 8) + "\"]";
		const auto before = json;
		const auto readable = JsonRoot(ReadJson(json)) != nullptr;
		INFO(before);
		CHECK((ReplaceHalfSurrogates(json) == 0) == readable);
		CHECK(json.size() == before.size());
		CHECK(JsonRoot(ReadJson(json)) != nullptr);
	}
}
