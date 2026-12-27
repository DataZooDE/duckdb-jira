#include <catch2/catch_test_macros.hpp>
#include "jira_error.hpp"
#include "random_input.hpp"

using namespace duckdb::jira;

TEST_CASE("messages and field errors become one line", "[error]") {
	auto e =
	    ParseError(400, R"({"errorMessages":["The value 'Nope' does not exist for the field 'status'."],"errors":{}})");
	CHECK(e.kind == ErrorKind::BAD_REQUEST);
	CHECK(FormatError(e, "POST", "/rest/api/3/search/jql") ==
	      "Jira 400 on POST /rest/api/3/search/jql: The value 'Nope' does not exist for the field 'status'.");
	e = ParseError(
	    400, R"({"errorMessages":["First.","Second."],"errors":{"summary":"You must specify a summary of the issue.",)"
	         R"("customfield_10016":"Operation value must be a number"}})");
	REQUIRE(e.fields.size() == 2);
	CHECK(e.fields[0].first == "summary");
	CHECK(DescribeError(e, {{"customfield_10016", "Story Points"}}) ==
	      "First. Second. summary: You must specify a summary of the issue. "
	      "Story Points (customfield_10016): Operation value must be a number");
}

TEST_CASE("the id stands in brackets for custom fields only", "[error]") {
	const auto e = ParseError(400, R"({"errorMessages":[],"errors":{"issuetype":"Specify a valid issue type.",)"
	                               R"("customfield_10016":"Operation value must be a number","x":"y"}})");
	const FieldLabels labels {{"issuetype", "Issue Type"}, {"customfield_10016", "Story Points"}};
	CHECK(DescribeError(e, labels) == "Issue Type: Specify a valid issue type. "
	                                  "Story Points (customfield_10016): Operation value must be a number x: y");
}

TEST_CASE("what cannot be seen, or turns the text around, is in no error text", "[error]") {
	const std::string turned = "a\xE2\x80\xAEgpj.b"; // U+202E
	CHECK(OneLine(turned) == "a gpj.b");
	CHECK(OneLine("a\xC2\x85"
	              "b\xC2\x9B"
	              "c\xE2\x80\xA8"
	              "d\xE2\x81\xA6"
	              "e\xE2\x81\xA9") == "a b c d e"); // U+0085, U+009B, U+2028, U+2066, U+2069
	CHECK(OneLine("Gr\xC3\xBC\xC3\x9F"
	              "e\xC2\xA0\xF0\x9F\x94\xA7") == "Gr\xC3\xBC\xC3\x9F"
	                                               "e\xC2\xA0\xF0\x9F\x94\xA7");

	CHECK(Shown(turned) == "'agpj.b'");
	CHECK(Shown("evil\x1B[2J\r\n\xC2\x9B.xml") == "'evil[2J.xml'");
	CHECK(Shown("it's \xC3\xBC.xml") == "'it's \xC3\xBC.xml'");
	CHECK(Shown("") == "''");
	CHECK(Shown("a\xFFz") == "'a'"); // not UTF-8: up to there
	std::string hundred;
	for (int i = 0; i < 100; i++) {
		hundred += "\xC3\xBC";
	}
	CHECK(Shown(hundred) == "'" + hundred + "'");
	CHECK(Shown(hundred + "x") == "'" + hundred + "...'");
}

TEST_CASE("a message that Jira gives twice is shown once", "[error]") {
	auto e = ParseError(
	    400,
	    R"({"errorMessages":["Summary: Summary is required."],"errors":{"summary":"Summary is required.","x":"y"}})");
	CHECK(DescribeError(e) == "Summary: Summary is required. x: y");
}

TEST_CASE("other shapes of errors", "[error]") {
	CHECK(DescribeError(ParseError(401, R"({"code":401,"message":"Unauthorized"})")) == "Unauthorized");
	CHECK(DescribeError(ParseError(401, R"({"error":"invalid_grant","error_description":"Token expired"})")) ==
	      "invalid_grant: Token expired");
	CHECK(DescribeError(ParseError(400, R"(["You are requesting to load too many issues.",5,"Second."])")) ==
	      "You are requesting to load too many issues. Second."); // issue/bulkfetch
	CHECK(DescribeError(ParseError(413, R"({"type":"about:blank","title":"Payload Too Large","status":413,)"
	                                    R"("detail":"Maximum upload size exceeded"})")) ==
	      "Payload Too Large: Maximum upload size exceeded"); // application/problem+json
	CHECK(DescribeError(ParseError(404, R"({"title":"Not Found"})")) == "Not Found");
	CHECK(DescribeError(ParseError(404, R"({"title":7,"detail":"No such file"})")) == "No such file");
	CHECK(DescribeError(ParseError(500, "")) == "status 500 with an empty body");
	CHECK(DescribeError(ParseError(500, "{}")) == "status 500 without a message");
	CHECK(DescribeError(ParseError(400, R"({"errorMessages":[],"errors":{}})")) == "status 400 without a message");
	CHECK(DescribeError(ParseError(400, R"({"errorMessages":[5,null],"errors":{"a":{"b":1}}})")) ==
	      "status 400 without a message");
	CHECK(DescribeError(ParseError(401, "Client must be authenticated to access this resource.")) ==
	      "Client must be authenticated to access this resource.");
	auto html = ParseError(200, "\n <!DOCTYPE html><html><title>Log in</title>");
	CHECK(html.kind == ErrorKind::NOT_JSON);
	CHECK(DescribeError(html) == "expected JSON, got HTML (a wrong site address, a login page or a proxy?)");
}

TEST_CASE("the status decides the kind", "[error]") {
	auto kind = [](int status) {
		return ParseError(status, "{}").kind;
	};
	CHECK(kind(400) == ErrorKind::BAD_REQUEST);
	CHECK(kind(401) == ErrorKind::AUTH);
	CHECK(kind(403) == ErrorKind::FORBIDDEN);
	CHECK(kind(404) == ErrorKind::NOT_FOUND);
	CHECK(kind(410) == ErrorKind::GONE);
	CHECK(kind(429) == ErrorKind::RATE_LIMITED);
	CHECK(kind(500) == ErrorKind::SERVER);
	CHECK(kind(502) == ErrorKind::TRANSIENT);
	CHECK(kind(503) == ErrorKind::TRANSIENT);
	CHECK(kind(504) == ErrorKind::TRANSIENT);
	CHECK(kind(418) == ErrorKind::OTHER);
}

TEST_CASE("a long or multi-line body is cut to one readable line", "[error]") {
	std::string body;
	for (int i = 0; i < 400; i++) {
		body += "ü";
	}
	auto text = DescribeError(ParseError(500, body));
	CHECK(text.size() == 303);
	CHECK(text.substr(298) == "ü...");
	CHECK(DescribeError(ParseError(500, "a\r\n\tb\x01")) == "a b");
}

TEST_CASE("any body gives a text", "[error][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	for (int i = 0; i < FuzzRounds(5000); i++) {
		auto body = rng.Text(
		    {"{", "}", R"("errors")", R"("errorMessages")", ":", "[", "]", R"("x")", ",", "\n", "\xFF", "<", " "}, 12);
		REQUIRE_FALSE(DescribeError(ParseError(rng.Int(100, 599), body)).empty());
	}
}
