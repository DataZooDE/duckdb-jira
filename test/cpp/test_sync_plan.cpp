#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <functional>
#include <limits>
#include <stdexcept>

#include "jira_sync_plan.hpp"
#include "jira_time.hpp"

using namespace duckdb::jira;

namespace {

const std::string TARGET = "lake.main.issues";
const int64_t SECOND = 1000000, DAY = 86400 * SECOND;

int64_t At(const std::string &text) {
	int64_t micros;
	REQUIRE(ParseTimestamp(text, micros));
	return micros;
}

} // namespace

// The clock and the watermark

TEST_CASE("the Date header is read to the second", "[sync]") {
	int64_t time = 0;
	REQUIRE(ParseHttpDate("Tue, 05 Jan 2027 09:30:45 GMT", time));
	CHECK(time == At("2027-01-05T09:30:45Z"));
	REQUIRE(ParseHttpDate("Thu, 01 Jan 1970 00:00:00 GMT", time));
	CHECK(time == 0);
	REQUIRE(ParseHttpDate("Wed, 31 Dec 1969 23:59:59 GMT", time));
	CHECK(time == -SECOND);
	REQUIRE(ParseHttpDate("Tue, 29 Feb 2028 23:59:59 GMT", time));
	CHECK(time == At("2028-02-29T23:59:59Z"));

	const char *const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
	const char *const days[] = {"Fri", "Mon", "Mon", "Thu", "Sat", "Tue", "Thu", "Sun", "Wed", "Fri", "Mon", "Wed"};
	for (int i = 0; i < 12; i++) { // the first of each month of 2027
		const std::string number = std::string(i < 9 ? "0" : "") + std::to_string(i + 1);
		CAPTURE(months[i]);
		CHECK(ParseHttpDate(std::string(days[i]) + ", 01 " + months[i] + " 2027 00:00:00 GMT", time));
		CHECK(time == At("2027-" + number + "-01T00:00:00Z"));
	}
}

TEST_CASE("a Date header that is anything else is no clock", "[sync]") {
	for (std::string text : {
	         "",
	         "GMT",
	         "Tue, 05 Jan 2027 09:30:45",
	         "Tue, 05 Jan 2027 09:30:45 ",
	         "Tue, 05 Jan 2027 09:30:45 UTC",
	         "Tue, 05 Jan 2027 09:30:45 gmt",
	         "Tue, 05 Jan 2027 09:30:45 GMT ",
	         " Tue, 05 Jan 2027 09:30:45 GMT",
	         "Tue, 05 Jan 2027 09:30:45 GMT+1",
	         "Tue, 05 Jan 2027 09:30:45 +0100",
	         "Tue, 5 Jan 2027 09:30:45 GMT",
	         "Tue,  5 Jan 2027 09:30:45 GMT",
	         "Tue; 05 Jan 2027 09:30:45 GMT",
	         "Tue, 05-Jan-2027 09:30:45 GMT",
	         "Tue, 05 Jan 2027 09-30-45 GMT",
	         "Tue, 05 Jan 2027T09:30:45 GMT",
	         "Tue, 05 jan 2027 09:30:45 GMT",
	         "Tue, 05 Foo 2027 09:30:45 GMT",
	         "Tue, 05 anF 2027 09:30:45 GMT", // across two names
	         "Tue, 05 Jan 2027 24:00:00 GMT",
	         "Tue, 05 Jan 2027 09:60:45 GMT",
	         "Tue, 05 Jan 2027 09:30:60 GMT",
	         "Tue, 05 Jan 2027 -9:30:45 GMT",
	         "Tue, 00 Jan 2027 09:30:45 GMT",
	         "Sun, 32 Jan 2027 09:30:45 GMT",
	         "Mon, 29 Feb 2027 09:30:45 GMT",
	         "Sat, 01 Jan 0000 00:00:00 GMT",
	         "Mon, 05 Jan 2027 09:30:45 GMT", // it was a Tuesday
	         "Foo, 05 Jan 2027 09:30:45 GMT",
	         "Tuesday, 05-Jan-27 09:30:45 GMT", // the two old forms of RFC 9110
	         "Tue Jan  5 09:30:45 2027",
	         "2027-01-05T09:30:45Z",
	     }) {
		int64_t time = 42;
		CAPTURE(text);
		CHECK_FALSE(ParseHttpDate(text, time));
		CHECK(time == 42);
	}
}

TEST_CASE("the watermark is the newest that was read, not after Jira's clock, never lower than before", "[sync]") {
	const auto before = At("2027-01-04T02:00:00Z"), started = At("2027-01-05T02:00:00Z");
	const auto between = At("2027-01-04T17:00:00Z"), older = At("2027-01-04T01:30:00Z");
	const auto in_2030 = At("2030-01-01T00:00:00Z"), behind = At("2027-01-03T00:00:00Z");

	CHECK(NextWatermark(NO_TIME, between, started) == between); // the first run
	CHECK(NextWatermark(before, between, started) == between);
	CHECK(NextWatermark(before, started, started) == started);
	CHECK(NextWatermark(before, started + 1, started) == started); // changed while the run was reading
	CHECK(NextWatermark(before, older, started) == before);        // from the overlap

	CHECK(NextWatermark(before, in_2030, started) == started);
	CHECK(NextWatermark(NO_TIME, in_2030, started) == started);

	// nothing was read: the time of the run proves nothing, as the search can be behind
	CHECK(NextWatermark(before, NO_TIME, started) == before);
	CHECK(NextWatermark(NO_TIME, NO_TIME, started) == NO_TIME);

	// a clock behind the old watermark
	CHECK(NextWatermark(before, between, behind) == before);
	CHECK(NextWatermark(before, in_2030, behind) == before);
	CHECK(NextWatermark(before, NO_TIME, behind) == before);
	CHECK(NextWatermark(NO_TIME, between, behind) == behind);
}

// The kind of run

namespace {

const int64_t NOW = 1800000000LL * SECOND;

std::string Text(const RunKind &kind) {
	return std::string(kind.full ? "full " : "") + (kind.refresh ? "refresh " : "") + (kind.compare ? "compare " : "") +
	       "|" + kind.note;
}

//! A mirror of 40 rows; everything was read and compared at `last`.
std::string KindAt(const SyncOptions &options, int64_t last, int64_t rows_now = 40,
                   const std::vector<std::string> &added = {}) {
	const MirrorState state = {last, last, last, 40};
	return Text(KindOfRun(options, &state, rows_now, added, NOW, TARGET));
}

} // namespace

TEST_CASE("a run is full without a state, without a target, or if asked for", "[sync]") {
	SyncOptions options;
	const MirrorState state = {NOW - DAY, NOW - DAY, NOW - DAY, 40};
	CHECK(Text(KindOfRun(options, nullptr, -1, {}, NOW, TARGET)) == "full |");
	CHECK(Text(KindOfRun(options, nullptr, 40, {"a"}, NOW, TARGET)) == "full |");
	CHECK(Text(KindOfRun(options, &state, -1, {"a"}, NOW, TARGET)) == "full |");
	options.full = true;
	CHECK(Text(KindOfRun(options, &state, 38, {"a"}, NOW, TARGET)) == "full |"); // more than a refresh
}

TEST_CASE("everything is read again when the time has come", "[sync]") {
	SyncOptions options; // 7 days
	CHECK(KindAt(options, NOW - DAY) == "compare |");
	CHECK(KindAt(options, NOW - 7 * DAY + 1) == "compare |");
	CHECK(KindAt(options, NOW - 7 * DAY) == "refresh compare |");
	CHECK(KindAt(options, NO_TIME) == "refresh compare |"); // never yet

	options.refresh_every = 0;
	CHECK(KindAt(options, NOW) == "refresh compare |");
	CHECK(KindAt(options, NOW + SECOND) == "refresh compare |");

	options.refresh_scheduled = false;
	CHECK(KindAt(options, NOW - 1000 * DAY) == "compare |");
	CHECK(KindAt(options, NO_TIME) == "compare |");
}

TEST_CASE("a month is 30 days, and a span without end does not overflow", "[sync]") {
	SyncOptions options;
	options.refresh_every = 30 * DAY; // INTERVAL 1 MONTH
	CHECK(KindAt(options, NOW - 30 * DAY + 1) == "compare |");
	CHECK(KindAt(options, NOW - 30 * DAY) == "refresh compare |");
	options.refresh_every = options.reconcile_every = 9000000000000000000LL; // the most that jira_sync.cpp makes of it
	CHECK(KindAt(options, NOW - 1000 * DAY) == "|");
	CHECK(KindAt(options, NOW + 1000 * DAY) == "|");
	CHECK(KindAt(options, NO_TIME) == "refresh compare |");
	CHECK(KindAt(options, NO_TIME + 1) == "refresh compare |");
	CHECK(KindAt(options, std::numeric_limits<int64_t>::max()) == "refresh compare |");
}

TEST_CASE("a last time in the future does not switch the refresh off", "[sync]") {
	SyncOptions options;
	options.reconcile_every = DAY;
	CHECK(KindAt(options, NOW + 5 * SECOND) == "|"); // another server of Jira
	CHECK(KindAt(options, NOW + DAY) == "compare |");
	CHECK(KindAt(options, NOW + 1000 * DAY) == "refresh compare |");
}

TEST_CASE("the ids are compared as often as the options say", "[sync]") {
	SyncOptions options; // each time
	CHECK(KindAt(options, NOW) == "compare |");
	options.reconcile_every = 2 * DAY;
	CHECK(KindAt(options, NOW - 2 * DAY + 1) == "|");
	CHECK(KindAt(options, NOW - 2 * DAY) == "compare |");
	options.reconcile_scheduled = false; // only with a refresh
	CHECK(KindAt(options, NOW - 6 * DAY) == "|");
	CHECK(KindAt(options, NOW - 7 * DAY) == "refresh compare |");

	options = SyncOptions();
	options.deletes = "none"; // the same: a refresh still finds what left the query
	CHECK(KindAt(options, NOW - 6 * DAY) == "|");
	CHECK(KindAt(options, NOW - 7 * DAY) == "refresh compare |");
	options.deletes = "None"; // CheckOptions takes it
	CHECK(KindAt(options, NOW - 6 * DAY) == "|");

	// the two times are apart
	const MirrorState state = {NOW, NOW - DAY, NOW - 3 * DAY, 40};
	options = SyncOptions();
	options.reconcile_every = 2 * DAY;
	CHECK(Text(KindOfRun(options, &state, 40, {}, NOW, TARGET)) == "|");
	options.refresh_every = 3 * DAY;
	CHECK(Text(KindOfRun(options, &state, 40, {}, NOW, TARGET)) == "refresh compare |");
}

TEST_CASE("a new column or a target that was changed is a refresh with a note", "[sync]") {
	SyncOptions options;
	const std::string rows = "lake.main.issues had 38 rows, not the 40 of the last run: everything was read again";
	CHECK(KindAt(options, NOW, 40, {"root_cause"}) == "refresh compare |added root_cause: everything was read again");
	CHECK(KindAt(options, NOW, 40, {"root_cause", "team"}) ==
	      "refresh compare |added root_cause, team: everything was read again");
	CHECK(KindAt(options, NOW, 38) == "refresh compare |" + rows);
	CHECK(KindAt(options, NOW, 38, {"team"}) == "refresh compare |added team: everything was read again; " + rows);
	CHECK(KindAt(options, NOW, 41) ==
	      "refresh compare |lake.main.issues had 41 rows, not the 40 of the last run: everything was read again");
	CHECK(KindAt(options, NOW, 1) ==
	      "refresh compare |lake.main.issues had 1 row, not the 40 of the last run: everything was read again");
	CHECK(KindAt(options, NOW, 0) ==
	      "refresh compare |lake.main.issues had 0 rows, not the 40 of the last run: everything was read again");

	// also if nothing is scheduled
	options.refresh_scheduled = options.reconcile_scheduled = false;
	options.deletes = "none";
	CHECK(KindAt(options, NOW, 38) == "refresh compare |" + rows);
	// it was due anyway
	CHECK(KindAt(SyncOptions(), NOW - 7 * DAY, 38, {"team"}) == "refresh compare |");
}
