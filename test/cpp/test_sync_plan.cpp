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

// Issues that a run did not find

TEST_CASE("the fate of an issue, for every combination of the proofs", "[sync]") {
	const auto KEEP = Fate::KEEP, ARCHIVED = Fate::ARCHIVED, LEFT = Fate::LEFT, DELETED = Fate::DELETED,
	           CONTRADICTION = Fate::CONTRADICTION;
	struct Row {
		Evidence evidence; // fetched, matches, in_scope, archived
		Fate with_query, without;
	};
	const Row rows[] = {
	    // neither has it; in_scope says nothing then
	    {{false, false, false, false}, DELETED, DELETED},
	    {{false, false, true, false}, DELETED, DELETED},
	    {{false, false, false, true}, ARCHIVED, ARCHIVED},
	    {{false, false, true, true}, ARCHIVED, ARCHIVED},
	    // only the search
	    {{false, true, false, false}, CONTRADICTION, CONTRADICTION},
	    {{false, true, true, false}, CONTRADICTION, CONTRADICTION},
	    {{false, true, false, true}, CONTRADICTION, CONTRADICTION},
	    {{false, true, true, true}, CONTRADICTION, CONTRADICTION},
	    // only bulkfetch
	    {{true, false, false, false}, LEFT, LEFT},
	    {{true, false, true, false}, LEFT, CONTRADICTION}, // without a query there is nothing to leave but PROJECTS
	    {{true, false, false, true}, ARCHIVED, ARCHIVED},
	    {{true, false, true, true}, ARCHIVED, ARCHIVED},
	    // both
	    {{true, true, false, false}, KEEP, KEEP}, // came back into PROJECTS between the two requests
	    {{true, true, true, false}, KEEP, KEEP},
	    {{true, true, false, true}, ARCHIVED, ARCHIVED},
	    {{true, true, true, true}, ARCHIVED, ARCHIVED},
	};
	for (auto &row : rows) {
		const auto &e = row.evidence;
		CAPTURE(e.fetched, e.matches, e.in_scope, e.archived);
		CHECK(static_cast<int>(FateOf(e, true)) == static_cast<int>(row.with_query));
		CHECK(static_cast<int>(FateOf(e, false)) == static_cast<int>(row.without));
	}
}

TEST_CASE("the changes that Jira did not bring", "[sync]") {
	using Ids = std::vector<std::string>;
	CHECK(MissingChanges({}, {}) == Ids {});
	CHECK(MissingChanges({}, {"1"}) == Ids {});
	CHECK(MissingChanges({"1", "2"}, {"3", "2", "1"}) == Ids {});
	CHECK(MissingChanges({"9", "10", "2"}, {"10", "11"}) == Ids {"9", "2"});
	CHECK(MissingChanges({"1", "2"}, {}) == Ids {"1", "2"});
	// a change of three fields is three rows; as many ids as before do not mean the same ones
	CHECK(MissingChanges({"1", "1", "1", "2", "2"}, {"2", "3", "3", "3"}) == Ids {"1"});
}

namespace {

std::string Consent(const Losses &losses, const SyncOptions &options = SyncOptions()) {
	try {
		CheckLosses(losses, options, TARGET, "j");
	} catch (std::invalid_argument &e) {
		return e.what();
	}
	return "allowed";
}

SyncOptions Limit(int64_t max_delete) {
	SyncOptions options;
	options.limited = true;
	options.max_delete = max_delete;
	return options;
}

bool IsAllowed(size_t covered, size_t gone, const SyncOptions &options = SyncOptions()) {
	return Consent({covered, {{"DEV", gone}}, {}, 0}, options) == "allowed";
}

} // namespace

TEST_CASE("a run removes max(5 %, 20) issues by itself", "[sync]") {
	struct Row {
		size_t covered, most;
	};
	for (auto row : {Row {21, 20}, Row {40, 20}, Row {399, 20}, Row {400, 20}, Row {419, 20}, Row {420, 21},
	                 Row {439, 21}, Row {440, 22}, Row {100000, 5000}, Row {100019, 5000}, Row {100020, 5001}}) {
		CAPTURE(row.covered);
		CHECK(IsAllowed(row.covered, 0));
		CHECK(IsAllowed(row.covered, 1));
		CHECK(IsAllowed(row.covered, row.most));
		CHECK_FALSE(IsAllowed(row.covered, row.most + 1));
	}
	CHECK(IsAllowed(0, 0));
}

TEST_CASE("never all issues, however few", "[sync]") {
	SyncOptions accept;
	accept.accept_empty = true;
	for (size_t covered : {1, 2, 10, 19, 20}) {
		CAPTURE(covered);
		CHECK(IsAllowed(covered, covered - 1));
		CHECK_FALSE(IsAllowed(covered, covered));
		CHECK_FALSE(IsAllowed(covered, covered, Limit(1000)));
		CHECK(IsAllowed(covered, covered, accept));
	}
	CHECK(Consent({40, {{"DEV", 30}, {"SUP", 10}}, {}, 0}, Limit(1000)) ==
	      "all 40 issues in lake.main.issues are gone from Jira: deleted, or hidden from the user of secret 'j'. If "
	      "they were deleted: accept_empty := true");
	CHECK(Consent({1, {{"DEV", 1}}, {}, 0}) ==
	      "the only issue in lake.main.issues is gone from Jira: deleted, or hidden from the user of secret 'j'. If it "
	      "was deleted: accept_empty := true");

	// it is enough, as the text says, but only if they are all gone
	CHECK(IsAllowed(40, 40, accept));
	CHECK(IsAllowed(1000, 1000, accept));
	CHECK_FALSE(IsAllowed(40, 21, accept));
	CHECK_FALSE(IsAllowed(1000, 999, accept));
}

TEST_CASE("max_delete takes the place of the limit", "[sync]") {
	CHECK(IsAllowed(400, 31, Limit(31)));
	CHECK_FALSE(IsAllowed(400, 32, Limit(31)));
	CHECK(IsAllowed(400, 5, Limit(5))); // lower than the limit too
	CHECK_FALSE(IsAllowed(400, 6, Limit(5)));
	CHECK(IsAllowed(400, 0, Limit(0)));
	CHECK_FALSE(IsAllowed(400, 1, Limit(0)));
	CHECK_FALSE(IsAllowed(400, 1, Limit(-1))); // CheckOptions refuses it
	CHECK(IsAllowed(400, 399, Limit(std::numeric_limits<int64_t>::max())));

	auto not_given = Limit(1000);
	not_given.limited = false;
	CHECK_FALSE(IsAllowed(400, 21, not_given));
}

TEST_CASE("the text for too many issues", "[sync]") {
	const std::string gone = " gone from Jira: deleted, or hidden from the user of secret 'j' ";
	const std::string check = " Check what the user may see; if they were deleted: max_delete := ";
	CHECK(Consent({400, {{"DEV", 30}, {"SUP", 1}}, {}, 0}) ==
	      "31 of the 400 issues in lake.main.issues are" + gone +
	          "(DEV: 30, SUP: 1). A run removes up to 20 by itself." + check + "31");
	CHECK(Consent({400, {{"DEV", 30}, {"SUP", 1}}, {}, 12}) ==
	      "31 of the 400 issues in lake.main.issues are" + gone +
	          "(DEV: 30, SUP: 1). A run removes up to 20 by itself." + check +
	          "31. Besides, 12 issues left the query; they need no consent");
	CHECK(Consent({400, {{"DEV", 30}}, {}, 1}) == "30 of the 400 issues in lake.main.issues are" + gone +
	                                                  "(DEV: 30). A run removes up to 20 by itself." + check +
	                                                  "30. Besides, 1 issue left the query; it needs no consent");
	CHECK(Consent({400, {{"DEV", 30}}, {}, 0}, Limit(25)) ==
	      "30 of the 400 issues in lake.main.issues are" + gone + "(DEV: 30). max_delete allows 25." + check + "30");
	CHECK(Consent({400, {{"DEV", 1}}, {}, 0}, Limit(0)) ==
	      "1 of the 400 issues in lake.main.issues is" + gone +
	          "(DEV: 1). max_delete allows 0. Check what the user may see; if it was deleted: max_delete := 1");
	// most first, five at most, and one whose project is not known
	CHECK(Consent({1000, {{"A", 10}, {"B", 30}, {"C", 30}, {"D", 1}, {"E", 2}, {"", 9}, {"F", 3}, {"G", 0}}, {}, 0}) ==
	      "85 of the 1000 issues in lake.main.issues are" + gone +
	          "(B: 30, C: 30, A: 10, unknown project: 9, F: 3, and 2 more). A run removes up to 50 by itself." + check +
	          "85");
}

TEST_CASE("a project that is not visible any more needs a consent of its own", "[sync]") {
	const std::string sup = "the user of secret 'j' does not see project SUP any more, which has 40 issues in "
	                        "lake.main.issues. If the project was deleted: accept_missing_projects := ['SUP']";
	const Losses one = {400, {{"SUP", 40}}, {"SUP"}, 0};
	CHECK(Consent(one) == sup);
	auto options = Limit(1000);
	options.accept_empty = true;
	CHECK(Consent(one, options) == sup); // nothing else gives it
	CHECK(Consent({400, {{"SUP", 1}}, {"SUP"}, 0}) ==
	      "the user of secret 'j' does not see project SUP any more, which has 1 issue in lake.main.issues. If the "
	      "project was deleted: accept_missing_projects := ['SUP']");

	options = SyncOptions();
	options.accept_missing_projects = {"DEV"};
	CHECK(Consent(one, options) == sup);
	options.accept_missing_projects = {"DEV", "SUP"};
	CHECK(Consent(one, options) == "allowed"); // they do not count for the limit
	options.limited = true;
	CHECK(Consent(one, options) == "allowed");

	// the others do
	options = SyncOptions();
	options.accept_missing_projects = {"SUP"};
	CHECK(Consent({400, {{"SUP", 40}, {"DEV", 20}}, {"SUP"}, 0}, options) == "allowed");
	CHECK(Consent({400, {{"SUP", 40}, {"DEV", 21}}, {"SUP"}, 0}, options) ==
	      "21 of the 400 issues in lake.main.issues are gone from Jira: deleted, or hidden from the user of secret 'j' "
	      "(DEV: 21). A run removes up to 20 by itself. Check what the user may see; if they were deleted: max_delete "
	      ":= 21");

	// a consent that stays in a script means nothing while the project is visible
	CHECK_FALSE(Consent({400, {{"SUP", 40}}, {}, 0}, options) == "allowed");

	// it was the only project: the mirror would be empty, which is a third consent
	CHECK(Consent({40, {{"SUP", 40}}, {"SUP"}, 0}) == sup);
	CHECK(Consent({40, {{"SUP", 40}}, {"SUP"}, 0}, options).find("all 40 issues") == 0);
	options.accept_empty = true;
	CHECK(Consent({40, {{"SUP", 40}}, {"SUP"}, 0}, options) == "allowed");
}

TEST_CASE("several projects that are not visible any more", "[sync]") {
	const Losses two = {400, {{"DEV", 3}, {"SUP", 40}, {"OPS", 5}}, {"SUP", "DEV"}, 0};
	CHECK(
	    Consent(two) ==
	    "the user of secret 'j' does not see projects DEV, SUP any more, which have 43 issues in lake.main.issues. If "
	    "the projects were deleted: accept_missing_projects := ['DEV', 'SUP']");
	SyncOptions options;
	options.accept_missing_projects = {"DEV"};
	// the line to copy keeps the consent that was given
	CHECK(Consent(two, options) ==
	      "the user of secret 'j' does not see project SUP any more, which has 40 issues in lake.main.issues. If the "
	      "project was deleted: accept_missing_projects := ['DEV', 'SUP']");
	options.accept_missing_projects = {"SUP", "DEV"};
	CHECK(Consent(two, options) == "allowed");
}

TEST_CASE("a hidden project that lost nothing or has no name is no question of consent", "[sync]") {
	CHECK(Consent({400, {{"DEV", 1}}, {"SUP"}, 0}) == "allowed");
	CHECK(Consent({400, {{"SUP", 0}}, {"SUP"}, 0}) == "allowed");
	// accept_missing_projects := [NULL] arrives as an empty text and must not accept what is not known
	SyncOptions options;
	options.accept_missing_projects = {""};
	CHECK(Consent({400, {{"", 20}}, {""}, 0}, options) == "allowed");
	CHECK(Consent({400, {{"", 21}}, {""}, 0}, options).find("21 of the 400 issues") == 0);
}

TEST_CASE("issues that left the query need no consent, and deletes := 'none' removes nothing as gone", "[sync]") {
	CHECK(Consent({40, {}, {}, 39}) == "allowed");
	CHECK(Consent({40, {}, {}, 40}, Limit(0)) == "allowed");
	CHECK(Consent({400, {{"DEV", 20}}, {}, 300}) == "allowed");
	SyncOptions options;
	for (auto none : {"none", "None"}) {
		options.deletes = none;
		CHECK(Consent({40, {{"SUP", 40}}, {"SUP"}, 0}, options) == "allowed");
		CHECK(Consent({400, {{"SUP", 300}}, {}, 0}, options) == "allowed");
	}
}
