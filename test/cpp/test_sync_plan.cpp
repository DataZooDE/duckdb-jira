#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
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

const RunKind CHANGES = {false, false, true, ""}, REFRESH = {false, true, true, ""}, FULL = {true, false, false, ""};

TEST_CASE("the watermark is the newest that was read, not after Jira's clock, never lower than before", "[sync]") {
	const auto before = At("2027-01-04T02:00:00Z"), started = At("2027-01-05T02:00:00Z");
	const auto between = At("2027-01-04T17:00:00Z"), older = At("2027-01-04T01:30:00Z");
	const auto in_2030 = At("2030-01-01T00:00:00Z"), behind = At("2027-01-03T00:00:00Z");

	CHECK(NextWatermark(CHANGES, NO_TIME, between, started) == between); // the first run
	CHECK(NextWatermark(CHANGES, before, between, started) == between);
	CHECK(NextWatermark(CHANGES, before, started, started) == started);
	CHECK(NextWatermark(CHANGES, before, started + 1, started) == started); // changed while the run was reading
	CHECK(NextWatermark(CHANGES, before, older, started) == before);        // from the overlap

	CHECK(NextWatermark(CHANGES, before, in_2030, started) == started);
	CHECK(NextWatermark(CHANGES, NO_TIME, in_2030, started) == started);

	// nothing was read: the time of the run proves nothing, as the search can be behind
	CHECK(NextWatermark(CHANGES, before, NO_TIME, started) == before);
	CHECK(NextWatermark(CHANGES, NO_TIME, NO_TIME, started) == NO_TIME);

	// a clock behind the old watermark
	CHECK(NextWatermark(CHANGES, before, between, behind) == before);
	CHECK(NextWatermark(CHANGES, before, in_2030, behind) == before);
	CHECK(NextWatermark(CHANGES, before, NO_TIME, behind) == before);
	CHECK(NextWatermark(CHANGES, NO_TIME, between, behind) == behind);

	// everything was read: the old one does not matter, also if it was wrong
	for (auto &kind : {REFRESH, FULL}) {
		for (auto old : {NO_TIME, older, before, in_2030}) {
			CHECK(NextWatermark(kind, old, between, started) == between);
			CHECK(NextWatermark(kind, old, older, started) == older);
			CHECK(NextWatermark(kind, old, in_2030, started) == started);
			CHECK(NextWatermark(kind, old, between, behind) == behind);
			CHECK(NextWatermark(kind, old, NO_TIME, started) == NO_TIME);
		}
	}
	CHECK(NextWatermark(CHANGES, in_2030, between, started) == in_2030); // until the next refresh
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
                   const std::vector<std::string> &added = {}, const ProjectChange &projects = {}) {
	const MirrorState state = {last, last, last, 40};
	return Text(KindOfRun(options, &state, rows_now, added, projects, NOW, TARGET));
}

} // namespace

TEST_CASE("a run is full without a state, without a target, or if asked for", "[sync]") {
	SyncOptions options;
	const MirrorState state = {NOW - DAY, NOW - DAY, NOW - DAY, 40};
	CHECK(Text(KindOfRun(options, nullptr, -1, {}, {}, NOW, TARGET)) == "full |");
	CHECK(Text(KindOfRun(options, nullptr, 40, {"a"}, {}, NOW, TARGET)) == "full |");
	CHECK(Text(KindOfRun(options, &state, -1, {"a"}, {}, NOW, TARGET)) == "full |");
	options.full = true;
	CHECK(Text(KindOfRun(options, &state, 38, {"a"}, {}, NOW, TARGET)) == "full |"); // more than a refresh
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
	CHECK(Text(KindOfRun(options, &state, 40, {}, {}, NOW, TARGET)) == "|");
	options.refresh_every = 3 * DAY;
	CHECK(Text(KindOfRun(options, &state, 40, {}, {}, NOW, TARGET)) == "refresh compare |");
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

TEST_CASE("new projects are a refresh, and dropped ones need a comparison", "[sync]") {
	SyncOptions options;
	options.reconcile_every = 2 * DAY;
	const ProjectChange grown = {{{"7", "NEW"}}, {}}, shrunk = {{}, {{"1", "OLD"}}};
	const std::string note = "added project NEW: everything was read again";
	CHECK(KindAt(options, NOW, 40, {}, grown) == "refresh compare |" + note);
	CHECK(KindAt(options, NOW - 7 * DAY, 40, {}, grown) == "refresh compare |" + note); // the mirror has grown
	CHECK(KindAt(options, NOW, 40, {}, {{{"7", "NEW"}, {"8", "OPS"}}, {}}) ==
	      "refresh compare |added projects NEW, OPS: everything was read again");
	CHECK(KindAt(options, NOW, 38, {"team"}, grown) ==
	      "refresh compare |added team: everything was read again; " + note +
	          "; lake.main.issues had 38 rows, not the 40 of the last run: everything was read again");

	// without it the issues would stay, though the binding does not have their project any more
	CHECK(KindAt(options, NOW) == "|");
	CHECK(KindAt(options, NOW, 40, {}, shrunk) == "compare |");
	options.reconcile_scheduled = options.refresh_scheduled = false;
	options.deletes = "none";
	CHECK(KindAt(options, NOW, 40, {}, shrunk) == "compare |");
	options.full = true;
	CHECK(KindAt(options, NOW, 40, {}, grown) == "full |");
}

// Issues that a run did not find

TEST_CASE("the fate of an issue, for every combination of the proofs", "[sync]") {
	const auto KEEP = Fate::KEEP, ARCHIVED = Fate::ARCHIVED, LEFT = Fate::LEFT, DELETED = Fate::DELETED,
	           CONTRADICTION = Fate::CONTRADICTION;
	struct Row {
		Evidence evidence; // fetched, matches, in_scope, archived
		Fate with_query, without;
		bool can_be_dropped; // else a dropped project changes nothing
	};
	const Row rows[] = {
	    // neither has it; in_scope says nothing then
	    {{false, false, false, false, false}, DELETED, DELETED, true},
	    {{false, false, true, false, false}, DELETED, DELETED, true},
	    {{false, false, false, true, false}, ARCHIVED, ARCHIVED, true},
	    {{false, false, true, true, false}, ARCHIVED, ARCHIVED, true},
	    // only the search
	    {{false, true, false, false, false}, CONTRADICTION, CONTRADICTION, false},
	    {{false, true, true, false, false}, CONTRADICTION, CONTRADICTION, false},
	    {{false, true, false, true, false}, CONTRADICTION, CONTRADICTION, false},
	    {{false, true, true, true, false}, CONTRADICTION, CONTRADICTION, false},
	    // only bulkfetch
	    {{true, false, false, false, false}, LEFT, LEFT, true},
	    // without a query there is nothing to leave but PROJECTS
	    {{true, false, true, false, false}, LEFT, CONTRADICTION, false},
	    {{true, false, false, true, false}, ARCHIVED, ARCHIVED, true},
	    {{true, false, true, true, false}, ARCHIVED, ARCHIVED, false},
	    // both
	    {{true, true, false, false, false}, KEEP, KEEP, false}, // came back into PROJECTS between the two requests
	    {{true, true, true, false, false}, KEEP, KEEP, false},
	    {{true, true, false, true, false}, ARCHIVED, ARCHIVED, false},
	    {{true, true, true, true, false}, ARCHIVED, ARCHIVED, false},
	};
	for (auto &row : rows) {
		const auto &e = row.evidence;
		CAPTURE(e.fetched, e.matches, e.in_scope, e.archived);
		CHECK(static_cast<int>(FateOf(e, true)) == static_cast<int>(row.with_query));
		CHECK(static_cast<int>(FateOf(e, false)) == static_cast<int>(row.without));
		auto dropped = e;
		dropped.dropped = true;
		CHECK(static_cast<int>(FateOf(dropped, true)) ==
		      static_cast<int>(row.can_be_dropped ? Fate::DROPPED : row.with_query));
		CHECK(static_cast<int>(FateOf(dropped, false)) ==
		      static_cast<int>(row.can_be_dropped ? Fate::DROPPED : row.without));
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

//! Losses by the key of the project; its id is "id-" and the key.
struct Lost {
	size_t covered;
	std::map<std::string, size_t> gone;
	std::vector<std::string> hidden;
	size_t left;
	size_t arriving = 0, dropped = 0;
};

std::string ConsentTo(const Losses &losses, const SyncOptions &options) {
	try {
		CheckLosses(losses, options, TARGET, "j");
	} catch (std::invalid_argument &e) {
		return e.what();
	}
	return "allowed";
}

std::string Consent(const Lost &lost, const SyncOptions &options = SyncOptions()) {
	Losses losses = {lost.covered, {}, {}, lost.left, lost.arriving};
	for (auto &project : lost.gone) {
		const auto &key = project.first;
		const bool hidden = std::count(lost.hidden.begin(), lost.hidden.end(), key) > 0;
		losses.by_project[key.empty() ? "" : "id-" + key] = {key, project.second, hidden};
	}
	if (lost.dropped > 0) {
		losses.dropped["id-OLD"] = lost.dropped;
	}
	return ConsentTo(losses, options);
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
	const Lost one = {400, {{"SUP", 40}}, {"SUP"}, 0};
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
	const Lost two = {400, {{"DEV", 3}, {"SUP", 40}, {"OPS", 5}}, {"SUP", "DEV"}, 0};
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

TEST_CASE("a mirror that ends empty through a loss needs accept_empty", "[sync]") {
	const std::string gone = " gone from Jira (deleted, or hidden from the user of secret 'j')";
	const std::string right = ". If that is right: accept_empty := true";
	SyncOptions accept;
	accept.accept_empty = true;

	const Lost most = {20, {{"DEV", 19}}, {}, 1};
	CHECK(Consent(most) ==
	      "nothing of the 20 issues in lake.main.issues would stay: 19 are" + gone + ", 1 left the query" + right);
	CHECK(Consent(most, Limit(1000)) == Consent(most));
	CHECK(Consent(most, accept) == "allowed");
	CHECK(Consent({1000, {{"DEV", 999}}, {}, 1}, accept) == "allowed"); // no second consent for the number
	CHECK(Consent({40, {{"DEV", 1}}, {}, 39}) ==
	      "nothing of the 40 issues in lake.main.issues would stay: 1 is" + gone + ", 39 left the query" + right);

	CHECK(Consent({40, {{"DEV", 1}}, {}, 38}) == "allowed");    // one stays
	CHECK(Consent({40, {{"DEV", 1}}, {}, 39, 5}) == "allowed"); // the next sprint has begun: it does not end empty
	CHECK(Consent({40, {}, {}, 40}) == "allowed");              // only the query: no loss
	// but all gone is all gone, whatever is new
	CHECK(Consent({10, {{"DEV", 10}}, {}, 0, 5}).find("all 10 issues") == 0);
}

TEST_CASE("the issues of dropped projects have their consent, but do not empty a mirror", "[sync]") {
	const auto lost = [](size_t covered, size_t gone, size_t left, size_t arriving, size_t dropped) {
		return Lost {covered, {{"DEV", gone}}, {}, left, arriving, dropped};
	};
	const std::string would = "nothing of the 40 issues in lake.main.issues would stay: ";
	const std::string right = ". If that is right: accept_empty := true";
	CHECK(Consent(lost(400, 0, 0, 0, 399)) == "allowed");
	CHECK(Consent(lost(400, 0, 0, 0, 399), Limit(0)) == "allowed");
	CHECK(Consent(lost(40, 0, 0, 0, 40)) == would + "40 are in projects that are not in PROJECTS any more" + right);
	CHECK(Consent(lost(40, 0, 39, 0, 1)) ==
	      would + "1 is in a project that is not in PROJECTS any more, 39 left the query" + right);
	CHECK(Consent(lost(40, 0, 0, 3, 40)) == "allowed"); // the other projects had no issue until now

	// all that would have stayed is gone, though something new comes
	CHECK(Consent(lost(40, 5, 0, 3, 35)) ==
	      would +
	          "5 are gone from Jira (deleted, or hidden from the user of secret 'j'), 35 are in projects that are "
	          "not in PROJECTS any more" +
	          right);
	CHECK(Consent(lost(40, 4, 0, 0, 35)) == "allowed");

	// 5 % of what stays in the mirror
	CHECK(Consent(lost(1000, 20, 0, 0, 900)) == "allowed");
	CHECK(Consent(lost(1000, 21, 0, 0, 900)).find("21 of the 1000 issues") == 0);
	CHECK(Consent(lost(1000, 21, 0, 0, 900)).find("up to 20 by itself") != std::string::npos);
	CHECK(Consent(lost(1000, 50, 0, 0, 0)) == "allowed");

	// deletes := 'none' keeps the deleted ones, so only the others can empty it
	SyncOptions none;
	none.deletes = "none";
	CHECK(Consent(lost(40, 0, 0, 0, 40), none) != "allowed");
	CHECK(Consent(lost(40, 1, 0, 0, 39), none) == "allowed");
}

TEST_CASE("a consent does not excuse another project with the same key", "[sync]") {
	SyncOptions options;
	options.accept_missing_projects = {"SUP"};
	// SUP was deleted, and a new project has its key: that one is visible, so its issues count
	Losses losses = {400, {{"1", {"SUP", 40, true}}, {"7", {"SUP", 20, false}}}, {}, 0, 0};
	CHECK(ConsentTo(losses, options) == "allowed");
	losses.by_project["7"].deleted = 21;
	CHECK(ConsentTo(losses, options) ==
	      "21 of the 400 issues in lake.main.issues are gone from Jira: deleted, or hidden from the user of secret 'j' "
	      "(SUP: 21). A run removes up to 20 by itself. Check what the user may see; if they were deleted: max_delete "
	      ":= 21");
	losses.by_project["8"] = {"SUP", 1, false}; // names that tell them apart
	CHECK(ConsentTo(losses, options).find("(SUP (7): 21, SUP (8): 1)") != std::string::npos);
	losses.by_project.erase("8");

	// both are hidden: the key says nothing, so the ids must
	losses.by_project["7"].hidden = true;
	const std::string both = "the user of secret 'j' does not see projects SUP (1), SUP (7) any more, which have 61 "
	                         "issues in lake.main.issues. If the projects were deleted: accept_missing_projects := "
	                         "['1', '7']";
	CHECK(ConsentTo(losses, options) == both);
	options.accept_missing_projects = {"SUP", "1"};
	CHECK(ConsentTo(losses, options) ==
	      "the user of secret 'j' does not see project SUP (7) any more, which has 21 issues in lake.main.issues. If "
	      "the project was deleted: accept_missing_projects := ['1', '7']");
	options.accept_missing_projects = {"1", "7"};
	CHECK(ConsentTo(losses, options) == "allowed");

	// a key that is not known
	losses = {400, {{"9", {"", 3, true}}}, {}, 0, 0};
	options.accept_missing_projects = {""};
	CHECK(ConsentTo(losses, options) ==
	      "the user of secret 'j' does not see project 9 any more, which has 3 issues in lake.main.issues. If the "
	      "project was deleted: accept_missing_projects := ['9']");
	options.accept_missing_projects = {"9"};
	CHECK(ConsentTo(losses, options) == "allowed");
}

TEST_CASE("the note about dropped projects", "[sync]") {
	const Losses losses = {400, {}, {{"1", 12}, {"2", 1}}, 0, 0};
	CHECK(NoteOfDropped({}, losses) == "");
	CHECK(NoteOfDropped({{}, {{"1", "OLD"}}}, losses) ==
	      "project OLD is not in PROJECTS any more: its 12 issues were removed");
	CHECK(NoteOfDropped({{}, {{"1", "OLD"}, {"2", ""}, {"3", "OPS"}}}, losses) ==
	      "project OLD is not in PROJECTS any more: its 12 issues were removed; project 2 is not in PROJECTS any more: "
	      "its 1 issue was removed; project OPS is not in PROJECTS any more: it had no issues");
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

// Columns

namespace {

using Names = std::vector<std::string>;
using Columns = std::vector<SyncColumn>;

const SyncColumn ID = {"id", "", "VARCHAR", false}, KEY = {"key", "", "VARCHAR", false},
                 UPDATED = {"updated", "updated", "TIMESTAMP WITH TIME ZONE", false};

SyncColumn Field(const std::string &name, const std::string &id, const std::string &type = "VARCHAR") {
	return {name, id, type, false};
}

SyncColumn Gone(SyncColumn column) {
	column.gone = true;
	return column;
}

//! The columns of issues that are always there, and these.
Columns Issues(const Columns &others) {
	Columns columns = {ID, KEY, UPDATED};
	columns.insert(columns.end(), others.begin(), others.end());
	return columns;
}

ColumnPlan Plan(const Columns &mirrored, const Columns &available, const Names &wanted = {},
                SyncTable table = SyncTable::ISSUES) {
	return PlanColumns(mirrored, available, wanted, table, TARGET);
}

std::string PlanError(const Columns &mirrored, const Columns &available, const Names &wanted = {},
                      SyncTable table = SyncTable::ISSUES) {
	try {
		Plan(mirrored, available, wanted, table);
	} catch (std::invalid_argument &e) {
		return e.what();
	}
	return "no error";
}

//! "name=id", with a "!" if it is gone; the columns that are always there are not shown.
Names Shown(const ColumnPlan &plan) {
	Names shown;
	size_t living = 0;
	for (auto &column : plan.columns) {
		living += !column.gone;
		if (column.name != "id" && column.name != "key" && column.name != "updated") {
			shown.push_back(column.name + "=" + column.field_id + (column.gone ? "!" : ""));
		}
	}
	CHECK(plan.read.size() == living);
	return shown;
}

const SyncColumn SUMMARY = Field("summary", "summary"), STATUS = Field("status", "status", "STRUCT(id VARCHAR)"),
                 VIEWED = Field("last_viewed", "lastViewed", "TIMESTAMP WITH TIME ZONE"),
                 POINTS = Field("points", "customfield_10016", "DOUBLE");

} // namespace

TEST_CASE("without fields a mirror has all columns but last_viewed", "[sync]") {
	const Columns available = {ID, KEY, SUMMARY, STATUS, UPDATED, VIEWED, POINTS};
	auto plan = Plan({}, available);
	CHECK(plan.read == Names {"id", "key", "summary", "status", "updated", "points"}); // in the order of the table
	CHECK(Shown(plan) == Names {"summary=summary", "status=status", "points=customfield_10016"});
	REQUIRE(plan.columns.size() == 6);
	CHECK(plan.columns.back().type == "DOUBLE");
	CHECK((plan.added.empty() && plan.notes.empty())); // nothing was there before

	// the same again
	plan = Plan(plan.columns, available);
	CHECK(plan.read == Names {"id", "key", "summary", "status", "updated", "points"}); // in the order of the table
	CHECK((plan.added.empty() && plan.notes.empty()));

	// a custom field with that label is no such column
	CHECK(Shown(Plan({}, Issues({Field("last_viewed", "customfield_1")}))) == Names {"last_viewed=customfield_1"});
}

TEST_CASE("fields are taken in the order of the call, once, and with what a mirror always needs", "[sync]") {
	const Columns available = {ID, KEY, SUMMARY, STATUS, UPDATED, VIEWED, POINTS};
	CHECK(Plan({}, available, {"status", "Summary", "status", "updated"}).read ==
	      Names {"id", "key", "updated", "status", "summary"});
	CHECK(Plan({}, available, {"last_viewed"}).read == Names {"id", "key", "updated", "last_viewed"});
	CHECK(Plan({}, available, {"id"}).read == Names {"id", "key", "updated"});

	const Columns child = {ID, Field("issue_id", ""), KEY, Field("body", ""), UPDATED};
	for (auto table : {SyncTable::COMMENTS, SyncTable::WORKLOGS, SyncTable::CHANGELOG}) {
		CHECK(Plan({}, child, {"body"}, table).read == Names {"id", "issue_id", "body"});
		CHECK(Plan({}, child, {}, table).read == Names {"id", "issue_id", "key", "body", "updated"});
	}
	const Columns links = {ID, Field("issue_id", ""), Field("type", ""), Field("linked_issue_id", "")};
	CHECK(Plan({}, links, {"type"}, SyncTable::LINKS).read == Names {"id", "issue_id", "linked_issue_id", "type"});
}

TEST_CASE("a field that is not there is a mistake", "[sync]") {
	CHECK(PlanError({}, Issues({SUMMARY}), {"summary", "sumary"}) == "issues has no column 'sumary'");
	CHECK(PlanError(Issues({SUMMARY}), Issues({SUMMARY}), {"sumary"}) == "issues has no column 'sumary'");
	CHECK(PlanError({}, Issues({SUMMARY}), {""}) == "issues has no column ''");
	CHECK(PlanError({}, {ID, Field("issue_id", "")}, {"summary"}, SyncTable::COMMENTS) ==
	      "comments has no column 'summary'");
	// without these there is no mirror, so they cannot just be gone: `updated` would find no change any more
	CHECK(PlanError({}, {ID, KEY, SUMMARY}) == "issues has no column 'updated'");
	CHECK(PlanError(Issues({SUMMARY}), {ID, KEY, SUMMARY}) == "issues has no column 'updated'");
	CHECK(PlanError(Issues({SUMMARY}), {ID, KEY, SUMMARY}, {"summary"}) == "issues has no column 'updated'");
	CHECK(PlanError(Issues({SUMMARY}), {}) == "issues has no column 'id'");
	// `updated` is hidden, so a custom field with that label has the name
	CHECK(PlanError({}, {ID, KEY, Field("updated", "customfield_1")}) == "issues has no column 'updated'");
	CHECK(PlanError({}, {ID, Field("issue_id", "")}, {}, SyncTable::LINKS) == "links has no column 'linked_issue_id'");
}

TEST_CASE("a changed type stops the run", "[sync]") {
	auto text = POINTS;
	text.type = "VARCHAR";
	const std::string error = "issues.points is VARCHAR in Jira now, DOUBLE in lake.main.issues; full := true loads it "
	                          "anew";
	CHECK(PlanError(Issues({POINTS}), Issues({text})) == error);
	CHECK(PlanError(Issues({POINTS}), Issues({text}), {"points"}) == error);
	text.name = "effort"; // renamed too: the name in the mirror
	CHECK(PlanError(Issues({POINTS}), Issues({text})) == error);
	CHECK(PlanError(Issues({Gone(POINTS)}), Issues({text})) == error); // back with another type
	CHECK(PlanError(Issues({SUMMARY, POINTS}), Issues({SUMMARY, text}), {"summary"}) == "no error");
	CHECK(PlanError({}, Issues({text})) == "no error"); // full := true
}

TEST_CASE("a renamed label does not rename the column of the mirror", "[sync]") {
	const auto mirrored = Issues({POINTS, SUMMARY});
	auto effort = POINTS;
	effort.name = "effort";
	for (auto &wanted :
	     {Names {}, Names {"points", "summary"}, Names {"summary", "effort"}, Names {"effort", "points", "summary"}}) {
		CAPTURE(wanted);
		const auto plan = Plan(mirrored, Issues({SUMMARY, effort}), wanted);
		CHECK(Shown(plan) == Names {"points=customfield_10016", "summary=summary"});
		CHECK(plan.read == Names {"id", "key", "updated", "effort", "summary"});
		CHECK((plan.added.empty() && plan.notes.empty()));
	}
}

TEST_CASE("a new field that takes the name of a renamed one gets its number", "[sync]") {
	const auto mirrored = Issues({POINTS});
	const auto effort = Field("effort", "customfield_10016", "DOUBLE");
	const auto usurper = Field("points", "customfield_10099"); // another type, which must not count as a change
	for (auto &available : {Issues({effort, usurper}), Issues({usurper, effort})}) {
		const auto plan = Plan(mirrored, available);
		CHECK(Shown(plan) == Names {"points=customfield_10016", "points_10099=customfield_10099"});
		CHECK(plan.read == Names {"id", "key", "updated", "effort", "points"});
		CHECK(plan.added == Names {"points_10099"});

		// the next run finds both by their ids
		const auto next = Plan(plan.columns, available);
		CHECK(Shown(next) == Shown(plan));
		CHECK(next.read == plan.read);
		CHECK((next.added.empty() && next.notes.empty()));

		// in a call the old name means what the mirror has under it
		CHECK(Shown(Plan(mirrored, available, {"points"})) == Names {"points=customfield_10016"});
		CHECK(Shown(Plan(plan.columns, available, {"points_10099"})) == Names {"points_10099=customfield_10099"});
		// without a mirror it is the name of today
		CHECK(Shown(Plan({}, available, {"points"})) == Names {"points=customfield_10099"});
	}
}

TEST_CASE("two fields that swap their labels keep their columns", "[sync]") {
	const auto plan = Plan(Issues({Field("a", "customfield_1"), Field("b", "customfield_2")}),
	                       Issues({Field("b", "customfield_1"), Field("a", "customfield_2")}));
	CHECK(Shown(plan) == Names {"a=customfield_1", "b=customfield_2"});
	CHECK(plan.read == Names {"id", "key", "updated", "b", "a"});
	CHECK(plan.added.empty());
}

TEST_CASE("names in a mirror stay different, whatever the fields are called", "[sync]") {
	// the name with the number is taken: by another column of the mirror, or by another new field
	const auto effort = Field("effort", "customfield_10016", "DOUBLE"), usurper = Field("points", "customfield_7");
	auto plan = Plan(Issues({POINTS, Field("points_7", "customfield_3")}),
	                 Issues({effort, Field("points_7", "customfield_3"), usurper}));
	CHECK(plan.added == Names {"points_7_7"});
	for (auto &available : {Issues({effort, usurper, Field("points_7", "customfield_9")}),
	                        Issues({effort, Field("points_7", "customfield_9"), usurper})}) {
		plan = Plan(Issues({POINTS}), available);
		const auto shown = Shown(plan);
		CHECK(std::count(shown.begin(), shown.end(), "points_7=customfield_9") == 1);
		CHECK(std::count(shown.begin(), shown.end(), "points_7_7=customfield_7") == 1);
	}
	// a system field that comes later than a custom field with its name
	plan = Plan(Issues({Field("security", "customfield_5")}),
	            Issues({Field("security", "security"), Field("security_5", "customfield_5")}));
	CHECK(Shown(plan) == Names {"security=customfield_5", "security_security=security"});
	CHECK(plan.read == Names {"id", "key", "updated", "security_5", "security"});
	// the column of a field that is gone still has its name, and in any case of letters
	plan = Plan(Issues({Gone(Field("Points", "customfield_4"))}), Issues({usurper}));
	CHECK(Shown(plan) == Names {"Points=customfield_4!", "points_7=customfield_7"});
}

const std::string GONE = "points is not in Jira any more, or hidden: the column keeps its values";

TEST_CASE("a field that goes keeps its column, and its return is a refresh", "[sync]") {
	const auto mirrored = Issues({POINTS, SUMMARY});
	for (auto &wanted : {Names {}, Names {"points", "summary"}}) {
		CAPTURE(wanted);
		auto plan = Plan(mirrored, Issues({SUMMARY}), wanted);
		CHECK(Shown(plan) == Names {"points=customfield_10016!", "summary=summary"});
		CHECK(plan.read == Names {"id", "key", "updated", "summary"});
		CHECK(plan.notes == Names {GONE});
		CHECK(plan.added.empty());
		CHECK(plan.columns[3].type == "DOUBLE");

		plan = Plan(plan.columns, Issues({SUMMARY}), wanted); // still gone, and said again
		CHECK(Shown(plan) == Names {"points=customfield_10016!", "summary=summary"});
		CHECK(plan.added.empty());
		CHECK(plan.notes == Names {GONE});

		plan = Plan(plan.columns, Issues({SUMMARY, POINTS}), wanted); // back
		CHECK(Shown(plan) == Names {"points=customfield_10016", "summary=summary"});
		CHECK(plan.read == Names {"id", "key", "updated", "points", "summary"});
		CHECK(plan.added == Names {"points"});
		CHECK(plan.notes.empty());

		plan = Plan(plan.columns, Issues({SUMMARY, POINTS}), wanted);
		CHECK((plan.added.empty() && plan.notes.empty()));
	}
	// back under another name, while a new field has the old one
	const auto plan =
	    Plan(Issues({Gone(POINTS)}),
		     Issues({Field("points", "customfield_10099"), Field("effort", "customfield_10016", "DOUBLE")}));
	CHECK(Shown(plan) == Names {"points=customfield_10016", "points_10099=customfield_10099"});
	CHECK(plan.added == Names {"points", "points_10099"});
	CHECK(plan.read == Names {"id", "key", "updated", "effort", "points"});
}

TEST_CASE("the note about a gone column says who has its name now", "[sync]") {
	const auto usurper = Field("points", "customfield_10099");
	auto plan = Plan(Issues({POINTS, SUMMARY}), Issues({SUMMARY, usurper}));
	const Names all = {GONE + ", though another field is called points now (points_10099 in this mirror)"};
	CHECK(plan.notes == all);
	CHECK(Plan(plan.columns, Issues({SUMMARY, usurper})).notes == all); // every time
	// `points` in the call means the old column, which nobody fills any more
	CHECK(Plan(Issues({POINTS, SUMMARY}), Issues({SUMMARY, usurper}), {"points", "summary"}).notes ==
	      Names {GONE + ", though another field is called points now (not in this mirror)"});
	// one for each; a column that is not wanted has none
	const auto team = Field("team", "customfield_2");
	CHECK(Plan(Issues({POINTS, Gone(team)}), Issues({SUMMARY})).notes ==
	      Names {GONE, "team is not in Jira any more, or hidden: the column keeps its values"});
	CHECK(Plan(Issues({POINTS, Gone(team)}), Issues({SUMMARY}), {"points"}).notes == Names {GONE});
	// only renamed: nothing to say, though another field has the name
	CHECK(Plan(Issues({POINTS}), Issues({usurper, Field("effort", "customfield_10016", "DOUBLE")})).notes == Names {});
}

TEST_CASE("the columns of the other tables are found by their names", "[sync]") {
	const Columns then = {ID, Field("issue_id", ""), Field("body", "")};
	const auto plan = Plan(then, {ID, Field("issue_id", ""), Field("author", "")}, {}, SyncTable::COMMENTS);
	CHECK(Shown(plan) == Names {"issue_id=", "body=!", "author="});
	CHECK(plan.added == Names {"author"});
	CHECK(plan.notes == Names {"body is not in Jira any more, or hidden: the column keeps its values"});
	// a field whose id reads like the name of a fixed column is another one
	CHECK(Shown(Plan(Issues({}), Issues({Field("id_2", "id")}))) == Names {"id_2=id"});
}

// The binding

namespace {

Binding Mirror() {
	Binding binding = {"acme.atlassian.net", "712020:aa", SyncTable::ISSUES, "project = SUP", {}, {}, false, true, {}};
	return binding;
}

//! "same", with "+id=key" for new projects and "-id=key" for dropped ones; or the error.
std::string Refused(const Binding &then, const Binding &now, const Names &accepted = {}) {
	std::string error = "untouched";
	ProjectChange projects;
	const bool same = SameMirror(then, now, accepted, TARGET, error, projects);
	CHECK(same == (error == "untouched"));
	CHECK((same || (projects.added.empty() && projects.dropped.empty())));
	std::string source = "untouched";
	const bool same_source = SameSource(then, now, TARGET, source);
	CHECK(same_source == (source == "untouched"));
	CHECK((same_source || source == error)); // SameMirror sees what SameSource sees, with the same text
	std::string change;
	for (auto &project : projects.added) {
		change += " +" + project.first + "=" + project.second;
	}
	for (auto &project : projects.dropped) {
		change += " -" + project.first + "=" + project.second;
	}
	return (same ? "same" : error) + change;
}

std::string Mirrors(const std::string &then, const std::string &now) {
	return "lake.main.issues mirrors " + then + ", not " + now +
	       "; use another target, or full := true to load it anew";
}

} // namespace

TEST_CASE("a target stays the mirror of what it was", "[sync]") {
	const auto then = Mirror();
	CHECK(Refused(then, then) == "same");

	auto now = then;
	now.site = "acme-test.example.com";
	CHECK(Refused(then, now) == Mirrors("issues of acme.atlassian.net", "issues of acme-test.example.com"));
	now = then;
	now.table = SyncTable::COMMENTS;
	CHECK(Refused(then, now) == Mirrors("issues of acme.atlassian.net", "comments of acme.atlassian.net"));
	now = then;
	now.user = "712020:bb";
	CHECK(Refused(then, now) == Mirrors("issues as user 712020:aa", "as 712020:bb"));
	now = then;
	now.query = "project = DEV";
	CHECK(Refused(then, now) == Mirrors("the query 'project = SUP'", "'project = DEV'"));
	now.query = "";
	CHECK(Refused(then, now) == Mirrors("the query 'project = SUP'", "no query"));
	CHECK(Refused(now, then) == Mirrors("no query", "'project = SUP'"));
	now = then;
	now.adf = true;
	CHECK(Refused(then, now) == Mirrors("rich text as 'text'", "'adf'"));
	CHECK(Refused(now, then) == Mirrors("rich text as 'adf'", "'text'"));
}

TEST_CASE("the projects of a mirror are compared by id, in any order", "[sync]") {
	auto then = Mirror(), now = Mirror();
	then.project_ids = {"2", "1"};
	then.project_keys = {"SUP", "DEV"};
	now.project_ids = {"1", "2", "1"};
	now.project_keys = {"DEV", "SUP", "DEV"};
	CHECK(Refused(then, now) == "same");
	now.project_keys = {"NEW", "SUP", "NEW"}; // a new key
	CHECK(Refused(then, now) == "same");

	// all projects and some: nobody can tell which ones are missing, now or later
	CHECK(Refused(then, Mirror()) == Mirrors("the projects DEV, SUP", "all"));
	CHECK(Refused(Mirror(), then) == Mirrors("the projects all", "DEV, SUP"));
	CHECK(Refused(Mirror(), then, {"DEV", "SUP"}) == Mirrors("the projects all", "DEV, SUP"));

	// no project in common: another mirror, probably a wrong target
	now.project_ids = {"7"};
	now.project_keys = {"OPS"};
	CHECK(Refused(then, now, {"DEV", "SUP"}) == Mirrors("the projects DEV, SUP", "OPS"));
	then.project_ids = {"1"};
	then.project_keys = now.project_keys = {"DEV"}; // DEV was deleted, and another project has its key
	CHECK(Refused(then, now) == Mirrors("the projects DEV (1)", "DEV (7)"));
	now.project_keys = {};
	CHECK(Refused(then, now) == Mirrors("the projects DEV", "7"));
}

TEST_CASE("a mirror follows PROJECTS that grow, and those that shrink with consent", "[sync]") {
	const auto with = [](const Names &ids, const Names &keys) {
		auto binding = Mirror();
		binding.project_ids = ids;
		binding.project_keys = keys;
		return binding;
	};
	const auto two = with({"2", "1"}, {"DEV", "OLD"}), one = with({"2"}, {"DEV"});
	CHECK(Refused(one, two) == "same +1=OLD");
	CHECK(Refused(two, one) == "lake.main.issues also mirrors project OLD, which is not in PROJECTS any more. Put it "
	                           "back, or remove its issues from the mirror: accept_missing_projects := ['OLD']");
	CHECK(Refused(two, one, {"DEV", ""}) == Refused(two, one));
	CHECK(Refused(two, one, {"OLD"}) == "same -1=OLD");
	CHECK(Refused(two, one, {"1"}) == "same -1=OLD");
	CHECK(Refused(two, with({"2", "3"}, {"DEV", "NEW"}), {"OLD"}) == "same +3=NEW -1=OLD");
	CHECK(Refused(two, with({"2", "3"}, {"DEV", "NEW"})) == Refused(two, one)); // the new one excuses nothing

	const auto four = with({"4", "2", "1", "3"}, {"SUP", "DEV", "OLD"}); // the key of 3 is not known
	const std::string three = "lake.main.issues also mirrors projects 3, OLD, SUP, which are not in PROJECTS any more. "
	                          "Put them back, or remove their issues from the mirror: accept_missing_projects := ['3', "
	                          "'OLD', 'SUP']";
	CHECK(Refused(four, one) == three);
	CHECK(Refused(four, one, {"3", "OLD", "SUP"}) == "same -1=OLD -3= -4=SUP");
	// the line to copy keeps the consent that was given
	CHECK(Refused(four, one, {"3", "OLD"}) ==
	      "lake.main.issues also mirrors project SUP, which is not in PROJECTS any more. Put it back, or remove its "
	      "issues from the mirror: accept_missing_projects := ['3', 'OLD', 'SUP']");

	// OLD was deleted and another project has its key: PROJECTS names it, but means the new one
	const auto reused = with({"2", "9"}, {"DEV", "OLD"});
	CHECK(Refused(two, reused) == "lake.main.issues also mirrors project OLD (1), which is not in PROJECTS any more. "
	                              "Put it back, or remove its issues from the mirror: accept_missing_projects := "
	                              "['OLD']");
	CHECK(Refused(two, reused, {"OLD"}) == "same +9=OLD -1=OLD");

	// any other difference comes first: with it, it is another mirror
	auto other = one;
	other.query = "project = OPS";
	CHECK(Refused(two, other, {"OLD"}) == Mirrors("the query 'project = SUP'", "'project = OPS'"));
	other = one;
	other.all_fields = false;
	other.columns = Issues({SUMMARY});
	CHECK(Refused(two, other, {"OLD"}) == Mirrors("the fields all", "summary"));
}

TEST_CASE("the fields of a mirror are compared by id, in any order", "[sync]") {
	const auto project = Field("project", "project");
	auto then = Mirror(), now = Mirror();
	then.all_fields = now.all_fields = false;
	then.columns = Issues({project, SUMMARY});
	now.columns = Issues({SUMMARY, project});
	CHECK(Refused(then, now) == "same");
	now.columns[4].name = "projekt";
	CHECK(Refused(then, now) == "same");
	now.columns[4].gone = true;
	CHECK(Refused(then, now) == "same");

	now.columns = Issues({SUMMARY});
	CHECK(Refused(then, now) == Mirrors("the fields project, summary", "summary"));
	CHECK(Refused(now, then) == Mirrors("the fields summary", "project, summary"));
	now.columns = Issues({SUMMARY, project, STATUS});
	CHECK(Refused(then, now) == Mirrors("the fields project, summary", "summary, project, status"));
	now.columns = Issues({SUMMARY, STATUS}); // as many
	CHECK(Refused(then, now) == Mirrors("the fields project, summary", "summary, status"));
	now.columns = Issues({}); // fields := ['key']
	CHECK(Refused(then, now) == Mirrors("the fields project, summary", "id, key, updated"));

	// all fields is not the list of those that there are today
	now = Mirror();
	now.columns = then.columns;
	CHECK(Refused(then, now) == Mirrors("the fields project, summary", "all"));
	CHECK(Refused(now, then) == Mirrors("the fields all", "project, summary"));
	// a field that is new or gone does not make another mirror of all fields
	auto later = now;
	later.columns = Issues({SUMMARY, STATUS});
	CHECK(Refused(now, later) == "same");
}

TEST_CASE("the call of the story with fewer fields, and a call with a renamed field", "[sync]") {
	const auto available = Issues({SUMMARY, STATUS, Field("project", "project"), Field("labels", "labels")});
	auto then = Mirror(), now = Mirror();
	then.all_fields = now.all_fields = false;
	then.columns = Plan({}, available, {"project", "summary", "status", "labels"}).columns;
	now.columns = Plan(then.columns, available, {"summary"}).columns;
	CHECK(Refused(then, now) == Mirrors("the fields project, summary, status, labels", "summary"));
	now.columns = Plan(then.columns, available, {"labels", "status", "summary", "project"}).columns;
	CHECK(Refused(then, now) == "same");

	then.columns = Issues({POINTS});
	const auto renamed = Issues({Field("points", "customfield_10099"), Field("effort", "customfield_10016", "DOUBLE")});
	for (auto name : {"points", "effort"}) {
		now.columns = Plan(then.columns, renamed, {name}).columns;
		CHECK(Refused(then, now) == "same");
	}
}
