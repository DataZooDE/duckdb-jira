#include <catch2/catch_test_macros.hpp>
#include "jira_bulk_create.hpp"
#include "random_input.hpp"

using namespace duckdb::jira;
using Outcome = CreateOutcome;

static std::string Issue(int id) {
	return R"({"id":")" + std::to_string(id) + R"(","key":"SUP-)" + std::to_string(id) + R"(","self":"x"})";
}

static std::string Failure(int element, const std::string &message) {
	return R"({"status":400,"elementErrors":{"errorMessages":[],"errors":{"summary":")" + message +
	       R"("}},"failedElementNumber":)" + std::to_string(element) + "}";
}

static bool All(const std::vector<CreateResult> &results, Outcome outcome, const std::string &message) {
	for (auto &r : results) {
		if (r.outcome != outcome || r.message != message || !r.key.empty()) {
			return false;
		}
	}
	return true;
}

TEST_CASE("rows are cut into batches of 50", "[bulk]") {
	CHECK(CreateBatches(0).empty());
	auto b = CreateBatches(50);
	REQUIRE(b.size() == 1);
	CHECK((b[0].first == 0 && b[0].count == 50));
	b = CreateBatches(101);
	REQUIRE(b.size() == 3);
	CHECK((b[1].first == 50 && b[1].count == 50));
	CHECK((b[2].first == 100 && b[2].count == 1));
}

TEST_CASE("the created issues belong to the rows that did not fail, in order", "[bulk]") {
	auto r = ParseBulkCreate(4, 201,
	                         R"({"issues":[)" + Issue(7) + "," + Issue(8) + R"(],"errors":[)" + Failure(2, "too long") +
	                             "," + Failure(0, "missing") + "]}");
	REQUIRE(r.size() == 4);
	CHECK((r[0].outcome == Outcome::REJECTED && r[0].message == "summary: missing" && r[0].http_status == 400));
	CHECK((r[1].outcome == Outcome::CREATED && r[1].key == "SUP-7" && r[1].id == "7" && r[1].message.empty()));
	CHECK((r[2].outcome == Outcome::REJECTED && r[2].message == "summary: too long"));
	CHECK((r[3].outcome == Outcome::CREATED && r[3].key == "SUP-8"));
}

TEST_CASE("a 400 names every row, or refuses the request as a whole", "[bulk]") {
	auto r = ParseBulkCreate(2, 400, R"({"issues":[],"errors":[)" + Failure(0, "a") + "," + Failure(1, "b") + "]}");
	CHECK((r[0].outcome == Outcome::REJECTED && r[0].message == "summary: a"));
	CHECK((r[1].outcome == Outcome::REJECTED && r[1].message == "summary: b"));
	CHECK(All(ParseBulkCreate(2, 400, R"({"errorMessages":["Too many issues"],"errors":{}})"), Outcome::REJECTED,
	          "Too many issues"));
}

TEST_CASE("only Jira's own refusal says that nothing was created", "[bulk]") {
	const std::string refusal = R"({"errorMessages":["No"],"errors":{}})";
	for (int status : {400, 403, 404, 409, 413, 422}) {
		INFO(status);
		CHECK(IsRefusal(status, refusal));
		CHECK(IsRefusal(status, R"({"errors":{"summary":"No"}})"));
		CHECK(All(ParseBulkCreate(2, status, refusal), Outcome::REJECTED, "No"));
		for (std::string other : {"", "{}", "[]", "<html>No</html>", "No", R"({"message":"No"})",
		                          R"({"errorMessages":[],"errors":{}})", R"({"errorMessages":["No"])"}) {
			INFO(other);
			CHECK_FALSE(IsRefusal(status, other));
			CHECK(ParseBulkCreate(1, status, other)[0].outcome == Outcome::UNKNOWN);
		}
	}
	// a gateway that gave up while Jira goes on, and what the flush settles before it comes here
	for (int status : {200, 201, 204, 302, 401, 405, 408, 425, 429, 499, 500, 503}) {
		INFO(status);
		CHECK_FALSE(IsRefusal(status, refusal));
		CHECK(ParseBulkCreate(1, status, refusal)[0].outcome == Outcome::UNKNOWN);
		if (status != 200 && status != 201) {
			CHECK(ParseBulkCreate(1, status, R"({"issues":[],"errors":[)" + Failure(0, "a") + "]}")[0].outcome ==
			      Outcome::UNKNOWN);
			CHECK(ParseBulkCreate(1, status, R"({"issues":[)" + Issue(1) + R"(],"errors":[]})")[0].outcome ==
			      Outcome::UNKNOWN);
		}
	}
}

TEST_CASE("without a trustworthy answer the outcome is unknown", "[bulk]") {
	CHECK(All(ParseBulkCreate(2, 0, ""), Outcome::UNKNOWN, "no answer arrived"));
	CHECK(All(ParseBulkCreate(2, 503, "{}"), Outcome::UNKNOWN, "status 503 without a message"));
	const std::string odd = "the answer does not name one result per row";
	CHECK(All(ParseBulkCreate(2, 201, R"({"issues":[{"id":"1")"), Outcome::UNKNOWN, odd)); // cut off
	CHECK(All(ParseBulkCreate(2, 201, R"({"issues":[)" + Issue(1) + R"(],"errors":[]})"), Outcome::UNKNOWN, odd));
	CHECK(All(ParseBulkCreate(1, 201, R"({"issues":[)" + Issue(1) + "," + Issue(2) + R"(],"errors":[]})"),
	          Outcome::UNKNOWN, odd));
	CHECK(All(ParseBulkCreate(2, 201, R"({"issues":[)" + Issue(1) + R"(],"errors":[)" + Failure(2, "x") + "]}"),
	          Outcome::UNKNOWN, odd));
	CHECK(All(ParseBulkCreate(2, 201, R"({"issues":[)" + Issue(1) + R"(],"errors":[)" + Failure(-1, "x") + "]}"),
	          Outcome::UNKNOWN, odd));
	CHECK(All(ParseBulkCreate(3, 201,
	                          R"({"issues":[)" + Issue(1) + R"(],"errors":[)" + Failure(1, "x") + "," +
	                              Failure(1, "x") + "]}"),
	          Outcome::UNKNOWN, odd));
	CHECK(All(ParseBulkCreate(1, 201, R"({"issues":[{"id":"1"}],"errors":[]})"), Outcome::UNKNOWN, odd));
	CHECK(All(ParseBulkCreate(1, 201, R"({"issues":[],"errors":[{"status":400}]})"), Outcome::UNKNOWN, odd));
}

TEST_CASE("a server error for one row leaves its outcome open", "[bulk]") {
	auto r = ParseBulkCreate(2, 201,
	                         R"({"issues":[)" + Issue(1) +
	                             R"(],"errors":[{"status":500,"failedElementNumber":0,"elementErrors":{}}]})");
	CHECK((r[0].outcome == Outcome::UNKNOWN && r[0].message == "status 500 without a message"));
	CHECK(r[1].outcome == Outcome::CREATED);
	for (std::string status : {"408", "0", "\"400\"", "200"}) {
		INFO(status);
		r = ParseBulkCreate(1, 201, R"({"issues":[],"errors":[{"status":)" + status + R"(,"failedElementNumber":0}]})");
		CHECK(r[0].outcome == Outcome::UNKNOWN);
	}
}

TEST_CASE("an id that is none, or there twice, is no answer", "[bulk]") {
	const std::string odd = "the answer does not name one result per row";
	CHECK(All(ParseBulkCreate(2, 201, R"({"issues":[)" + Issue(1) + "," + Issue(1) + R"(],"errors":[]})"),
	          Outcome::UNKNOWN, odd));
	CHECK(
	    All(ParseBulkCreate(1, 201, R"({"issues":[{"id":"1/2","key":"SUP-1"}],"errors":[]})"), Outcome::UNKNOWN, odd));
}

TEST_CASE("every row gets its own answer back", "[bulk][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	for (int round = 0; round < FuzzRounds(500); round++) {
		const int rows = rng.Int(1, 50);
		std::vector<bool> fails;
		std::string issues, errors;
		for (int i = 0; i < rows; i++) {
			fails.push_back(rng.Int(0, 2) == 0);
			auto &list = fails.back() ? errors : issues;
			list += (list.empty() ? "" : ",") + (fails.back() ? Failure(i, "row" + std::to_string(i)) : Issue(i + 1));
		}
		auto r = ParseBulkCreate(rows, 201, R"({"issues":[)" + issues + R"(],"errors":[)" + errors + "]}");
		REQUIRE(r.size() == static_cast<size_t>(rows));
		for (int i = 0; i < rows; i++) {
			REQUIRE(r[i].outcome == (fails[i] ? Outcome::REJECTED : Outcome::CREATED));
			REQUIRE((fails[i] ? r[i].message == "summary: row" + std::to_string(i) : r[i].id == std::to_string(i + 1)));
		}
	}
}
