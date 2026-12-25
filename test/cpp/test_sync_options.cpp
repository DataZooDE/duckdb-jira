#include <catch2/catch_test_macros.hpp>

#include <functional>
#include <stdexcept>

#include "jira_sync_options.hpp"

using namespace duckdb::jira;

namespace {

std::string ErrorOf(const std::function<void()> &call) {
	try {
		call();
	} catch (std::invalid_argument &e) {
		return e.what();
	}
	return "no error";
}

SyncOptions Call(const std::string &table = "issues", const std::string &target = "lake.main.issues") {
	SyncOptions options;
	options.table = table;
	options.target = target;
	return options;
}

std::string Checked(const SyncOptions &options, const std::string &catalog = "j") {
	return ErrorOf([&] { CheckOptions(options, catalog, ReadTarget(options, "memory")); });
}

const int64_t HOUR = 3600LL * 1000000;

} // namespace

TEST_CASE("a call without options compares each time, with an hour of overlap, and refreshes once a week", "[sync]") {
	const SyncOptions options;
	CHECK(options.deletes == "auto");
	CHECK(options.overlap == HOUR);
	CHECK((options.reconcile_scheduled && options.reconcile_every == 0));
	CHECK((options.refresh_scheduled && options.refresh_every == 7 * 24 * HOUR));
	CHECK_FALSE((options.full || options.limited || options.accept_empty || options.some_fields));
	CHECK(options.accept_missing_projects.empty());
	CHECK(Checked(Call()) == "no error");
}

TEST_CASE("the target is a table of a database", "[sync]") {
	auto target = ReadTarget(Call("issues", "Lake.Main.Issues"), "memory");
	CHECK((target.db == "Lake" && target.schema == "Main" && target.table == "Issues"));
	CHECK(target.Text() == "Lake.Main.Issues");
	CHECK(target.Key() == "main.issues"); // without the name under which the database is attached this time
	CHECK(ReadTarget(Call("issues", "lake.copy"), "memory").Text() == "lake.main.copy");
	CHECK(ReadTarget(Call("issues", "copy"), "memory").Text() == "memory.main.copy");

	CHECK(Checked(Call("issues", "")) == "name the target table: target := 'mydb.main.issues'");
	CHECK(Checked(Call("comments", "")) == "name the target table: target := 'mydb.main.comments'");
	for (std::string text : {"a.b.c.d", "a..c", ".b", "a.", "."}) {
		CHECK(Checked(Call("issues", text)) == "the target is database.schema.table, not '" + text + "'");
	}
}

TEST_CASE("five tables can be mirrored", "[sync]") {
	const SyncTarget target = {"lake", "main", "t"};
	for (auto table :
	     {SyncTable::ISSUES, SyncTable::COMMENTS, SyncTable::WORKLOGS, SyncTable::CHANGELOG, SyncTable::LINKS}) {
		CHECK(CheckOptions(Call(NameOf(table)), "j", target) == table);
	}
	CHECK(CheckOptions(Call("Comments"), "j", target) == SyncTable::COMMENTS);
	CHECK(Checked(Call("isues")) ==
	      "there is no table 'isues' to mirror; choose issues, comments, worklogs, changelog or links");
	CHECK(Checked(Call("")) == "there is no table '' to mirror; choose issues, comments, worklogs, changelog or links");
}

TEST_CASE("a short list is copied, with a line that can be run", "[sync]") {
	CHECK(Checked(Call("sprints", "lake.main.sprints")) ==
	      "'sprints' is a short list that is read whole each time, so there is nothing to keep up to date. "
	      "Copy it: CREATE OR REPLACE TABLE lake.main.sprints AS FROM j.sprints");
	for (auto list : {"projects", "users", "statuses", "versions", "components", "boards"}) {
		CHECK(Checked(Call(list)).find("is a short list") != std::string::npos);
	}
	// names that SQL takes only in quotes
	CHECK(Checked(Call("Users", "my-lake.main.a\"b"), "2j") ==
	      "'users' is a short list that is read whole each time, so there is nothing to keep up to date. "
	      "Copy it: CREATE OR REPLACE TABLE \"my-lake\".main.\"a\"\"b\" AS FROM \"2j\".users");
}

TEST_CASE("deletes is auto or none", "[sync]") {
	auto options = Call();
	for (auto good : {"auto", "none", "None"}) {
		options.deletes = good;
		CHECK(Checked(options) == "no error");
	}
	options.deletes = "some";
	CHECK(Checked(options) == "deletes is 'auto' or 'none', not 'some'");
	options.deletes = "audit";
	CHECK(Checked(options) == "deletes is 'auto' or 'none', not 'audit': Jira has no list of deleted issues that every "
	                          "user can read, and 'auto' compares the ids instead");
	options.deletes = "reconcile";
	CHECK(Checked(options) == "deletes is 'auto' or 'none', not 'reconcile': 'auto' compares the ids already, as often "
	                          "as reconcile_every says");
}

TEST_CASE("spans and limits are not negative", "[sync]") {
	auto options = Call();
	options.overlap = options.reconcile_every = options.refresh_every = 0;
	options.limited = true;
	CHECK(Checked(options) == "no error");

	options.overlap = -1;
	CHECK(Checked(options) == "overlap must not be negative");
	options.overlap = 0;
	options.reconcile_every = -1;
	CHECK(Checked(options) ==
	      "reconcile_every must not be negative; NULL compares the ids only when everything is read again");
	options.reconcile_every = 0;
	options.refresh_every = -1;
	CHECK(Checked(options) == "refresh_every must not be negative; NULL never reads everything again");
	options.refresh_every = 0;
	options.max_delete = -1;
	CHECK(Checked(options) == "max_delete must not be negative");
}

TEST_CASE("fields that name nothing are a mistake", "[sync]") {
	auto options = Call();
	options.some_fields = true;
	CHECK(Checked(options) == "fields must name columns; leave it out for all of them");
	options.fields = {"summary", ""};
	CHECK(Checked(options) == "fields must name columns; leave it out for all of them");
	options.fields = {"summary"};
	CHECK(Checked(options) == "no error");
}
