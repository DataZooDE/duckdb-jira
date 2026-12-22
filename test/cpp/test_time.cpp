#include <catch2/catch_test_macros.hpp>
#include "jira_time.hpp"
#include "random_input.hpp"

using namespace duckdb::jira;

static int64_t Micros(const std::string &text) {
	int64_t v = 0;
	INFO(text);
	REQUIRE(ParseTimestamp(text, v));
	return v;
}

TEST_CASE("timestamps with offsets are instants in UTC", "[time]") {
	CHECK(Micros("1970-01-01T00:00:00.000+0000") == 0);
	CHECK(Micros("2026-01-05T10:30:45.123+0100") == 1767605445123000);
	CHECK(Micros("2026-01-05T10:30:45.123+01:00") == 1767605445123000);
	CHECK(Micros("2026-01-05T09:30:45.123Z") == 1767605445123000);
	CHECK(Micros("2026-01-05T09:30:45Z") == 1767605445000000);
	CHECK(Micros("2026-01-05T09:30:45.123456789Z") == 1767605445123456);
	CHECK(Micros("2026-01-04T22:00:45.1-1130") == 1767605445100000);
	CHECK(Micros("2026-01-05T15:15:45.000+0545") == 1767605445000000);
	CHECK(Micros("1969-12-31T23:59:59.999+0000") == -1000);
	CHECK(Micros("2024-02-29T00:00:00.000+0000") == 1709164800000000);
}

TEST_CASE("texts that are no instant are refused", "[time]") {
	int64_t v;
	for (auto text :
	     {"", "2026-01-05", "2026-01-05T10:30:45.123", "2026-01-05T10:30:45.123+01", "2026-02-29T00:00:00Z",
	      "2026-13-01T00:00:00Z", "2026-00-01T00:00:00Z", "2026-01-32T00:00:00Z", "2026-01-05T24:00:00Z",
	      "2026-01-05T10:60:00Z", "2026-01-05T10:30:61Z", "2026-01-05T10:30:45.Z", "2026-01-05T10:30:45Zx",
	      "2026-01-05T10:30:45+2500", "2026-1-05T10:30:45Z", "0000-01-05T10:30:45Z", "-026-01-05T10:30:45Z"}) {
		INFO(text);
		CHECK_FALSE(ParseTimestamp(text, v));
	}
}

TEST_CASE("dates", "[time]") {
	int32_t d = -1;
	CHECK((ParseDate("1970-01-01", d) && d == 0));
	CHECK((ParseDate("2026-01-05", d) && d == 20458));
	CHECK((ParseDate("1969-12-31", d) && d == -1));
	CHECK_FALSE(ParseDate("2026-02-30", d));
	CHECK_FALSE(ParseDate("2026-01-05T00:00:00Z", d));
	std::string s;
	CHECK((FormatDate(20458, s) && s == "2026-01-05"));
	CHECK((FormatDate(-719162, s) && s == "0001-01-01"));
	CHECK_FALSE(FormatDate(-719163, s));
	CHECK((FormatDate(2932896, s) && s == "9999-12-31"));
	CHECK_FALSE(FormatDate(2932897, s));
	CHECK_FALSE(FormatDate(INT64_MAX, s));
}

TEST_CASE("times are written as Jira reads them", "[time]") {
	std::string s;
	CHECK((FormatTimestamp(1767605445123456, s) && s == "2026-01-05T09:30:45.123+0000"));
	CHECK((FormatTimestamp(-1, s) && s == "1969-12-31T23:59:59.999+0000"));
	CHECK_FALSE(FormatTimestamp(INT64_MAX, s)); // DuckDB's infinity
	CHECK_FALSE(FormatTimestamp(-INT64_MAX, s));
	CHECK((FormatJqlMinute(1767605445 / 60, s) && s == "2026-01-05 09:30"));
	CHECK((FormatJqlMinute(-1, s) && s == "1969-12-31 23:59"));
	CHECK(FloorDiv(-1, 60) == -1);
	CHECK(FloorDiv(-60, 60) == -1);
	CHECK(FloorDiv(59, 60) == 0);
}

TEST_CASE("every date and instant reads back as itself", "[time][property]") {
	Rng rng;
	INFO("seed " << FuzzSeed());
	for (int i = 0; i < FuzzRounds(20000); i++) {
		int32_t days = rng.Int(-719162, 2932896), days_back;
		std::string s;
		REQUIRE((FormatDate(days, s) && ParseDate(s, days_back)));
		REQUIRE(days_back == days);
		int64_t millis = int64_t(days) * 86400000 + rng.Int(0, 86399999), back;
		REQUIRE((FormatTimestamp(millis * 1000, s) && ParseTimestamp(s, back)));
		REQUIRE(back == millis * 1000);
	}
}
