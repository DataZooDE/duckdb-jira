#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include "jira_flush.hpp"

#include <functional>

using namespace duckdb::jira;
using Kind = Step::Kind;
using Status = ChangeStatus;

namespace {

const std::string COMMIT = "5e0c1f9a-0000-4000-8000-000000000001";
const std::string SEE = ". See jira_last_commit()";

// ---- what is staged

SentField Field(const std::string &id, const std::string &json, FieldKind kind = FieldKind::TEXT) {
	SentField field;
	field.id = id;
	field.label = id == "summary" ? "Summary" : id == "resolution" ? "Resolution" : id;
	field.kind = kind;
	field.json = json;
	return field;
}

SentField Named(const std::string &id, const std::string &name) {
	return Field(id, R"({"name":")" + name + R"("})", FieldKind::NAMED);
}

std::string Doc(const std::string &text) {
	return R"({"type":"doc","version":1,"content":[{"type":"paragraph","content":[{"type":"text","text":")" + text +
	       R"("}]}]})";
}

std::string Text(const std::string &text) {
	return "\"" + text + "\"";
}

StagedChange Change(ChangeOp op, const std::string &number) {
	StagedChange c;
	c.op = op;
	c.table = "issues";
	c.issue_id = "100" + number;
	c.key = "SUP-" + number;
	c.seen.project_id = "10000";
	return c;
}

StagedChange Insert(const std::string &summary) {
	auto c = Change(ChangeOp::INSERT, "");
	c.issue_id.clear();
	c.key.clear();
	c.summary = summary;
	c.fields = {Field("summary", Text(summary))};
	return c;
}

StagedChange Update(const std::string &number, const std::string &summary = "new") {
	auto c = Change(ChangeOp::UPDATE, number);
	c.fields = {Field("summary", Text(summary))};
	return c;
}

StagedChange Describe(const std::string &number, const std::string &text, const std::string &seen) {
	auto c = Change(ChangeOp::UPDATE, number);
	c.fields = {Field("description", Doc(text), FieldKind::RICH_TEXT)};
	c.seen.rich_text["description"] = seen;
	return c;
}

const std::map<std::string, std::string> STATUSES = {{"1", "To Do"}, {"3", "In Progress"}, {"5", "Done"}};

StagedChange Transit(const std::string &number, const std::string &from, const std::string &to,
                     const std::string &transition = "") {
	auto c = Change(ChangeOp::TRANSITION, number);
	c.seen.status_id = from;
	c.seen.status_name = STATUSES.at(from);
	c.to_status_id = to;
	c.to_status_name = STATUSES.at(to);
	c.transition_id = transition;
	return c;
}

StagedChange Delete(const std::string &number) {
	return Change(ChangeOp::DELETE, number);
}

StagedChange Comment(const std::string &number, const std::string &text) {
	auto c = Change(ChangeOp::COMMENT, number);
	c.table = "comments";
	c.fields = {Field("body", Doc(text), FieldKind::RICH_TEXT)};
	return c;
}

StagedChange Worklog(const std::string &number) {
	auto c = Change(ChangeOp::WORKLOG, number);
	c.table = "worklogs";
	c.fields = {Field("timeSpentSeconds", "3600", FieldKind::NUMBER)};
	return c;
}

// ---- what Jira answers

//! An issue of bulkfetch in project SUP.
std::string Issue(const std::string &number, const std::string &fields = "", const std::string &updated = "u1") {
	return R"({"id":"100)" + number + R"(","key":"SUP-)" + number +
	       R"(","fields":{"project":{"id":"10000","key":"SUP"},"updated":")" + updated + "\"" +
	       (fields.empty() ? "" : "," + fields) + "}}";
}

std::string InHr(const std::string &number) {
	return R"({"id":"100)" + number +
	       R"(","key":"HR-9","fields":{"project":{"id":"10002","key":"HR"},"status":{"id":"1","name":"To Do"}}})";
}

std::string StatusField(const std::string &id) {
	return R"("status":{"id":")" + id + R"(","name":")" + STATUSES.at(id) + "\"}";
}

std::string Marked(const std::string &number, const std::string &summary, size_t row,
                   const std::string &commit = COMMIT) {
	return R"({"id":"100)" + number + R"(","key":"SUP-)" + number + R"(","fields":{"summary":")" + summary +
	       R"("},"properties":{"duckdb-jira":{"commit":")" + commit + R"(","row":)" + std::to_string(row) + "}}}";
}

std::string Joined(const std::vector<std::string> &parts) {
	std::string out;
	for (auto &part : parts) {
		out += (out.empty() ? "" : ",") + part;
	}
	return out;
}

std::string Issues(const std::vector<std::string> &issues) {
	return R"({"issues":[)" + Joined(issues) + R"(],"issueErrors":[]})";
}

std::string Page(const std::vector<std::string> &issues, const std::string &next = "") {
	return R"({"issues":[)" + Joined(issues) + "]," +
	       (next.empty() ? R"("isLast":true})" : R"("isLast":false,"nextPageToken":")" + next + "\"}");
}

std::string Created(const std::vector<std::string> &numbers) {
	std::vector<std::string> issues;
	for (auto &number : numbers) {
		issues.push_back(R"({"id":"100)" + number + R"(","key":"SUP-)" + number + "\"}");
	}
	return R"({"issues":[)" + Joined(issues) + R"(],"errors":[]})";
}

std::string Refusal(const std::string &message) {
	return R"({"errorMessages":[")" + message + R"("],"errors":{}})";
}

std::string Way(const std::string &id, const std::string &name, const std::string &to, const std::string &fields = "") {
	return R"({"id":")" + id + R"(","name":")" + name + R"(","to":{"id":")" + to + R"(","name":")" + STATUSES.at(to) +
	       R"("},"fields":{)" + fields + "}}";
}

std::string Ways(const std::vector<std::string> &ways) {
	return R"({"transitions":[)" + Joined(ways) + "]}";
}

std::string RightsOf(bool admin) {
	return std::string(R"({"permissions":{"ADMINISTER":{"havePermission":false},"ADMINISTER_PROJECTS":)") +
	       R"({"havePermission":)" + (admin ? "true" : "false") + "}}}";
}

const std::string PROJECT = R"({"id":"10000","key":"SUP"})";
const std::string PAGE_OF_A_PROXY = "<html>Sign in</html>";
const std::string GONE = "Issue does not exist or you do not have permission to see it.";

Reply Answer(int status, const std::string &body = "", LoginVerdict login = LoginVerdict::PROVEN) {
	Reply reply;
	reply.kind = Reply::Kind::ANSWERED;
	reply.http_status = status;
	reply.body = body;
	reply.json = !body.empty() && (body[0] == '{' || body[0] == '[');
	reply.login = login;
	return reply;
}

Reply Without(Reply::Kind kind, const std::string &cause, bool cancelled = false) {
	Reply reply;
	reply.kind = kind;
	reply.cause = cause;
	reply.cancelled = cancelled;
	return reply;
}

Reply Lost(const std::string &cause = "the connection was closed") {
	return Without(Reply::Kind::LOST, cause);
}

Reply NotSent(const std::string &cause = "the connection was refused") {
	return Without(Reply::Kind::NOT_SENT, cause);
}

Reply Stopped() {
	return Without(Reply::Kind::NOT_SENT, "", true);
}

Reply Busy(Millis retry_after = 1000) {
	auto reply = Answer(429, Refusal("Rate limit exceeded."));
	reply.retry_after = retry_after;
	return reply;
}

// ---- a flush, step by step

std::string Join(const std::vector<std::string> &parts) {
	std::string out;
	for (auto &part : parts) {
		out += (out.empty() ? "" : ",") + part;
	}
	return out;
}

//! "READ 1,2 [project,updated]", with the seq of the changes.
std::string Line(const Step &step, const Flush &flush) {
	static const char *const names[] = {"LOGIN",     "RIGHTS",       "PROJECT",      "READ",       "WAYS",     "SEND",
	                                    "READ_BACK", "READ_MARKERS", "FIND_CREATED", "FIND_CHILD", "DOWNLOAD", "DONE"};
	std::string out = step.wait ? "after " + std::to_string(step.wait) + " " : "";
	out += names[static_cast<int>(step.kind)];
	std::vector<std::string> changes;
	for (auto i : step.changes) {
		changes.push_back(std::to_string(flush.Changes()[i].seq));
	}
	out += changes.empty() ? "" : " " + Join(changes);
	out += step.project_id.empty() ? "" : " " + step.project_id;
	out += step.project_ids.empty() ? "" : " in " + Join(step.project_ids) + " " + std::to_string(step.minutes) + "m";
	out += step.page_token.empty() ? "" : " page " + step.page_token;
	out += step.attachment_id.empty() ? "" : " " + step.attachment_id + " of " + std::to_string(step.max_bytes);
	out += step.start_at ? " from " + std::to_string(step.start_at) : "";
	out += step.fields.empty() ? "" : " [" + Join(step.fields) + "]";
	return out + (step.silent ? " silent" : "") + (step.look_again ? " look_again" : "");
}

struct Play {
	static std::vector<StagedChange> Numbered(std::vector<StagedChange> changes) {
		for (size_t i = 0; i < changes.size(); i++) {
			changes[i].seq = i + 1;
			changes[i].statement = changes[i].statement ? changes[i].statement : 1;
		}
		return changes;
	}
	static FlushOptions Options() {
		FlushOptions options;
		options.commit_id = COMMIT;
		options.secret = "j";
		options.refused_login.fix = "Check its EMAIL and API_TOKEN";
		options.site = "acme.atlassian.net";
		options.projects.ids = {"10000"};
		options.projects.keys = {"SUP"};
		options.account_id = "me";
		options.notify_users = true; // most tests are not about mails
		return options;
	}

	explicit Play(std::vector<StagedChange> changes, FlushOptions options = Options())
	    : flush(Numbered(std::move(changes)), std::move(options)) {
	}

	//! The next step must be this one; it gets this answer.
	Play &On(const std::string &expected, const Reply &reply, Millis takes = 100) {
		const auto step = flush.Next(now);
		REQUIRE(Line(step, flush) == expected);
		now += step.wait + takes;
		flush.Done(step, reply, now);
		return *this;
	}
	Play &Login() {
		return On("LOGIN", Answer(200, "{}"));
	}
	//! Before a plain change.
	Play &Read(const std::string &changes, const std::vector<std::string> &issues) {
		return On("READ " + changes + " [project,updated]", Answer(200, Issues(issues)));
	}
	//! Whatever else is asked gets no answer. The changes that are sent on the way.
	std::string Rest() {
		std::string sent;
		for (int i = 0; i < 1000; i++) {
			const auto step = flush.Next(now);
			if (step.kind == Kind::DONE) {
				return sent;
			}
			if (step.kind == Kind::SEND) {
				sent += Line(step, flush) + ";";
			}
			now += step.wait + 100;
			flush.Done(step, Lost(), now);
		}
		FAIL("the flush does not end");
		return sent;
	}
	Play &End() {
		REQUIRE(Line(flush.Next(now), flush) == "DONE");
		return *this;
	}
	const StagedChange &C(size_t seq) const {
		return flush.Changes()[seq - 1];
	}
	//! "applied matched, skipped"
	std::string Outcomes() const {
		std::vector<std::string> out;
		for (auto &c : flush.Changes()) {
			const std::string verification = VerificationName(c.verification);
			out.push_back(StatusName(c.status) + (verification.empty() ? "" : " " + verification));
		}
		return Join(out);
	}

	Flush flush;
	Millis now = 5000;
};

} // namespace

TEST_CASE("the names of the log", "[flush]") {
	CHECK(std::string(OpName(ChangeOp::INSERT)) == "insert");
	CHECK(std::string(OpName(ChangeOp::UPDATE)) == "update");
	CHECK(std::string(OpName(ChangeOp::TRANSITION)) == "transition");
	CHECK(std::string(OpName(ChangeOp::DELETE)) == "delete");
	CHECK(std::string(OpName(ChangeOp::COMMENT)) == "insert");
	CHECK(std::string(OpName(ChangeOp::WORKLOG)) == "insert");
	CHECK(std::string(OpName(ChangeOp::LINK)) == "insert");
	CHECK(std::string(OpName(ChangeOp::UPLOAD)) == "insert");
	CHECK(std::string(StatusName(Status::PENDING)).empty());
	CHECK(std::string(StatusName(Status::UNKNOWN)) == "unknown");
	CHECK(std::string(VerificationName(Verification::NONE)).empty());
	CHECK(std::string(VerificationName(Verification::UNVERIFIABLE)) == "unverifiable");
}

TEST_CASE("nothing staged, nothing asked", "[flush]") {
	Play play({});
	play.End();
	CHECK(play.flush.ErrorText(true).empty());
}

// ---- creates

TEST_CASE("a create whose answer is lost is never given out again", "[flush][create]") {
	Play play({Insert("a"), Insert("b"), Update("7")});
	play.Login().On("SEND 1,2", Lost());
	SECTION("the marker finds both") {
		play.On("after 1000 FIND_CREATED in 10000 2m", Answer(200, Page({Marked("22", "b", 2)})))
		    .On("after 2000 FIND_CREATED in 10000 2m",
			    Answer(200, Page({Marked("22", "b", 2), Marked("99", "a", 1, "another commit")}, "p2")))
		    .On("FIND_CREATED in 10000 2m page p2", Answer(200, Page({Marked("21", "a", 1)})))
		    .On("READ_MARKERS 1,2 [summary]", Answer(200, Issues({Marked("21", "a", 1), Marked("22", "b", 2)})))
		    .End();
		CHECK(play.Outcomes() == "applied matched,applied matched,skipped");
		CHECK((play.C(1).key == "SUP-21" && play.C(2).key == "SUP-22" && play.C(2).issue_id == "10022"));
		CHECK((play.C(1).mailed == Mailed::YES && play.C(3).mailed == Mailed::NO));
		CHECK(play.flush.ErrorText(false) ==
		      "1 of 3 changes was skipped (not sent); 2 were applied and stay applied (Jira has no rollback). First "
		      "skipped: update of SUP-7: the COMMIT stopped, as the answer to insert of row 1 ('a') was not clear" +
		          SEE);
	}
	SECTION("not found stays unknown, and the text names the commit") {
		Millis asked = play.now;
		int rounds = 0;
		for (auto step = play.flush.Next(play.now); step.kind != Kind::DONE; step = play.flush.Next(play.now)) {
			REQUIRE(step.kind == Kind::FIND_CREATED);
			play.now += step.wait + 100;
			rounds++;
			play.flush.Done(step, Answer(200, Page({})), play.now);
		}
		CHECK(play.now - asked >= 30000);
		CHECK(play.now - asked <= 30200);
		CHECK((rounds > 4 && rounds < 12));
		CHECK(play.Outcomes() == "unknown,unknown,skipped");
		CHECK((play.C(1).mailed == Mailed::NOT_KNOWN && play.C(1).key.empty()));
		CHECK(play.C(2).error_message == "the connection was closed; it may exist in Jira: look for row 2 of commit " +
		                                     COMMIT + " before you run it again");
		CHECK(
		    play.flush.ErrorText(false) ==
		    "The outcome of 2 changes is unknown (the connection was closed). They may exist in Jira: do not run them "
		    "again before you have looked for commit " +
		        COMMIT + ". Of the others, 1 was skipped (not sent)" + SEE);
		CHECK(play.flush.TouchedIssues().empty());
	}
	SECTION("two issues with one marker") {
		play.On("after 1000 FIND_CREATED in 10000 2m",
		        Answer(200, Page({Marked("21", "a", 1), Marked("22", "b", 2), Marked("23", "a", 1)})))
		    .On("READ_MARKERS 2 [summary]", Answer(200, Issues({Marked("22", "b", 2)})))
		    .End();
		CHECK(play.Outcomes() == "unknown,applied matched,skipped");
		CHECK(play.C(1).error_message == "the connection was closed; 2 issues carry its marker, row 1 of commit " +
		                                     COMMIT + ": look at them before you run it again");
		// the scans that follow show them, although nobody can say which one is the row
		CHECK(play.flush.TouchedIssues() == std::vector<std::string> {"10021", "10023", "10022"});
	}
	SECTION("also on two pages") {
		play.On("after 1000 FIND_CREATED in 10000 2m",
		        Answer(200, Page({Marked("21", "a", 1), Marked("22", "b", 2)}, "p2")))
		    .On("FIND_CREATED in 10000 2m page p2", Answer(200, Page({Marked("23", "a", 1)})))
		    .On("READ_MARKERS 2 [summary]", Lost())
		    .End();
		CHECK(play.Outcomes() == "unknown,applied unverifiable,skipped");
	}
}

TEST_CASE("without the ids of the projects a lost create is not looked for", "[flush][create]") {
	auto insert = Insert("a");
	insert.seen.project_id.clear();
	Play play({insert});
	play.Login().On("SEND 1", Lost()).End();
	CHECK(play.Outcomes() == "unknown");
}

TEST_CASE("the second of two INSERTs is settled with its own rows", "[flush][create]") {
	auto second = Insert("a");
	second.statement = 2;
	Play play({Insert("a"), second});
	play.Login()
	    .On("SEND 1", Answer(201, Created({"21"})))
	    .On("SEND 2", Lost())
	    .On("after 1000 FIND_CREATED in 10000 2m", Answer(200, Page({Marked("22", "a", 2), Marked("21", "a", 1)})))
	    .On("READ_MARKERS 1,2 [summary]", Answer(200, Issues({Marked("21", "a", 1), Marked("22", "a", 2)})))
	    .End();
	CHECK(play.Outcomes() == "applied matched,applied matched");
	CHECK((play.C(1).key == "SUP-21" && play.C(2).key == "SUP-22"));
	CHECK(play.flush.ErrorText(true).empty());
	CHECK(play.flush.TouchedIssues() == std::vector<std::string> {"10021", "10022"});
}

TEST_CASE("keys belong to their rows, whatever the order of the answer", "[flush][create]") {
	Play play({Insert("a"), Insert("b")});
	play.Login().On("SEND 1,2", Answer(201, Created({"21", "22"})));
	const std::string read = "READ_MARKERS 1,2 [summary]";
	SECTION("the marker decides") {
		play.On(read, Answer(200, Issues({Marked("21", "b", 2), Marked("22", "a", 1)}))).End();
		CHECK(play.Outcomes() == "applied matched,applied matched");
		CHECK((play.C(1).key == "SUP-22" && play.C(1).issue_id == "10022" && play.C(2).key == "SUP-21"));
	}
	SECTION("without a marker the order and the summary") {
		play.On(read, Answer(200, Issues({Issue("21", R"("summary":"a")"), Issue("22", R"("summary":"x")")}))).End();
		CHECK(play.Outcomes() == "applied matched,applied unverifiable");
		CHECK(play.C(1).key == "SUP-21");
		CHECK(play.C(2).error_message ==
		      "created, but Jira does not show which of the new issues this row is: SUP-22 by the "
		      "order of its answer");
	}
	SECTION("a key that is another row's is not given") {
		play.On(read, Answer(200, Issues({Marked("21", "b", 2)}))).End();
		CHECK(play.Outcomes() == "applied unverifiable,applied matched");
		CHECK((play.C(1).key.empty() && play.C(1).issue_id.empty() && play.C(2).key == "SUP-21"));
		CHECK(play.C(1).error_message ==
		      "created, but Jira does not show which of the new issues this row is: look for row 1 of commit " +
		          COMMIT);
		CHECK(play.flush.TouchedIssues() == std::vector<std::string> {"10021", "10022"});
	}
	SECTION("the reading fails") {
		play.On(read, Answer(503, "{}")).End();
		CHECK(play.Outcomes() == "applied unverifiable,applied unverifiable");
		CHECK(play.C(2).error_message ==
		      "created, but not read back (Jira answered 503: status 503 without a message): "
		      "that SUP-22 is this row rests on the order of its answer");
	}
	CHECK(play.flush.ErrorText(true).empty());
}

TEST_CASE("one bad row of a bulk create", "[flush][create]") {
	const std::string bad = R"({"issues":[{"id":"10021","key":"SUP-21"}],"errors":[{"failedElementNumber":0,"status":)";
	Play play({Insert("a"), Insert("b"), Delete("7")});
	play.Login();
	SECTION("is rejected, and the flush goes on") {
		play.On("SEND 1,2", Answer(201, bad + R"(400,"elementErrors":{"errors":{"summary":"Too long."}}}]})"))
		    .On("READ 3 [project]", Answer(200, Issues({Issue("7")})))
		    .On("SEND 3 look_again", Answer(204))
		    .On("READ_MARKERS 2 [summary]", Answer(200, Issues({Marked("21", "b", 2)})))
		    .End();
		CHECK(play.Outcomes() == "rejected,applied matched,applied");
		CHECK(play.C(1).error_message == "Summary: Too long.");
		CHECK((play.C(1).http_status == 400 && play.C(2).http_status == 201 && play.C(3).http_status == 204));
		CHECK(play.flush.ErrorText(false) ==
		      "Jira rejected 1 of 3 changes; 2 were applied and stay applied (Jira has no rollback). First rejected: "
		      "insert of row 1 ('a'): Summary: Too long" +
		          SEE);
	}
	SECTION("a server error for it stops the flush") {
		play.On("SEND 1,2", Answer(201, bad + "500}]}"))
		    .On("after 1000 FIND_CREATED in 10000 2m", Answer(200, Page({Marked("20", "a", 1), Marked("21", "b", 2)})))
		    .On("READ_MARKERS 1,2 [summary]", Answer(200, Issues({Marked("20", "a", 1), Marked("21", "b", 2)})))
		    .End();
		CHECK(play.Outcomes() == "applied matched,applied matched,skipped");
		CHECK(play.C(1).key == "SUP-20");
	}
}

TEST_CASE("creates go 50 at a time, and never two statements together", "[flush][create]") {
	std::vector<StagedChange> changes(120, Insert("a"));
	for (size_t i = 60; i < 120; i++) {
		changes[i].statement = 2;
	}
	Play play(changes);
	play.Login();
	std::vector<size_t> sizes, read;
	int id = 20;
	for (auto step = play.flush.Next(0); step.kind != Kind::DONE; step = play.flush.Next(0)) {
		std::vector<std::string> answer;
		if (step.kind == Kind::SEND) {
			sizes.push_back(step.changes.size());
			for (size_t i = 0; i < step.changes.size(); i++) {
				answer.push_back(std::to_string(id++));
			}
			play.flush.Done(step, Answer(201, Created(answer)), 0);
			continue;
		}
		REQUIRE(step.kind == Kind::READ_MARKERS);
		read.push_back(step.changes.size());
		for (auto i : step.changes) {
			answer.push_back(Marked(play.C(i + 1).issue_id.substr(3), "a", i + 1));
		}
		play.flush.Done(step, Answer(200, Issues(answer)), 0);
	}
	CHECK(sizes == std::vector<size_t> {50, 10, 50, 10});
	CHECK(read == std::vector<size_t> {60, 60}); // whole requests, at most 100
	CHECK(play.flush.ErrorText(true).empty());
}

// ---- what an answer means

TEST_CASE("each answer to a change", "[flush][answers]") {
	struct Case {
		Reply reply;
		std::string outcomes, message;
	};
	const std::string edited = R"({"id":"1007","key":"SUP-7","fields":{"summary":"new"}})";
	std::vector<Case> cases = {
	    {Answer(200, edited), "applied matched,applied matched", ""},
	    {Answer(201, edited), "unknown,skipped", "Jira's answer 201 does not show the change"},
	    {Answer(200, "{}"), "unknown,skipped", "Jira's answer 200 does not show the change"},
	    {Answer(200, R"({"id":"1008","fields":{}})"), "unknown,skipped", "Jira's answer 200 does not show the change"},
	    {Answer(200, "{\"id\":\"10"), "unknown,skipped", "Jira's answer 200 does not show the change"},
	    {Answer(204), "unknown,skipped", "Jira's answer 204 does not show the change"},
	    {Answer(202, "{}"), "unknown,skipped", "Jira's answer 202 does not show the change"},
	    {Answer(200, PAGE_OF_A_PROXY), "unknown,skipped",
		 "Jira answered 200: expected JSON, got HTML (a wrong site address, a login page or a proxy?)"},
	    {Answer(404, PAGE_OF_A_PROXY), "unknown,skipped",
		 "Jira answered 404: expected JSON, got HTML (a wrong site address, a login page or a proxy?)"},
	    {Answer(429, PAGE_OF_A_PROXY), "unknown,skipped",
		 "Jira answered 429: expected JSON, got HTML (a wrong site address, a login page or a proxy?)"},
	    {Answer(401, PAGE_OF_A_PROXY), "unknown,skipped",
		 "Jira answered 401: expected JSON, got HTML (a wrong site address, a login page or a proxy?)"},
	    {Answer(400), "unknown,skipped", "Jira answered 400: status 400 with an empty body"},
	    {Answer(302, "{}"), "unknown,skipped", "Jira answered 302: status 302 without a message"},
	    {Answer(500, Refusal("Oops")), "unknown,skipped", "Jira answered 500: Oops"},
	    {Answer(503, PAGE_OF_A_PROXY), "unknown,skipped",
		 "Jira answered 503: expected JSON, got HTML (a wrong site address, a login page or a proxy?)"},
	    {Answer(408, Refusal("Slow")), "unknown,skipped", "Jira answered 408: Slow"},
	    {Answer(499, Refusal("Closed")), "unknown,skipped", "Jira answered 499: Closed"},
	    {Answer(404, "{}"), "unknown,skipped", "Jira answered 404: status 404 without a message"},
	    {Lost("no answer within 180 s"), "unknown,skipped", "no answer within 180 s"},
	    {Lost(""), "unknown,skipped", "no answer arrived"},
	    {NotSent(), "skipped,skipped", "not sent: the connection was refused"},
	    {Busy(), "skipped,skipped", "not sent: Jira answered 429: Rate limit exceeded."},
	};
	for (int status : {400, 403, 404, 409, 413, 422}) {
		cases.push_back({Answer(status, Refusal("No.")), "rejected,applied matched", "No."});
	}
	for (auto &c : cases) {
		INFO(c.reply.http_status << " " << c.reply.body << c.reply.cause);
		Play play({Update("7"), Update("8")});
		play.Login().Read("1,2", {Issue("7"), Issue("8")}).On("SEND 1", c.reply);
		if (c.outcomes.find("skipped") == std::string::npos) {
			play.On("SEND 2", Answer(200, R"({"id":"1008","key":"SUP-8","fields":{"summary":"new"}})")).End();
		}
		CHECK(play.Rest().empty());
		CHECK(play.Outcomes() == c.outcomes);
		CHECK(play.C(1).error_message == c.message);
		CHECK(play.C(1).http_status == c.reply.http_status);
		const auto mailed = c.outcomes[0] == 'a' ? Mailed::YES : c.outcomes[0] == 'u' ? Mailed::NOT_KNOWN : Mailed::NO;
		CHECK(play.C(1).mailed == mailed);
		CHECK_FALSE(play.C(1).held_back);
	}
}

TEST_CASE("only 204 says that a delete or transition was made", "[flush][answers]") {
	for (auto &answer : {Answer(200, "{}"), Answer(200, R"({"id":"1007","fields":{}})"), Answer(202), Answer(200)}) {
		INFO(answer.http_status << answer.body);
		Play play({Delete("7")});
		play.Login().On("READ 1 [project]", Answer(200, Issues({Issue("7")}))).On("SEND 1 look_again", answer);
		CHECK(play.Rest().empty());
		CHECK(play.Outcomes() == "unknown");
		Play move({Transit("7", "1", "3", "11")});
		move.Login()
		    .On("READ 1 [project,status]", Answer(200, Issues({Issue("7", StatusField("1"))})))
		    .On("SEND 1 look_again", answer);
		CHECK(move.Rest().empty());
		CHECK(move.Outcomes() == "unknown");
	}
}

TEST_CASE("408 or a page after 50 creates leaves them open", "[flush][create]") {
	for (auto &answer : {Answer(408, Refusal("Slow")), Answer(200, PAGE_OF_A_PROXY)}) {
		Play play(std::vector<StagedChange>(50, Insert("a")));
		play.Login();
		play.flush.Done(play.flush.Next(0), answer, 0);
		CHECK(play.Rest().empty());
		for (auto &c : play.flush.Changes()) {
			CHECK(c.status == Status::UNKNOWN);
		}
	}
}

TEST_CASE("whose login an answer was for", "[flush][login]") {
	const std::string edited = R"({"id":"1007","key":"SUP-7","fields":{"summary":"new"}})";
	const auto unnamed = LoginVerdict::NOT_KNOWN, dead = LoginVerdict::DEAD;
	const std::string dead_login =
	    "Jira no longer accepts the login of secret 'j'. Check its EMAIL and API_TOKEN, then ";
	Play play({Update("7"), Update("8")});
	play.Login().Read("1,2", {Issue("7"), Issue("8")});
	SECTION("a proxy cuts headers") {
		play.On("SEND 1", Answer(404, Refusal(GONE), unnamed))
		    .On("LOGIN", Answer(200, "{}"))
		    .On("SEND 2", Answer(200, R"({"id":"1008","fields":{"summary":"new"}})", unnamed))
		    .On("LOGIN", Answer(200, "{}"))
		    .End();
		CHECK(play.Outcomes() == "rejected,applied matched");
	}
	SECTION("the token died: refused") {
		SECTION("Jira says so") {
			play.On("SEND 1", Answer(404, Refusal(GONE), dead));
		}
		SECTION("with a 401") {
			play.On("SEND 1", Answer(401, Refusal("Who?"), unnamed));
		}
		SECTION("/myself says so") {
			play.On("SEND 1", Answer(404, Refusal(GONE), unnamed)).On("LOGIN", Answer(401, "Who?", unnamed));
		}
		play.End();
		CHECK(play.Outcomes() == "skipped,skipped");
		CHECK(play.C(1).error_message == "not sent: Jira no longer accepts the login of secret 'j'");
		CHECK(play.flush.ErrorText(false) ==
		      dead_login + "run the transaction again. Of 2 changes, 2 were skipped (not sent)" + SEE);
	}
	SECTION("the token died: accepted from nobody") {
		SECTION("Jira says so") {
			play.On("SEND 1", Answer(200, edited, dead));
		}
		SECTION("/myself says so") {
			play.On("SEND 1", Answer(200, edited, unnamed)).On("LOGIN", Answer(401, "", dead));
		}
		play.End();
		CHECK(play.Outcomes() == "applied matched,skipped");
		CHECK(play.C(1).error_message ==
		      "Jira took this change from nobody: it no longer accepts the login of secret 'j'");
		CHECK(play.flush.ErrorText(false) ==
		      dead_login +
		          "send only the skipped changes again. Of 2 changes, 1 was applied and stays applied (Jira has "
		          "no rollback) and 1 was skipped (not sent)" +
		          SEE);
	}
	SECTION("nobody can say") {
		std::string why;
		SECTION("no answer") {
			play.On("SEND 1", Answer(200, edited, unnamed)).On("LOGIN", Lost());
			why = "the connection was closed";
		}
		SECTION("another account") {
			play.On("SEND 1", Answer(404, Refusal(GONE), unnamed)).On("LOGIN", Answer(200, "{}", unnamed));
			why = "it is for another account now";
		}
		CHECK(play.Rest().empty());
		CHECK(play.Outcomes() == "unknown,skipped");
		CHECK(play.C(1).error_message ==
		      "the answer does not say whose login it was for, and /myself did not prove it: " + why);
	}
	SECTION("what is unclear stays unclear, also with a dead login") { // it can have died after the change was made
		play.On("SEND 1", Answer(408, Refusal("Slow"), dead));
		CHECK(play.Rest().empty());
		CHECK(play.Outcomes() == "unknown,skipped");
	}
}

TEST_CASE("creates with a dead login", "[flush][login]") {
	Play play({Insert("a"), Insert("b")});
	play.Login();
	SECTION("refused with a list") {
		play.On("SEND 1,2", Answer(400,
		                           R"({"issues":[],"errors":[{"status":400,"failedElementNumber":0},{"status":400,)"
		                           R"("failedElementNumber":1}]})",
		                           LoginVerdict::DEAD))
		    .End();
		CHECK(play.Outcomes() == "skipped,skipped");
	}
	SECTION("refused as a whole") {
		play.On("SEND 1,2", Answer(401, Refusal("Who?"), LoginVerdict::DEAD)).End();
		CHECK(play.Outcomes() == "skipped,skipped");
		CHECK(play.C(1).error_message == "not sent: Jira no longer accepts the login of secret 'j'");
		CHECK(play.C(1).http_status == 401);
	}
	SECTION("refused, but for a row that nobody can say") {
		play.On("SEND 1,2", Answer(400,
		                           R"({"issues":[],"errors":[{"status":400,"failedElementNumber":0},{"status":500,)"
		                           R"("failedElementNumber":1}]})",
		                           LoginVerdict::DEAD))
		    .End();
		CHECK(play.Outcomes() == "skipped,unknown");
	}
	SECTION("taken from nobody") {
		play.On("SEND 1,2", Answer(201, Created({"21", "22"}), LoginVerdict::DEAD)).End();
		CHECK(play.Outcomes() == "applied unverifiable,applied unverifiable");
		CHECK(play.flush.ErrorText(false).empty());
	}
}

TEST_CASE("the login is asked first", "[flush][login]") {
	Play play({Update("7"), Insert("a")});
	const std::string both = "Of 2 changes, 2 were skipped (not sent)" + SEE;
	const std::string no_contact = "COMMIT could not reach Jira, so nothing was sent: ";
	SECTION("dead") {
		play.On("LOGIN", Answer(401, "Client must be authenticated", LoginVerdict::DEAD)).End();
		CHECK(
		    play.flush.ErrorText(false) ==
		    "Jira did not accept the login of secret 'j', so nothing was sent. Check its EMAIL and API_TOKEN, then run "
		    "the transaction again. " +
		        both);
		CHECK(play.C(1).error_message == "not sent: Jira did not accept the login of secret 'j'");
	}
	SECTION("lost") {
		play.On("LOGIN", Lost()).End();
		CHECK(play.flush.ErrorText(false) == no_contact + "the connection was closed. " + both);
	}
	SECTION("down") {
		play.On("LOGIN", Answer(503, Refusal("Down."), LoginVerdict::NOT_KNOWN)).End();
		CHECK(play.flush.ErrorText(false) == no_contact + "Jira answered 503: Down. " + both);
	}
	SECTION("another account") {
		play.On("LOGIN", Answer(200, "{}", LoginVerdict::NOT_KNOWN)).End();
		CHECK(play.flush.ErrorText(false) ==
		      no_contact + "the login of secret 'j' is for another account now. " + both);
	}
	SECTION("cancelled") {
		play.On("LOGIN", Stopped()).End();
		CHECK(play.flush.ErrorText(false) == "COMMIT was cancelled. " + both);
	}
	SECTION("not even asked") {
		play.flush.NotStarted("external access is disabled");
		play.End();
		CHECK(play.flush.ErrorText(false) == no_contact + "external access is disabled. " + both);
		CHECK(play.C(2).error_message == "not sent: external access is disabled");
	}
	CHECK(play.Outcomes() == "skipped,skipped");
	CHECK(play.flush.TouchedIssues().empty());
}

// ---- reading before writing

TEST_CASE("plain changes are read 100 issues at a time", "[flush][read]") {
	std::vector<StagedChange> changes;
	for (int i = 0; i < 150; i++) {
		auto worklog = Worklog(std::to_string(100 + i));
		changes.push_back(i % 2 ? Update(std::to_string(100 + i)) : worklog);
	}
	changes.push_back(Update("100", "again")); // the same issue: read again when it is its turn
	changes.push_back(Delete("400"));          // read alone, right before
	Play play(changes);
	play.Login();
	auto step = play.flush.Next(0);
	CHECK((step.kind == Kind::READ && step.changes.size() == 100 && step.changes.back() == 99));
	std::vector<std::string> issues;
	for (auto i : step.changes) {
		issues.push_back(Issue(std::to_string(100 + i)));
	}
	play.flush.Done(step, Answer(200, Issues(issues)), 0);
	for (int i = 0; i < 100; i++) {
		step = play.flush.Next(0);
		REQUIRE((step.kind == Kind::SEND && step.changes == std::vector<size_t> {static_cast<size_t>(i)}));
		play.flush.Done(step, Answer(400, Refusal("No")), 0);
	}
	step = play.flush.Next(0);
	CHECK((step.kind == Kind::READ && step.changes.size() == 50));
}

TEST_CASE("an issue that cannot be read is not changed", "[flush][read]") {
	Play play({Update("7"), Update("8")});
	play.Login();
	const std::string read = "READ 1,2 [project,updated]";
	SECTION("gone or hidden: the others go on") {
		play.On(read, Answer(200, Issues({Issue("8")})))
		    .On("SEND 2", Answer(200, R"({"id":"1008","fields":{"summary":"new"}})"))
		    .End();
		CHECK(play.Outcomes() == "rejected,applied matched");
		CHECK((play.C(1).held_back && play.C(1).http_status == 0 && play.C(1).mailed == Mailed::NO));
		CHECK(play.C(1).error_message == "not sent: SUP-7 is gone, or this login may no longer see it");
		CHECK(play.flush.ErrorText(false) ==
		      "1 of 2 changes was not sent; 1 was applied and stays applied (Jira has no rollback). First: update of "
		      "SUP-7: SUP-7 is gone, or this login may no longer see it" +
		          SEE);
	}
	SECTION("gone counts only for our login") {
		play.On(read, Answer(200, Issues({}), LoginVerdict::NOT_KNOWN)).On("LOGIN", Lost()).End();
		CHECK(play.Outcomes() == "skipped,skipped");
	}
	SECTION("the login died") {
		play.On(read, Answer(200, Issues({}), LoginVerdict::DEAD)).End();
		CHECK(play.Outcomes() == "skipped,skipped");
		CHECK(play.C(1).error_message == "not sent: Jira no longer accepts the login of secret 'j'");
	}
	SECTION("Jira could not deliver it") {
		play.On(read, Answer(200, R"({"issues":[)" + Issue("8") +
		                              R"(],"issueErrors":[{"id":"1007","errorMessage":"Timed out."}]})"))
		    .End();
		CHECK(play.Outcomes() == "skipped,skipped");
		CHECK(play.C(1).error_message == "not sent: Jira could not read SUP-7: Timed out.");
		CHECK(play.C(2).error_message == "not sent: the COMMIT stopped, as SUP-7 could not be read");
	}
	SECTION("no usable answer") {
		for (auto &answer : {Lost(), NotSent(), Answer(503, "{}"), Answer(200, PAGE_OF_A_PROXY), Answer(200, "{}"),
		                     Busy(), Answer(200, Issues({Issue("9")})),
		                     Answer(200, R"({"issues":[{"id":"1007","key":"SUP-7"},)"
		                                 R"({"id":"1008","key":"SUP-8"}],"issueErrors":[]})")}) {
			INFO(answer.http_status << answer.body);
			Play other({Update("7"), Update("8")});
			other.Login().On(read, answer).End();
			CHECK(other.Outcomes() == "skipped,skipped");
			CHECK(other.C(1).error_message.find("not sent: Jira could not read SUP-7: ") == 0);
		}
	}
	SECTION("cancelled") {
		play.On(read, Stopped()).End();
		CHECK(play.flush.ErrorText(false) == "COMMIT was cancelled. Of 2 changes, 2 were skipped (not sent)" + SEE);
	}
}

namespace {

StagedChange SeenDelete(const std::string &number, const std::string &updated) {
	auto c = Delete(number);
	c.seen.updated = updated;
	return c;
}

} // namespace

TEST_CASE("an issue that was changed since the DELETE read it is not deleted", "[flush][read]") {
	Play play({SeenDelete("7", "u1"), Update("7"), SeenDelete("8", "u1"), SeenDelete("9", "u1")});
	play.Login(); // all of them before the first change, as deleting one can touch another
	const std::string all = "READ 1,3,4 [project,updated]";
	SECTION("the others go on") {
		play.On(all, Answer(200, Issues({Issue("7"), Issue("8", "", "u2")})))
		    .On("READ 1 [project]", Answer(200, Issues({Issue("7", "", "u5")}))) // our own doing by now
		    .On("SEND 1 look_again", Answer(204))
		    .On("READ 4 [project]", Answer(200, Issues({})))
		    .End();
		CHECK(play.Outcomes() == "applied,rejected,rejected,rejected");
		CHECK(play.C(3).error_message == "not sent: since this statement read SUP-8, it was changed");
		CHECK((play.C(3).held_back && play.C(3).http_status == 0 && play.C(3).mailed == Mailed::NO));
		CHECK(play.C(4).error_message == "not sent: SUP-9 is gone, or this login may no longer see it");
	}
	SECTION("no usable answer: nothing is sent") {
		play.On(all, Lost()).End();
		CHECK(play.Outcomes() == "skipped,skipped,skipped,skipped");
		CHECK(play.C(2).error_message ==
		      "not sent: Jira could not read the issues to delete: the connection was closed");
	}
	SECTION("Jira could not deliver one") {
		play.On(all, Answer(200, R"({"issues":[)" + Issue("7") + "," + Issue("9") +
		                             R"(],"issueErrors":[{"id":"1008","errorMessage":"Timed out."}]})"))
		    .End();
		CHECK(play.Outcomes() == "skipped,skipped,skipped,skipped");
	}
	SECTION("an answer for somebody else counts for nothing") {
		play.On(all, Answer(200, Issues({}), LoginVerdict::NOT_KNOWN)).On("LOGIN", Lost()).End();
		CHECK(play.Outcomes() == "skipped,skipped,skipped,skipped");
	}
	SECTION("the login died") {
		play.On(all, Answer(200, Issues({}), LoginVerdict::DEAD)).End();
		CHECK(play.C(1).error_message == "not sent: Jira no longer accepts the login of secret 'j'");
	}
	SECTION("cancelled") {
		play.On(all, Stopped()).End();
		CHECK(play.flush.ErrorText(false) == "COMMIT was cancelled. Of 4 changes, 4 were skipped (not sent)" + SEE);
	}
}

TEST_CASE("the issues to delete are compared 100 at a time", "[flush][read]") {
	std::vector<StagedChange> changes;
	for (int i = 0; i < 101; i++) {
		changes.push_back(SeenDelete(std::to_string(100 + i), "u1"));
	}
	Play play(changes);
	play.Login();
	for (size_t from : {0, 100}) {
		const auto step = play.flush.Next(0);
		REQUIRE((step.kind == Kind::READ && step.changes.front() == from && step.fields.size() == 2));
		CHECK(step.changes.size() == (from ? 1 : 100));
		std::vector<std::string> issues;
		for (auto i : step.changes) {
			issues.push_back(Issue(std::to_string(100 + i), "", i == 100 ? "u2" : "u1"));
		}
		play.flush.Done(step, Answer(200, Issues(issues)), 0);
	}
	play.On("READ 1 [project]", Stopped()).End();
}

TEST_CASE("an issue that left PROJECTS is not changed", "[flush][read]") {
	SECTION("an edit") {
		Play play({Update("7")});
		play.Login().Read("1", {InHr("7")}).End();
		CHECK(play.Outcomes() == "rejected");
		CHECK(play.C(1).error_message == "not sent: SUP-7 is now in project HR");
	}
	SECTION("a delete, also while Jira asked for a pause") {
		Play play({Delete("7")});
		play.Login()
		    .On("READ 1 [project]", Answer(200, Issues({Issue("7")})))
		    .On("SEND 1 look_again", Busy(3000))
		    .On("after 3000 READ 1 [project]", Answer(200, Issues({InHr("7")})))
		    .End();
		CHECK(play.Outcomes() == "rejected");
		CHECK((play.C(1).held_back && play.C(1).http_status == 0));
	}
}

TEST_CASE("a change that is looked at again is given out a limited number of times", "[flush][read]") {
	auto options = Play::Options();
	options.max_retries = 2;
	Play play({Delete("7"), Update("8")}, options);
	const auto here = Answer(200, Issues({Issue("7")}));
	play.Login().On("READ 1 [project]", here).On("SEND 1 look_again", Busy(-1));
	SECTION("then it is skipped") {
		play.On("after 1000 READ 1 [project]", here)
		    .On("SEND 1 look_again", NotSent())
		    .On("after 2000 READ 1 [project]", here)
		    .On("SEND 1 look_again", Busy())
		    .End();
		CHECK(play.Outcomes() == "skipped,skipped");
		CHECK(play.C(1).error_message == "not sent: Jira answered 429: Rate limit exceeded.");
	}
	SECTION("a pause of the site that kept it from being sent is waited for like a 429") {
		auto paused = NotSent("Jira asked for a pause");
		paused.retry_after = 7000;
		play.On("after 1000 READ 1 [project]", here).On("SEND 1 look_again", paused);
		play.On("after 7000 READ 1 [project]", here).On("SEND 1 look_again", Answer(204));
		CHECK(play.C(1).status == Status::APPLIED);
	}
	SECTION("a pause that is too long") {
		play.On("after 1000 READ 1 [project]", here).On("SEND 1 look_again", Busy(120001)).End();
		CHECK(play.Outcomes() == "skipped,skipped");
	}
	SECTION("or it is made") {
		play.On("after 1000 READ 1 [project]", here).On("SEND 1 look_again", Answer(204));
		play.Read("2", {Issue("8")});
		CHECK(play.C(1).status == Status::APPLIED);
	}
}

// ---- what somebody else changed, and what we did

TEST_CASE("two texts for one issue: the second is not taken for a colleague's", "[flush][expected]") {
	Play play({Describe("7", "a", Doc("old")), Describe("7", "b", Doc("old"))});
	const auto text = [](const std::string &doc) {
		return Answer(200, Issues({Issue("7", R"("description":)" + doc)}));
	};
	const auto stored = [](const std::string &doc) {
		return Answer(200, R"({"id":"1007","fields":{"description":)" + doc + "}}");
	};
	const std::string read = " [project,updated,description]";
	play.Login().On("READ 1" + read, text(Doc("old"))).On("SEND 1 look_again", stored(Doc("a")));
	SECTION("our own") {
		play.On("READ 2" + read, text(Doc("a"))).On("SEND 2 look_again", stored(Doc("b"))).End();
		CHECK(play.Outcomes() == "applied matched,applied matched");
	}
	SECTION("a colleague's in between") {
		play.On("READ 2" + read, text(Doc("c"))).End();
		CHECK(play.Outcomes() == "applied matched,rejected");
		CHECK(play.C(2).error_message ==
		      "not sent: since an earlier change of this COMMIT, the description of SUP-7 was "
		      "changed by somebody else");
	}
}

TEST_CASE("a colleague's text is not overwritten", "[flush][expected]") {
	const std::string read = "READ 1 [project,updated,description]";
	Play play({Describe("7", "new", Doc("old"))});
	play.Login();
	SECTION("changed") {
		play.On(read, Answer(200, Issues({Issue("7", R"("description":)" + Doc("theirs"))}))).End();
		CHECK(play.Outcomes() == "rejected");
		CHECK(play.C(1).error_message == "not sent: since this statement read SUP-7, its description was changed");
	}
	SECTION("the same text, but formatted now") {
		play.On(read, Answer(200, Issues({Issue("7", R"("description":{"type":"doc","version":1,"content":[{"type":)"
		                                             R"("paragraph","content":[{"type":"text","text":"old","marks":[)"
		                                             R"({"type":"strong"}]}]}]})")})))
		    .End();
		CHECK(play.Outcomes() == "rejected");
	}
	SECTION("changed during a pause") {
		play.On(read, Answer(200, Issues({Issue("7", R"("description":)" + Doc("old"))})))
		    .On("SEND 1 look_again", Busy())
		    .On("after 1000 " + read, Answer(200, Issues({Issue("7", R"("description":null)")})))
		    .End();
		CHECK(play.Outcomes() == "rejected");
	}
}

TEST_CASE("nothing and an empty document are the same text", "[flush][expected]") {
	Play play({Describe("7", "new", "null")});
	play.Login()
	    .On("READ 1 [project,updated,description]",
		    Answer(200, Issues({Issue("7", R"("description":{"version":1,"type":"doc","content":[]})")})))
	    .On("SEND 1 look_again", Answer(200, R"({"id":"1007","fields":{"description":)" + Doc("new") + "}}"))
	    .End();
	CHECK(play.Outcomes() == "applied matched");
}

TEST_CASE("two steps of one issue: To Do, In Progress, Done", "[flush][expected]") {
	Play play({Transit("7", "1", "3", "11"), Transit("7", "3", "5")});
	const std::string read = " [project,status]";
	play.Login()
	    .On("READ 1" + read, Answer(200, Issues({Issue("7", StatusField("1"))})))
	    .On("SEND 1 look_again", Answer(204))
	    .On("READ_BACK 1 [status]", Answer(200, Issues({Issue("7", StatusField("3"))})));
	SECTION("the way is chosen at COMMIT") {
		play.On("WAYS 2", Answer(200, Ways({Way("12", "Stop", "1"), Way("31", "Close", "5")})))
		    .On("READ 2" + read, Answer(200, Issues({Issue("7", StatusField("3"))})))
		    .On("SEND 2 look_again", Answer(204));
		CHECK(play.C(2).transition_id == "31");
		play.On("READ_BACK 2 [status]", Answer(200, Issues({Issue("7", StatusField("5"))}))).End();
		CHECK(play.Outcomes() == "applied matched,applied matched");
		CHECK(play.flush.TouchedIssues() == std::vector<std::string> {"1007"});
	}
	SECTION("a colleague was faster") {
		play.On("WAYS 2", Answer(200, Ways({Way("12", "Stop", "3")})))
		    .On("READ 2" + read, Answer(200, Issues({Issue("7", StatusField("1"))})))
		    .End();
		CHECK(play.Outcomes() == "applied matched,rejected");
		CHECK(play.C(2).error_message ==
		      "not sent: since an earlier change of this COMMIT, the status of SUP-7 changed "
		      "from 'In Progress' to 'To Do'");
	}
	SECTION("several ways") {
		play.On("WAYS 2", Answer(200, Ways({Way("31", "Close", "5"), Way("41", "Reject", "5")})))
		    .On("READ 2" + read, Answer(200, Issues({Issue("7", StatusField("3"))})))
		    .End();
		CHECK(play.C(2).error_message == "not sent: 2 transitions lead SUP-7 to 'Done': 'Close' (31), 'Reject' (41). "
		                                 "Choose one: SET jira_transition = 'Close', then run the UPDATE again");
		CHECK(play.C(2).held_back);
	}
	SECTION("the ways do not come") {
		play.On("WAYS 2", Answer(503, "{}")).End();
		CHECK(play.Outcomes() == "applied matched,skipped");
		CHECK(
		    play.C(2).error_message ==
		    "not sent: Jira could not name the transitions of SUP-7: Jira answered 503: status 503 without a message");
	}
	SECTION("the issue is gone") {
		play.On("WAYS 2", Answer(404, Refusal(GONE))).On("READ 2" + read, Answer(200, Issues({}))).End();
		CHECK(play.Outcomes() == "applied matched,rejected");
	}
}

TEST_CASE("Done and back to To Do", "[flush][expected]") {
	Play play({Transit("7", "1", "5", "31"), Transit("7", "1", "1")});
	play.Login()
	    .On("READ 1 [project,status]", Answer(200, Issues({Issue("7", StatusField("1"))})))
	    .On("SEND 1 look_again", Answer(204))
	    .On("READ_BACK 1 [status]", Answer(200, Issues({Issue("7", StatusField("5"))})))
	    .On("WAYS 2", Answer(200, Ways({Way("51", "Reopen", "1")})))
	    .On("READ 2 [project,status]", Answer(200, Issues({Issue("7", StatusField("5"))})))
	    .On("SEND 2 look_again", Answer(204))
	    .On("READ_BACK 2 [status]", Answer(200, Issues({Issue("7", StatusField("1"))})))
	    .End();
	CHECK(play.Outcomes() == "applied matched,applied matched");
}

TEST_CASE("a transition", "[flush][transition]") {
	const std::string read = "READ 1 [project,status]";
	const auto in = [](const std::string &status) {
		return Answer(200, Issues({Issue("7", StatusField(status))}));
	};
	SECTION("a colleague changed the status") {
		Play play({Transit("7", "3", "1", "12")});
		play.Login().On(read, in("5")).End();
		CHECK(play.Outcomes() == "rejected");
		CHECK(play.flush.ErrorText(false) ==
		      "1 of 1 changes was not sent; none was applied. First: transition of SUP-7: since this statement read "
		      "SUP-7, its status changed from 'In Progress' to 'Done'" +
		          SEE);
	}
	SECTION("in that status already: nothing is sent, nobody is mailed") {
		Play play({Transit("7", "5", "5")});
		play.Login().On(read, in("5")).End();
		CHECK(play.Outcomes() == "applied matched");
		CHECK((play.C(1).mailed == Mailed::NO && play.C(1).http_status == 0));
		CHECK(play.flush.TouchedIssues().empty());
	}
	SECTION("only the name of the status is known") {
		auto done = Transit("7", "5", "5");
		done.to_status_id.clear();
		Play play({done});
		play.Login().On(read, in("5")).End();
		CHECK(play.Outcomes() == "applied matched");
	}
	SECTION("fields that would be dropped") {
		auto done = Transit("7", "5", "5", "31");
		done.fields = {Named("resolution", "Duplicate")};
		Play play({done});
		play.Login().On(read, in("5")).End();
		CHECK(play.Outcomes() == "rejected");
		CHECK(play.C(1).error_message ==
		      "not sent: SUP-7 is in status 'Done' already, so no transition can take Resolution along");
	}
	SECTION("ends in another status") {
		Play play({Transit("7", "1", "3", "11")});
		play.Login().On(read, in("1")).On("SEND 1 look_again", Answer(204)).On("READ_BACK 1 [status]", in("5")).End();
		CHECK(play.Outcomes() == "applied different");
		CHECK(play.C(1).error_message == "Jira stored something else than was sent for Status");
		CHECK(play.C(1).error_detail == R"([{"field":"Status","sent":{"id":"3"},"stored":{"id":"5","name":"Done"}}])");
	}
	SECTION("cannot be read afterwards") {
		Play play({Transit("7", "1", "3", "11")});
		play.Login().On(read, in("1")).On("SEND 1 look_again", Answer(204)).On("READ_BACK 1 [status]", Lost()).End();
		CHECK(play.Outcomes() == "applied unverifiable");
		CHECK(play.C(1).error_message == "not read back: the connection was closed");
		CHECK(play.flush.ErrorText(true).empty());
	}
	SECTION("takes along what its screen requires from the edit that follows") {
		auto after = Change(ChangeOp::UPDATE, "7");
		after.fields = {Named("resolution", "Won't Do")};
		Play play({Transit("7", "1", "5"), after});
		play.Login()
		    .On("WAYS 1",
			    Answer(200, Ways({Way("31", "Close", "5", R"("resolution":{"required":true,"name":"Resolution"})")})))
		    .On(read, in("1"))
		    .On("SEND 1 look_again", Answer(204));
		REQUIRE(play.C(1).fields.size() == 1);
		CHECK(play.C(1).fields[0].json == R"({"name":"Won't Do"})");
		play.On("READ_BACK 1 [status,resolution]",
		        Answer(200, Issues({Issue("7", StatusField("5") + R"(,"resolution":{"id":"2","name":"Won't Do"})")})))
		    .Read("2", {Issue("7")})
		    .On("SEND 2", Answer(200, R"({"id":"1007","fields":{"resolution":{"id":"2","name":"Won't Do"}}})"))
		    .End();
		CHECK(play.Outcomes() == "applied matched,applied matched");
	}
	SECTION("a required list that the same statement empties is no value") {
		auto after = Change(ChangeOp::UPDATE, "7");
		after.fields = {Named("components", "x")};
		after.fields[0].json = GENERATE("null", "[]", "\"\"");
		Play play({Transit("7", "1", "5"), after});
		play.Login()
		    .On("WAYS 1",
			    Answer(200, Ways({Way("31", "Close", "5", R"("components":{"required":true,"name":"Components"})")})))
		    .On(read, in("1"));
		CHECK(play.Rest().find("SEND 1") == std::string::npos);
		CHECK(play.C(1).status == Status::REJECTED);
		CHECK(play.C(1).error_message.find("Components") != std::string::npos);
	}
}

TEST_CASE("transitions are verified in blocks after the last change", "[flush][transition]") {
	Play play({Transit("7", "1", "3", "11"), Transit("8", "1", "3", "11")});
	play.Login()
	    .On("READ 1 [project,status]", Answer(200, Issues({Issue("7", StatusField("1"))})))
	    .On("SEND 1 look_again", Answer(204))
	    .On("READ 2 [project,status]", Answer(200, Issues({Issue("8", StatusField("1"))})))
	    .On("SEND 2 look_again", Answer(204))
	    .On("READ_BACK 1,2 [status]", Answer(200, Issues({Issue("8", StatusField("3"))})))
	    .End();
	CHECK(play.Outcomes() == "applied unverifiable,applied matched");
}

TEST_CASE("later changes of a failed issue are skipped, others are not", "[flush]") {
	Play play({Insert("a"), Update("7"), Update("7", "again"), Update("8"), Insert("b"), Delete("7")});
	play.Login()
	    .On("SEND 1", Answer(400, Refusal("No")))
	    .Read("2,4", {Issue("7"), Issue("8")})
	    .On("SEND 2", Answer(403, Refusal("You may not.")))
	    .On("SEND 4", Answer(200, R"({"id":"1008","fields":{"summary":"new"}})"))
	    .On("SEND 5", Answer(201, Created({"21"})))
	    .On("READ_MARKERS 5 [summary]", Answer(200, Issues({Marked("21", "b", 5)})))
	    .End();
	CHECK(play.Outcomes() == "rejected,rejected,skipped,applied matched,applied matched,skipped");
	CHECK(play.C(3).error_message == "not sent: an earlier change of SUP-7 was not applied");
	CHECK(
	    play.flush.ErrorText(false) ==
	    "Jira rejected 2 of 6 changes; 2 were applied and stay applied (Jira has no rollback) and 2 were skipped (not "
	    "sent). First rejected: insert of row 1 ('a'): No" +
	        SEE);
}

TEST_CASE("an issue that this COMMIT has deleted", "[flush]") {
	Play play({Delete("7"), Update("7")});
	play.Login().On("READ 1 [project]", Answer(200, Issues({Issue("7")}))).On("SEND 1 look_again", Answer(204)).End();
	CHECK(play.Outcomes() == "applied,rejected");
	CHECK(play.C(2).error_message == "not sent: this COMMIT has deleted SUP-7 already");
}

// ---- edits

TEST_CASE("an edit after which nothing is as sent", "[flush][edit]") {
	auto both = Update("7");
	both.fields.push_back(Named("priority", "High"));
	Play play({both, Update("7", "again")});
	play.Login()
	    .Read("1", {Issue("7")})
	    .On("SEND 1", Answer(200, R"({"id":"1007","fields":{"summary":"old","priority":{"id":"3","name":"Low"}}})"));
	const std::string read = "READ_BACK 1 [updated]";
	SECTION("and Jira did not touch the issue: it was not made") {
		play.On(read, Answer(200, Issues({Issue("7")}))).End();
		CHECK(play.Outcomes() == "rejected,skipped");
		CHECK((play.C(1).error_message == "Jira accepted the edit but changed nothing" && !play.C(1).held_back));
		CHECK(play.C(1).mailed == Mailed::NO);
	}
	SECTION("but the issue was changed") {
		play.On(read, Answer(200, Issues({Issue("7", "", "u2")})));
		play.Read("2", {Issue("7", "", "u2")})
		    .On("SEND 2", Answer(200, R"({"id":"1007","fields":{"summary":"again"}})"));
		play.End();
		CHECK(play.Outcomes() == "applied different,applied matched");
		CHECK(play.C(1).error_message == "Jira stored something else than was sent for Summary, priority");
		CHECK(play.flush.ErrorText(false).empty());
		CHECK(play.flush.ErrorText(true) == "Jira stored 1 of 2 changes differently than sent; all 2 stay applied, do "
		                                    "not run them again" +
		                                        SEE);
	}
	SECTION("and nobody can compare") {
		play.On(read, Lost()).Read("2", {Issue("7")}).On("SEND 2", Lost());
		CHECK(play.Rest().empty());
		CHECK(play.Outcomes() == "applied different,unknown");
	}
}

TEST_CASE("silent only with the right", "[flush][mails]") {
	auto options = Play::Options();
	options.notify_users = false;
	Play play({Update("7"), Worklog("7"), Comment("7", "x"), Update("8")}, options);
	const std::string edited = R"({"id":"1007","fields":{"summary":"new"}})";
	const std::string logged = R"({"id":"500","timeSpentSeconds":3600})";
	play.Login().Read("1,4", {Issue("7"), Issue("8")});
	SECTION("an administrator") {
		play.On("RIGHTS 10000", Answer(200, RightsOf(true)))
		    .On("SEND 1 silent", Answer(200, edited))
		    .On("SEND 2 silent", Answer(201, logged))
		    .Read("3", {Issue("7")}) // a comment is sent right after a look
		    .On("SEND 3 look_again", Answer(201, R"({"id":"501","body":)" + Doc("x") + "}"))
		    .On("SEND 4 silent", Answer(200, R"({"id":"1008","fields":{"summary":"new"}})"))
		    .End();
		CHECK(play.Outcomes() == "applied matched,applied matched,applied matched,applied matched");
		CHECK((play.C(1).mailed == Mailed::NO && play.C(2).mailed == Mailed::NO));
		CHECK((play.C(3).mailed == Mailed::YES && play.C(3).child_id == "501"));
	}
	SECTION("everybody else, and nobody knows") {
		SECTION("no") {
			play.On("RIGHTS 10000", Answer(200, RightsOf(false)));
		}
		SECTION("lost") {
			play.On("RIGHTS 10000", Lost());
		}
		SECTION("not our login") {
			play.On("RIGHTS 10000", Answer(200, RightsOf(true), LoginVerdict::NOT_KNOWN)).On("LOGIN", Lost());
		}
		play.On("SEND 1", Answer(200, edited)).On("SEND 2", Answer(201, logged));
		play.Read("3", {Issue("7")}).On("SEND 3 look_again", Lost());
		CHECK(play.Rest().empty());
		CHECK(play.Outcomes() == "applied matched,applied matched,unknown,skipped");
		CHECK((play.C(1).mailed == Mailed::YES && play.C(2).mailed == Mailed::YES));
	}
}

// ---- settling

TEST_CASE("a lost edit", "[flush][settle]") {
	Play play({Update("7"), Update("8")});
	play.Login().Read("1,2", {Issue("7"), Issue("8")}).On("SEND 1", Lost());
	const std::string read = "READ_BACK 1 [summary]";
	SECTION("made") {
		play.On(read, Answer(200, Issues({Issue("7", R"("summary":"old")")})))
		    .On("after 2000 " + read, Answer(200, Issues({Issue("7", R"("summary":"new")")})))
		    .End();
		CHECK(play.Outcomes() == "applied matched,skipped");
		CHECK(play.C(1).error_message == "the connection was closed; reading SUP-7 showed that the change was made");
	}
	SECTION("not to be seen") {
		play.On(read, Answer(200, Issues({Issue("7", R"("summary":"old")")})));
		CHECK(play.Rest().empty());
		CHECK(play.Outcomes() == "unknown,skipped");
		CHECK(play.flush.ErrorText(false) ==
		      "The outcome of 1 change is unknown (the connection was closed): check the "
		      "issue before you run it again. Of the others, 1 was skipped (not sent)" +
		          SEE);
		CHECK(play.flush.TouchedIssues() == std::vector<std::string> {"1007"});
	}
}

TEST_CASE("a lost transition needs the status and every field", "[flush][settle]") {
	auto done = Transit("7", "1", "5", "31");
	done.fields = {Named("resolution", "Duplicate")};
	Play play({done});
	play.Login()
	    .On("READ 1 [project,status]", Answer(200, Issues({Issue("7", StatusField("1"))})))
	    .On("SEND 1 look_again", Lost())
	    .On("READ_BACK 1 [status,resolution]",
		    Answer(200, Issues({Issue("7", StatusField("5") + R"(,"resolution":{"id":"1","name":"Done"})")})));
	SECTION("only the status") {
		CHECK(play.Rest().empty());
		CHECK(play.Outcomes() == "unknown");
	}
	SECTION("both") {
		play.On("after 2000 READ_BACK 1 [status,resolution]",
		        Answer(200, Issues({Issue("7", StatusField("5") + R"(,"resolution":{"id":"2","name":"Duplicate"})")})))
		    .End();
		CHECK(play.Outcomes() == "applied matched");
	}
}

TEST_CASE("a lost delete", "[flush][settle]") {
	Play play({Delete("7")});
	play.Login().On("READ 1 [project]", Answer(200, Issues({Issue("7")}))).On("SEND 1 look_again", Lost());
	const std::string read = "READ_BACK 1 [project]";
	const auto gone = Answer(200, Issues({}));
	SECTION("gone, for our login, in a project that it sees") {
		play.On(read, gone).On("PROJECT 10000", Answer(200, PROJECT)).End();
		CHECK(play.Outcomes() == "applied");
		CHECK(play.C(1).error_message == "the connection was closed; SUP-7 is gone");
	}
	SECTION("first there, then gone") {
		play.On(read, Answer(200, Issues({Issue("7")})))
		    .On("after 2000 " + read, gone)
		    .On("PROJECT 10000", Answer(200, PROJECT, LoginVerdict::NOT_KNOWN))
		    .On("LOGIN", Answer(200, "{}"))
		    .End();
		CHECK(play.Outcomes() == "applied");
	}
	SECTION("the token was revoked") {
		SECTION("Jira says so") {
			play.On(read, Answer(200, Issues({}), LoginVerdict::DEAD));
		}
		SECTION("/myself says so") {
			play.On(read, Answer(200, Issues({}), LoginVerdict::NOT_KNOWN)).On("LOGIN", Answer(401, "{}"));
		}
		SECTION("after the reading") {
			play.On(read, gone).On("PROJECT 10000", Answer(404, Refusal("No project"), LoginVerdict::DEAD));
		}
		play.End();
		CHECK(play.Outcomes() == "unknown");
	}
	SECTION("nobody can say whose login found nothing") {
		play.On(read, Answer(200, Issues({}), LoginVerdict::NOT_KNOWN)).On("LOGIN", Lost());
		play.On("after 2000 " + read, gone).On("PROJECT 10000", Answer(200, PROJECT, LoginVerdict::DEAD)).End();
		CHECK(play.Outcomes() == "unknown");
	}
	SECTION("the project vanished") {
		play.On(read, gone).On("PROJECT 10000", Answer(404, Refusal("No project")));
		CHECK(play.Rest().empty());
		CHECK(play.Outcomes() == "unknown");
	}
	SECTION("in issueErrors") {
		play.On(read, Answer(200, R"({"issues":[],"issueErrors":[{"id":"1007","errorMessage":"Later"}]})"));
		CHECK(play.Rest().empty());
		CHECK(play.Outcomes() == "unknown");
	}
	SECTION("still there") {
		for (auto step = play.flush.Next(play.now); step.kind != Kind::DONE; step = play.flush.Next(play.now)) {
			play.now += step.wait + 100;
			play.flush.Done(step, Answer(200, Issues({Issue("7")})), play.now);
		}
		CHECK(play.Outcomes() == "unknown");
	}
}

TEST_CASE("a lost comment is found by its marker", "[flush][settle]") {
	Play play({Comment("7", "x")});
	play.Login().Read("1", {Issue("7")}).On("SEND 1 look_again", Lost());
	const auto comment = [](int id, size_t row) {
		return R"({"id":")" + std::to_string(id) + R"(","body":)" + Doc("x") +
		       R"(,"properties":[{"key":"other","value":1},{"key":"duckdb-jira","value":{"commit":")" + COMMIT +
		       R"(","row":)" + std::to_string(row) + "}}]}";
	};
	const auto list = [](const std::vector<std::string> &comments, size_t start, size_t total) {
		return Answer(200, R"({"startAt":)" + std::to_string(start) + R"(,"maxResults":2,"total":)" +
		                       std::to_string(total) + R"(,"comments":[)" + Joined(comments) + "]}");
	};
	SECTION("on the second page") {
		play.On("FIND_CHILD 1", list({comment(1, 8), R"({"id":"2"})"}, 0, 3))
		    .On("FIND_CHILD 1 from 2", list({comment(3, 1)}, 2, 3))
		    .End();
		CHECK(play.Outcomes() == "applied matched");
		CHECK(play.C(1).child_id == "3");
	}
	SECTION("twice") {
		play.On("FIND_CHILD 1", list({comment(1, 1), comment(2, 1)}, 0, 2)).End();
		CHECK(play.Outcomes() == "unknown");
	}
	SECTION("not") {
		play.On("FIND_CHILD 1", list({comment(1, 2)}, 0, 1));
		CHECK(play.Rest().empty());
		CHECK(play.Outcomes() == "unknown");
	}
}

TEST_CASE("a comment is sent only after a look at its issue", "[flush][comment]") {
	auto elsewhere = Comment("8", "y");
	elsewhere.seen.project_id = "10001"; // where the statement saw it
	Play play({Comment("7", "x"), elsewhere});
	const auto made = Answer(201, R"({"id":"1","body":)" + Doc("x") + "}");
	play.Login().Read("1", {Issue("7")});
	SECTION("each by itself, and again after a 429") {
		play.On("SEND 1 look_again", Busy())
		    .On("after 1000 READ 1 [project,updated]", Answer(200, Issues({Issue("7")})));
		play.On("SEND 1 look_again", made).Read("2", {Issue("8")});
	}
	SECTION("an issue that moved is not commented: there may be customers") {
		play.On("SEND 1 look_again", made).Read("2", {Issue("8")}).End();
		CHECK(play.C(2).error_message == "not sent: SUP-8 is now in project SUP, where a new comment may be shown to a "
		                                 "customer. If it may, send only this comment again");
		CHECK(play.C(2).status == Status::REJECTED);
	}
}

StagedChange Link(const std::string &from, const std::string &to, bool outward = true) {
	auto c = Change(ChangeOp::LINK, from);
	c.table = "links";
	c.linked_id = "100" + to;
	c.linked_key = "SUP-" + to;
	c.link_type = "Blocks";
	c.link_outward = outward;
	return c;
}

std::string LinksOf(const std::string &number, const std::vector<std::string> &links) {
	return Issue(number, R"("issuelinks":[)" + Joined(links) + "]");
}

std::string Entry(const std::string &id, const std::string &end, const std::string &other) {
	return R"({"id":")" + id + R"(","type":{"name":"Blocks","inward":"is blocked by","outward":"blocks"},")" + end +
	       R"(":{"id":"100)" + other + R"(","key":"SUP-)" + other + "\"}}";
}

TEST_CASE("a link", "[flush][link]") {
	Play play({Link("7", "8")});
	const std::string look = "READ 1 [project,updated,issuelinks]", back = "READ_BACK 1 [issuelinks]";
	const auto both = [](const std::vector<std::string> &links) {
		return Answer(200, Issues({LinksOf("7", links), Issue("8", R"("issuelinks":[])")}));
	};
	Reply created = Answer(201);
	play.Login();
	SECTION("made and read back") {
		play.On(look, both({})).On("SEND 1 look_again", created);
		play.On(back, Answer(200, Issues({LinksOf("7", {Entry("5", "outwardIssue", "8")})}))).End();
		CHECK(play.Outcomes() == "applied matched");
		CHECK(play.flush.TouchedIssues() == std::vector<std::string> {"1007", "1008"});
	}
	SECTION("the other way round is something else") {
		play.On(look, both({})).On("SEND 1 look_again", created);
		play.On(back, Answer(200, Issues({LinksOf("7", {Entry("5", "inwardIssue", "8")})}))).End();
		CHECK(play.Outcomes() == "applied different");
	}
	SECTION("lost, and there now") {
		play.On(look, both({})).On("SEND 1 look_again", Lost());
		play.On(back, Answer(200, Issues({LinksOf("7", {Entry("5", "outwardIssue", "8")})}))).End();
		CHECK(play.Outcomes() == "applied matched");
		CHECK(play.C(1).child_id == "5");
	}
	SECTION("lost, but it was there before") {
		// it is there either way: Jira makes no second one (J-160)
		play.On(look, both({Entry("5", "outwardIssue", "8")})).On("SEND 1 look_again", Lost());
		play.On(back, Answer(200, Issues({LinksOf("7", {Entry("5", "outwardIssue", "8")})}))).End();
		CHECK(play.Outcomes() == "applied matched");
	}
	SECTION("the other end is gone") {
		play.On(look, Answer(200, Issues({LinksOf("7", {})}))).End();
		CHECK(play.C(1).error_message == "not sent: SUP-8 is gone, or this login may no longer see it");
	}
	SECTION("the other end left PROJECTS") {
		play.On(look, Answer(200, Issues({LinksOf("7", {}), InHr("8")}))).End();
		CHECK(play.C(1).error_message == "not sent: SUP-8 is now in project HR");
	}
	SECTION("its links cannot be read") {
		play.On(look, Answer(200, Issues({Issue("7", R"("issuelinks":"many")"), Issue("8")}))).End();
		CHECK(play.C(1).error_message == "not sent: Jira could not read SUP-7: its links cannot be read");
		CHECK(play.Outcomes() == "skipped");
	}
	SECTION("the other end comes without its project") {
		play.On(look, Answer(200, Issues({LinksOf("7", {}), R"({"id":"1008","key":"SUP-8","fields":{}})"}))).End();
		CHECK(play.C(1).error_message ==
		      "not sent: Jira could not read SUP-7: the answer does not say in which project SUP-8 is");
	}
	SECTION("Jira does not show it") {
		play.On(look, both({})).On("SEND 1 look_again", created);
		play.On(back, Answer(200, Issues({LinksOf("7", {})}))).End();
		CHECK(play.Outcomes() == "applied different");
		CHECK(play.C(1).error_message == "Jira does not show the link on SUP-7");
	}
	SECTION("Jira does not bring its links") {
		play.On(look, both({})).On("SEND 1 look_again", created);
		play.On(back, Answer(200, Issues({}))).End();
		CHECK(play.Outcomes() == "applied unverifiable");
		CHECK(play.C(1).error_message == "not read back: Jira did not bring the links of SUP-7");
	}
}

TEST_CASE("a link and a delete of one of its ends in one COMMIT", "[flush][link]") {
	const std::string end = GENERATE("7", "8");
	SECTION("deleted first") {
		Play play({Delete(end), Link("7", "8")});
		play.Login().On("READ 1 [project]", Answer(200, Issues({Issue(end)})));
		play.On("SEND 1 look_again", Answer(204));
		if (end == "8") { // only then there is something to read
			play.On("READ 2 [project,updated,issuelinks]", Answer(200, Issues({LinksOf("7", {})})));
		}
		play.End();
		CHECK(play.Outcomes() == "applied,rejected");
		CHECK(play.C(2).error_message == "not sent: this COMMIT has deleted SUP-" + end + " already");
	}
	SECTION("deleted later: the link went with it, and nobody changed anything") {
		Play play({Link("7", "8"), Delete(end)});
		play.Login().On("READ 1 [project,updated,issuelinks]",
		                Answer(200, Issues({LinksOf("7", {}), Issue("8", R"("issuelinks":[])")})));
		play.On("SEND 1 look_again", Answer(201));
		play.On("READ 2 [project]", Answer(200, Issues({Issue(end)}))).On("SEND 2 look_again", Answer(204));
		play.End();
		CHECK(play.Outcomes() == "applied unverifiable,applied");
		CHECK(play.C(1).error_message == "not read back: this COMMIT has deleted SUP-" + end);
		CHECK(play.flush.ErrorText(true).empty());
	}
	SECTION("perhaps deleted later") {
		Play play({Link("7", "8"), Delete(end)});
		play.Login().On("READ 1 [project,updated,issuelinks]",
		                Answer(200, Issues({LinksOf("7", {}), Issue("8", R"("issuelinks":[])")})));
		play.On("SEND 1 look_again", Answer(201));
		play.On("READ 2 [project]", Answer(200, Issues({Issue(end)}))).On("SEND 2 look_again", Lost());
		play.Rest();
		CHECK(play.Outcomes() == "applied unverifiable,unknown");
		CHECK(play.C(1).error_message == "not read back: it is not known whether this COMMIT has deleted SUP-" + end);
	}
}

// ---- files

StagedChange Upload(const std::string &number, const std::string &bytes = "<a/>", const std::string &name = "a.xml") {
	auto c = Change(ChangeOp::UPLOAD, number);
	c.table = "uploads";
	c.filename = c.summary = name;
	c.media_type = "text/xml";
	auto content = std::make_shared<FileContent>();
	content->bytes = bytes;
	c.content = content;
	return c;
}

std::string File(const std::string &id, const std::string &name = "a.xml", size_t size = 4,
                 const std::string &account = "me") {
	return R"({"id":")" + id + R"(","filename":")" + name + R"(","author":{"accountId":")" + account + R"("},"size":)" +
	       std::to_string(size) + "}";
}

std::string FilesOf(const std::string &number, const std::vector<std::string> &files) {
	return Issue(number, R"("attachment":[)" + Joined(files) + "]");
}

TEST_CASE("an upload that is lost before Jira has it stays unknown", "[flush][upload]") {
	Play play({Upload("7")});
	play.Login();
	for (auto step = play.flush.Next(play.now); step.kind != Kind::DONE; step = play.flush.Next(play.now)) {
		play.now += step.wait + 100;
		play.flush.Done(step, step.kind == Kind::SEND ? Lost() : Answer(200, Issues({FilesOf("7", {})})), play.now);
	}
	CHECK(play.Outcomes() == "unknown");
}

const std::string LOOK_FILES = " [project,attachment]", FILES_AGAIN = "READ_BACK 1 [attachment]";

Reply Files(const std::string &number, const std::vector<std::string> &files) {
	return Answer(200, Issues({FilesOf(number, files)}));
}

Reply Content(const std::string &bytes) {
	auto reply = Answer(200, bytes);
	reply.json = false;
	return reply;
}

TEST_CASE("an upload is verified by its answer", "[flush][upload]") {
	Play play({Upload("7")});
	play.Login().On("READ 1" + LOOK_FILES, Files("7", {File("4")}));
	SECTION("as sent") {
		play.On("SEND 1 look_again", Answer(200, "[" + File("5") + "]")).End();
		CHECK(play.Outcomes() == "applied matched");
		CHECK((play.C(1).child_id == "5" && play.C(1).http_status == 200 && play.C(1).mailed == Mailed::YES));
		CHECK(play.C(1).error_message.empty());
		CHECK(play.flush.ErrorText(true).empty());
		CHECK(play.flush.TouchedIssues() == std::vector<std::string> {"1007"});
	}
	SECTION("under another name") {
		play.On("SEND 1 look_again", Answer(200, "[" + File("5", "a (1).xml") + "]")).End();
		CHECK(play.Outcomes() == "applied different");
		CHECK(play.C(1).child_id == "5");
		CHECK(play.C(1).error_message == "Jira stored something else than was sent for filename");
		CHECK(play.C(1).error_detail == R"([{"field":"filename","sent":"a.xml","stored":"a (1).xml"}])");
		CHECK(play.flush.ErrorText(false).empty());
		CHECK(play.flush.ErrorText(true) ==
		      "Jira stored 1 of 1 changes differently than sent; it stays applied, do not run it again" + SEE);
	}
	SECTION("cut off, or by somebody else") {
		play.On("SEND 1 look_again", Answer(200, "[" + File("5", "a.xml", 3, "you") + "]")).End();
		CHECK(play.C(1).error_message == "Jira stored something else than was sent for size, author");
	}
	SECTION("only the id") {
		play.On("SEND 1 look_again", Answer(200, R"([{"id":"5"}])")).End();
		CHECK(play.Outcomes() == "applied unverifiable");
		CHECK(play.C(1).child_id == "5");
	}
}

TEST_CASE("without our account an upload is made, but its author cannot be checked", "[flush][upload]") {
	auto options = Play::Options();
	options.account_id.clear();
	Play play({Upload("7")}, options);
	play.Login().On("READ 1" + LOOK_FILES, Files("7", {}));
	SECTION("made") {
		play.On("SEND 1 look_again", Answer(200, "[" + File("5") + "]")).End();
		CHECK(play.Outcomes() == "applied unverifiable");
	}
	SECTION("lost: nothing can be proven, so nothing is asked") {
		play.On("SEND 1 look_again", Lost()).End();
		CHECK(play.Outcomes() == "unknown");
		CHECK(play.C(1).error_message ==
		      "the connection was closed; it may be in Jira: look for 'a.xml' among the attachments of SUP-7 before "
		      "you run it again; it could not be looked for: the account of the login is not known");
	}
}

TEST_CASE("an upload is sent only after a look at its issue", "[flush][upload]") {
	Play play({Upload("7"), Upload("8")});
	play.Login();
	const std::string look = "READ 1" + LOOK_FILES;
	SECTION("a list that is missing or malformed is not an empty one") {
		for (std::string files :
		     {R"("summary":"x")", R"("attachment":null)", R"("attachment":{})", R"("attachment":[7])",
		      R"("attachment":[{"filename":"a.xml"}])", R"("attachment":[{"id":""}])"}) {
			INFO(files);
			Play other({Upload("7"), Upload("8")});
			other.Login().On(look, Answer(200, Issues({Issue("7", files)})));
			other.On("READ 2" + LOOK_FILES, Files("8", {})).On("SEND 2 look_again", Answer(200, "[" + File("5") + "]"));
			CHECK(other.Rest().empty());
			CHECK(other.Outcomes() == "rejected,applied matched");
			CHECK(other.C(1).error_message == "not sent: Jira could not read SUP-7: its attachments cannot be read");
			CHECK((other.C(1).held_back && other.C(1).mailed == Mailed::NO));
			CHECK(other.flush.ErrorText(false) ==
			      "1 of 2 changes was not sent; 1 was applied and stays applied (Jira has no rollback). First: upload "
			      "of 'a.xml' to SUP-7: Jira could not read SUP-7: its attachments cannot be read" +
			          SEE);
		}
	}
	SECTION("a list that cannot be read: no other file goes to this issue") {
		Play other({Upload("7"), Upload("7"), Upload("8")});
		other.Login().On(look, Answer(200, Issues({Issue("7", R"("summary":"x")")})));
		other.On("READ 3" + LOOK_FILES, Files("8", {})).On("SEND 3 look_again", Answer(200, "[" + File("5") + "]"));
		CHECK(other.Rest().empty());
		CHECK(other.Outcomes() == "rejected,skipped,applied matched");
		CHECK(other.C(2).error_message == "not sent: an earlier change of SUP-7 was not applied");
	}
	SECTION("no answer at all is about the site: the COMMIT stops") {
		play.On(look, Answer(500, "")).End();
		CHECK(play.Outcomes() == "skipped,skipped");
		CHECK(play.C(2).error_message == "not sent: the COMMIT stopped, as SUP-7 could not be read");
	}
	SECTION("gone: the others go on") {
		play.On(look, Answer(200, Issues({}))).On("READ 2" + LOOK_FILES, Files("8", {}));
		CHECK(play.C(1).error_message == "not sent: SUP-7 is gone, or this login may no longer see it");
		CHECK((play.C(1).held_back && play.C(1).mailed == Mailed::NO));
	}
	SECTION("again after a 429") {
		play.On(look, Files("7", {}))
		    .On("SEND 1 look_again", Busy())
		    .On("after 1000 " + look, Files("7", {File("4")}))
		    .On("SEND 1 look_again", Lost())
		    .On(FILES_AGAIN, Files("7", {File("4")})); // of a colleague's program with our login, in the pause
		CHECK(play.Rest().empty());
		CHECK(play.Outcomes() == "unknown,skipped");
	}
	SECTION("outside PROJECTS") {
		play.On(look, Answer(200, Issues({InHr("7")})));
		CHECK(play.Rest().empty());
		// its files were not in the answer
		CHECK(play.C(1).error_message == "not sent: Jira could not read SUP-7: its attachments cannot be read");
	}
}

TEST_CASE("a name that turns the text around, or is long, stands in no text as it is", "[flush][upload]") {
	auto upload = Upload("7");
	upload.filename = upload.summary = "a\xE2\x80\xAEgpj.xml" + std::string(120, 'x');
	const std::string shown = "'agpj.xml" + std::string(92, 'x') + "...'";
	Play play({upload});
	play.Login().On("READ 1" + LOOK_FILES, Files("7", {}));
	SECTION("refused") {
		play.On("SEND 1 look_again", Answer(413, "Maximum upload size exceeded"));
		play.Rest();
		CHECK(play.C(1).status == ChangeStatus::REJECTED);
		CHECK(play.flush.ErrorText(false).find("upload of " + shown + " to SUP-7: ") != std::string::npos);
	}
	SECTION("lost") {
		play.On("SEND 1 look_again", Lost());
		play.Rest();
		CHECK(play.C(1).error_message.find("look for " + shown + " among") != std::string::npos);
	}
}

TEST_CASE("the summary of a refused issue is shown like a file's name", "[flush][create]") {
	Play play({Insert("a\xE2\x80\xAE\nb")});
	play.Login();
	const auto step = play.flush.Next(play.now);
	REQUIRE(step.kind == Kind::SEND);
	play.flush.Done(step, Answer(400, R"({"errorMessages":["No"],"errors":{}})"), play.now);
	play.Rest();
	CHECK(play.flush.ErrorText(false).find("insert of row 1 ('ab'): No") != std::string::npos);
}

TEST_CASE("an issue that moved gets no file", "[flush][upload]") {
	const std::string look = "READ 1" + LOOK_FILES;
	SECTION("outside PROJECTS") {
		Play play({Upload("7")});
		play.Login()
		    .On(look, Answer(200, Issues({R"({"id":"1007","key":"HR-9","fields":{"project":{"id":"10002",)"
			                              R"("key":"HR"},"attachment":[]}})"})))
		    .End();
		CHECK(play.C(1).error_message == "not sent: SUP-7 is now in project HR");
		CHECK((play.C(1).held_back && play.Outcomes() == "rejected"));
	}
	SECTION("to another project: there may be customers") {
		auto upload = Upload("7");
		upload.seen.project_id = "10001"; // where the statement saw it
		Play play({upload});
		play.Login().On(look, Files("7", {})).End();
		CHECK(play.C(1).error_message == "not sent: SUP-7 is now in project SUP, where a new file may be shown to a "
		                                 "customer. If it may, send only this file again");
		CHECK((play.C(1).held_back && play.Outcomes() == "rejected"));
	}
}

TEST_CASE("each answer to an upload", "[flush][upload][answers]") {
	struct Case {
		Reply reply;
		std::string outcome, message;
	};
	const auto unnamed = LoginVerdict::NOT_KNOWN;
	const std::string html = "expected JSON, got HTML (a wrong site address, a login page or a proxy?)",
	                  too_large = "Maximum upload size exceeded",
	                  problem = R"({"title":"Payload Too Large","detail":"Maximum upload size exceeded"})",
	                  look = "; it may be in Jira: look for 'a.xml' among the attachments of SUP-7 before you run it "
	                         "again";
	std::vector<Case> cases = {
	    {Answer(200, "[]"), "unknown", "Jira's answer 200 does not show the change" + look},
	    {Answer(200, "{}"), "unknown", "Jira's answer 200 does not show the change" + look},
	    {Answer(200, "[{}]"), "unknown", "Jira's answer 200 does not show the change" + look},
	    {Answer(200, "[" + File("5") + "," + File("6") + "]"), "unknown",
		 "Jira's answer 200 does not show the change" + look},
	    {Answer(201, "[" + File("5") + "]"), "unknown", "Jira's answer 201 does not show the change" + look},
	    {Answer(204), "unknown", "Jira's answer 204 does not show the change" + look},
	    {Answer(200, PAGE_OF_A_PROXY), "unknown", "Jira answered 200: " + html + look},
	    {Answer(413, PAGE_OF_A_PROXY), "unknown", "Jira answered 413: " + html + look},
	    {Answer(413, too_large, unnamed), "unknown", "Jira answered 413: " + too_large + look},
	    {Answer(413, problem, unnamed), "unknown", "Jira answered 413: Payload Too Large: " + too_large + look},
	    {Answer(413, too_large, LoginVerdict::DEAD), "unknown", "Jira answered 413: " + too_large + look},
	    {Answer(401, "Who?"), "unknown", "Jira answered 401: Who?" + look},
	    {Answer(403, "No"), "unknown", "Jira answered 403: No" + look},
	    {Answer(302), "unknown", "Jira answered 302: status 302 with an empty body" + look},
	    {Answer(503, Refusal("Down")), "unknown", "Jira answered 503: Down" + look},
	    {Answer(401, Refusal("Who?")), "skipped", "not sent: Jira no longer accepts the login of secret 'j'"},
	    {Answer(429, Refusal("Later")), "skipped", "not sent: Jira answered 429: Later"},
	    {NotSent(), "skipped", "not sent: the connection was refused"},
	    {Answer(403, Refusal("You may not.")), "rejected", "You may not."},
	    {Answer(413, too_large), "rejected", too_large},
	    {Answer(413, problem), "rejected", "Payload Too Large: " + too_large},
	    {Answer(400, "The name\r\n is \x01 too long "), "rejected", "The name is too long"},
	    {Answer(404, "XSRF check failed"), "rejected", "XSRF check failed"},
	    {Answer(404, Refusal(GONE)), "rejected", GONE},
	    {Answer(400), "rejected", "status 400 with an empty body"},
	    {Answer(400, "{}"), "rejected", "status 400 without a message"},
	};
	auto options = Play::Options();
	options.max_retries = 0;
	for (auto &c : cases) {
		INFO(c.reply.http_status << " " << c.reply.body);
		Play play({Upload("7")}, options);
		play.Login().On("READ 1" + LOOK_FILES, Files("7", {})).On("SEND 1 look_again", c.reply);
		CHECK(play.Rest().empty());
		CHECK(play.Outcomes() == c.outcome);
		CHECK(play.C(1).error_message == c.message);
		CHECK(play.C(1).http_status == c.reply.http_status);
		CHECK_FALSE(play.C(1).held_back);
	}
}

TEST_CASE("what Jira says about a file is short and holds no token", "[flush][upload][texts]") {
	auto options = Play::Options();
	options.redact = [](const std::string &text) {
		auto out = text;
		for (size_t at; (at = out.find("s3cret-token")) != std::string::npos;) {
			out.replace(at, 12, "***");
		}
		return out;
	};
	const std::string filler(294, 'x');
	for (auto &body : {filler + "s3cret-token and more", R"({"detail":")" + filler + R"(s3cret\u002dtoken and more"})",
	                   Refusal(filler + R"(s3cret\u002dtoken and more)")}) {
		Play play({Upload("7")}, options);
		play.Login().On("READ 1" + LOOK_FILES, Files("7", {})).On("SEND 1 look_again", Answer(413, body)).End();
		CHECK(play.C(1).error_message == filler + "*** an...");
	}
}

TEST_CASE("a lost upload", "[flush][upload][settle]") {
	Play play({Upload("7"), Upload("8")});
	play.Login().On("READ 1" + LOOK_FILES, Files("7", {File("4")})).On("SEND 1 look_again", Lost());
	const std::string load = "DOWNLOAD 1 5 of 4", again = "after 2000 " + FILES_AGAIN;
	const std::string lost = "the connection was closed; ", ours = "a new file on SUP-7 has its name and size";
	const std::string look = lost + "it may be in Jira: look for 'a.xml' among the attachments of SUP-7 before you run "
	                                "it again";
	SECTION("Jira had it") {
		play.On(FILES_AGAIN, Files("7", {File("4")}))
		    .On(again, Files("7", {File("4"), File("5")}))
		    .On(load, Content("<a/>"))
		    .End();
		CHECK(play.Outcomes() == "applied matched,skipped");
		CHECK((play.C(1).child_id == "5" && play.C(1).mailed == Mailed::YES));
		CHECK(play.C(1).error_message == lost + "a new file on SUP-7 has its name, size and content");
	}
	SECTION("it was there before, or is somebody else's") {
		play.On(FILES_AGAIN, Files("7", {File("4"), File("5", "a.xml", 4, "you"), File("6", "b.xml"),
		                                 File("8", "a.xml", 5), R"({"id":"9","filename":"a.xml","size":4})"}));
		CHECK(play.Rest().empty());
		CHECK(play.Outcomes() == "unknown,skipped");
		CHECK(play.C(1).error_message == look);
		CHECK((play.C(1).child_id.empty() && play.C(1).mailed == Mailed::NOT_KNOWN));
		CHECK(play.flush.ErrorText(true) ==
		      "The outcome of 1 change is unknown (the connection was closed): look for 'a.xml' among the attachments "
		      "of SUP-7 before you run it again, as that would attach it a second time. Of the others, 1 was skipped "
		      "(not sent)" +
		          SEE);
	}
	SECTION("other bytes") {
		play.On(FILES_AGAIN, Files("7", {File("5")})).On(load, Content("<b/>")).End();
		CHECK(play.Outcomes() == "unknown,skipped");
		CHECK(play.C(1).error_message ==
		      lost + ours + ", but another content: look at the attachments of SUP-7 before you run it again");
		CHECK(play.C(1).child_id.empty());
	}
	SECTION("several") {
		play.On(FILES_AGAIN, Files("7", {File("5"), File("6")})).End();
		CHECK(play.Outcomes() == "unknown,skipped");
		CHECK(play.C(1).error_message ==
		      lost + "2 new files on SUP-7 have its name and size: look at them before you run it again");
	}
	SECTION("the download fails, and works later") {
		play.On(FILES_AGAIN, Files("7", {File("5")}))
		    .On(load, Answer(503, Refusal("Down")))
		    .On(again, Files("7", {File("5")}))
		    .On(load, Content("<a/>"))
		    .End();
		CHECK(play.Outcomes() == "applied matched,skipped");
	}
	SECTION("the download never works") {
		struct Case {
			Reply reply;
			std::string why;
		};
		for (auto &c : std::vector<Case> {
		         {Lost(), "the connection was closed"},
		         {NotSent(), "the connection was refused"},
		         {Answer(404, Refusal("Gone")), "Jira answered 404: Gone"},
		         {Content("<a/"), "Jira's answer 200 does not bring all of it"}, // and the text shows no content
		         {Answer(303), "Jira's answer 303 does not bring all of it"},
		         {Answer(206, "<a/>"), "Jira's answer 206 does not bring all of it"}}) {
			Play other({Upload("7")});
			other.Login().On("READ 1" + LOOK_FILES, Files("7", {})).On("SEND 1 look_again", Lost());
			int downloads = 0;
			for (auto step = other.flush.Next(other.now); step.kind != Kind::DONE; step = other.flush.Next(other.now)) {
				REQUIRE((step.kind == Kind::DOWNLOAD || step.kind == Kind::READ_BACK));
				CHECK(step.until == 5000 + 300 + 30000);
				downloads += step.kind == Kind::DOWNLOAD;
				other.now += step.wait + 100;
				other.flush.Done(step, step.kind == Kind::DOWNLOAD ? c.reply : Files("7", {File("5")}), other.now);
			}
			CHECK((downloads > 3 && downloads < 12));
			CHECK(other.Outcomes() == "unknown");
			CHECK(other.C(1).error_message ==
			      lost + ours + ", but it could not be compared (" + c.why + "): look at it before you run it again");
		}
	}
	SECTION("a list that cannot be read is not one without the file") {
		play.On(FILES_AGAIN, Answer(200, Issues({Issue("7")})))
		    .On(again, Files("7", {File("5"), "7"}))
		    .On("after 4000 " + FILES_AGAIN, Files("7", {File("5")}))
		    .On(load, Content("<a/>"))
		    .End();
		CHECK(play.Outcomes() == "applied matched,skipped");
	}
	SECTION("cancelled while looking: it is looked for all the same") {
		play.On(FILES_AGAIN, Files("7", {File("5")})).On(load, Stopped());
		play.On(again, Files("7", {File("5")}));
		SECTION("once") {
			play.On(load, Content("<a/>")).End();
			CHECK(play.Outcomes() == "applied matched,skipped");
		}
		SECTION("twice") {
			play.On(load, Stopped()).End();
			CHECK(play.Outcomes() == "unknown,skipped");
		}
	}
	SECTION("the login dies") {
		play.On(FILES_AGAIN, Files("7", {File("5")})).On(load, Answer(401, "", LoginVerdict::DEAD)).End();
		CHECK(play.Outcomes() == "unknown,skipped");
	}
}

TEST_CASE("an empty file is compared like any other", "[flush][upload][settle]") {
	Play play({Upload("7", "")});
	play.Login().On("READ 1" + LOOK_FILES, Files("7", {})).On("SEND 1 look_again", Lost());
	play.On(FILES_AGAIN, Files("7", {File("5", "a.xml", 0)})).On("DOWNLOAD 1 5 of 0", Content("")).End();
	CHECK(play.Outcomes() == "applied matched");
}

TEST_CASE("two equal uploads to one issue", "[flush][upload]") {
	Play play({Upload("7"), Upload("7")});
	play.Login().On("READ 1" + LOOK_FILES, Files("7", {}));
	const std::string look = "READ 2" + LOOK_FILES, files = "READ_BACK 2 [attachment]";
	SECTION("the second is lost: the first one's file does not stand for it") {
		play.On("SEND 1 look_again", Answer(200, "[" + File("5") + "]"));
		play.On(look, Files("7", {})); // Jira does not show the first one yet
		play.On("SEND 2 look_again", Lost()).On(files, Files("7", {File("5")}));
		SECTION("and never comes") {
			CHECK(play.Rest().empty());
			CHECK(play.Outcomes() == "applied matched,unknown");
		}
		SECTION("and comes") {
			play.On("after 2000 " + files, Files("7", {File("5"), File("6")}))
			    .On("DOWNLOAD 2 6 of 4", Content("<a/>"))
			    .End();
			CHECK(play.Outcomes() == "applied matched,applied matched");
			CHECK((play.C(1).child_id == "5" && play.C(2).child_id == "6"));
			CHECK(play.flush.ErrorText(true).empty());
		}
	}
	SECTION("the first is refused: the second is skipped") {
		play.On("SEND 1 look_again", Answer(413, "Maximum upload size exceeded")).End();
		CHECK(play.Outcomes() == "rejected,skipped");
		CHECK(play.C(2).error_message == "not sent: an earlier change of SUP-7 was not applied");
		CHECK(play.flush.ErrorText(false) ==
		      "Jira rejected 1 of 2 changes; none was applied and 1 was skipped (not sent). First rejected: upload of "
		      "'a.xml' to SUP-7: Maximum upload size exceeded" +
		          SEE);
	}
}

// ---- stopping

TEST_CASE("cancelled", "[flush][cancel]") {
	Play play({Update("7"), Update("8"), Update("9")});
	play.Login().Read("1,2,3", {Issue("7"), Issue("8"), Issue("9")});
	const auto edited = Answer(200, R"({"id":"1007","fields":{"summary":"new"}})");
	const std::string cancelled =
	    "COMMIT was cancelled. Of 3 changes, 1 was applied and stays applied (Jira has no rollback) and 2 were skipped "
	    "(not sent)" +
	    SEE;
	SECTION("between two requests") {
		play.On("SEND 1", edited);
		play.flush.Cancel();
		play.End();
		CHECK(play.Outcomes() == "applied matched,skipped,skipped");
		CHECK(play.C(2).error_message == "not sent: COMMIT was cancelled");
		CHECK(play.flush.ErrorText(false) == cancelled);
	}
	SECTION("in a pause of a write") {
		play.On("SEND 1", edited).On("SEND 2", Stopped()).End();
		CHECK(play.flush.ErrorText(false) == cancelled);
	}
	SECTION("while a change is out: its answer still counts") {
		const auto step = play.flush.Next(play.now);
		play.flush.Cancel();
		play.flush.Done(step, edited, play.now);
		play.End();
		CHECK(play.flush.ErrorText(false) == cancelled);
	}
	SECTION("what is lost is looked for all the same") {
		play.On("SEND 1", Lost());
		play.flush.Cancel();
		play.On("READ_BACK 1 [summary]", Answer(200, Issues({Issue("7", R"("summary":"new")")}))).End();
		CHECK(play.flush.ErrorText(false) == cancelled);
	}
	SECTION("a second time while looking") {
		play.On("SEND 1", Lost()).On("READ_BACK 1 [summary]", Stopped());
		play.On("after 2000 READ_BACK 1 [summary]", Stopped()).End();
		CHECK(play.Outcomes() == "unknown,skipped,skipped");
	}
}

TEST_CASE("only the looking for a lost change has an end", "[flush][lost]") {
	Play play({Insert("a")});
	const auto login = play.flush.Next(play.now);
	CHECK(login.until == -1);
	play.flush.Done(login, Answer(200, "{}"), play.now);
	const auto sent = play.flush.Next(play.now);
	CHECK(sent.until == -1);
	play.flush.Done(sent, Lost(), play.now);
	for (int i = 0; i < 3; i++) {
		const auto look = play.flush.Next(play.now);
		REQUIRE(look.kind == Kind::FIND_CREATED);
		CHECK(look.until == 5000 + 30000);
		CHECK(play.now + look.wait <= look.until);
		play.now += look.wait + 100;
		play.flush.Done(look, Lost(), play.now);
	}
}

TEST_CASE("cancelled in the last pause of a delete", "[flush][cancel]") {
	Play play({Delete("7")});
	play.Login()
	    .On("READ 1 [project]", Answer(200, Issues({Issue("7")})))
	    .On("SEND 1 look_again", Busy())
	    .On("after 1000 READ 1 [project]", Stopped())
	    .End();
	CHECK(play.flush.ErrorText(false) == "COMMIT was cancelled. Of 1 change, 1 was skipped (not sent)" + SEE);
	CHECK(play.C(1).http_status == 0);
}

TEST_CASE("a cancel after the last change is no failure", "[flush][cancel]") {
	Play play({Insert("a")});
	play.Login().On("SEND 1", Answer(201, Created({"21"})));
	play.flush.Cancel();
	play.End();
	CHECK(play.Outcomes() == "applied unverifiable");
	CHECK(play.C(1).error_message == "created, but not read back (COMMIT was cancelled)");
	CHECK(play.flush.ErrorText(true).empty());
}

TEST_CASE("an exception on the way", "[flush][cancel]") {
	Play play({Insert("a"), Update("7")});
	play.Login();
	SECTION("while a change is out") {
		play.flush.Next(0);
		play.flush.GiveUp("out of memory");
		play.End();
		CHECK(play.Outcomes() == "unknown,skipped");
		CHECK(play.C(2).error_message == "not sent: out of memory");
	}
	SECTION("while its login is asked for") {
		play.On("SEND 1", Answer(201, Created({"21"}), LoginVerdict::NOT_KNOWN));
		play.flush.Next(0);
		play.flush.GiveUp("out of memory");
		play.End();
		CHECK(play.Outcomes() == "unknown,skipped");
	}
	SECTION("before") {
		play.flush.GiveUp("out of memory");
		play.End();
		CHECK(play.Outcomes() == "skipped,skipped");
		CHECK(play.flush.ErrorText(false) == "2 of 2 changes were skipped (not sent); none was applied. First skipped: "
		                                     "insert of row 1 ('a'): out of memory" +
		                                         SEE);
	}
	SECTION("no answer is reported at all") {
		const auto step = play.flush.Next(0);
		CHECK(step.kind == Kind::SEND);
		for (int i = 0; i < 1000 && play.flush.Next(0).kind != Kind::DONE; i++) {
		}
		play.End();
		CHECK(play.Outcomes() == "unknown,skipped");
	}
}

// ---- texts

TEST_CASE("no text holds a token or an address", "[flush][texts]") {
	auto options = Play::Options();
	options.redact = [](const std::string &text) {
		auto out = text;
		for (std::string secret : {"s3cret-token", "me@example.com"}) {
			for (size_t at; (at = out.find(secret)) != std::string::npos;) {
				out.replace(at, secret.size(), "***");
			}
		}
		return out;
	};
	const auto clean = [](const Play &play) {
		auto all = play.flush.ErrorText(true);
		for (auto &c : play.flush.Changes()) {
			all += c.error_message + c.error_detail;
		}
		INFO(all);
		CHECK(all.find("***") != std::string::npos);
		CHECK(all.find("s3cret") == std::string::npos);
		CHECK(all.find("me@example") == std::string::npos);
	};
	Play play({Update("7", "mine")}, options);
	play.Login().Read("1", {Issue("7")});
	SECTION("escaped in JSON") {
		play.On("SEND 1", Answer(400, Refusal(R"(No: s3cret\u002dtoken of me\u0040example.com)"))).End();
	}
	SECTION("in a page, where it is cut") {
		play.On("SEND 1", Answer(502, std::string(294, 'x') + "s3cret-token"));
		play.Rest();
	}
	SECTION("in a stored value, where it is cut") {
		play.On("SEND 1",
		        Answer(200, R"({"id":"1007","fields":{"summary":")" + std::string(492, 'x') + R"(s3cret-token"}})"))
		    .On("READ_BACK 1 [updated]", Lost())
		    .End();
	}
	SECTION("in a cause") {
		play.On("SEND 1", Lost("no answer to me@example.com:s3cret-token"));
		play.Rest();
	}
	clean(play);
	Play other({Insert("for me@example.com")}, options);
	other.Login().On("SEND 1", Answer(400, Refusal("No"))).End();
	CHECK(other.flush.ErrorText(false) ==
	      "Jira rejected 1 of 1 changes; none was applied. First rejected: insert of row 1 "
	      "('for ***'): No" +
	          SEE);
	Play third({Update("7")}, options);
	third.flush.NotStarted("no CA file for me@example.com");
	clean(third);
}

TEST_CASE("the numbers in COMMIT's text, for every mix", "[flush][texts]") {
	SECTION("unknown and everything else") {
		Play play({Update("6"), Update("7"), Update("8"), Update("9"), Update("5")});
		play.Login()
		    .Read("1,2,3,4,5", {Issue("6"), Issue("8"), Issue("9"), Issue("5")})
		    .On("SEND 1", Answer(200, R"({"id":"1006","fields":{"summary":"new"}})"))
		    .On("SEND 3", Answer(400, Refusal("No")))
		    .On("SEND 4", Lost());
		play.Rest();
		CHECK(
		    play.flush.ErrorText(true) ==
		    "The outcome of 1 change is unknown (the connection was closed): check the issue before you run it again. "
		    "Of the others, 1 was applied and stays applied, 1 was rejected, 1 was not sent and 1 was skipped (not "
		    "sent)" +
		        SEE);
	}
	SECTION("one lost create") {
		Play play({Insert("a")});
		play.Login().On("SEND 1", Lost());
		play.Rest();
		CHECK(
		    play.flush.ErrorText(true) ==
		    "The outcome of 1 change is unknown (the connection was closed). It may exist in Jira: do not run it again "
		    "before you have looked for commit " +
		        COMMIT + SEE);
	}
	SECTION("rejected and held back") {
		Play play({Update("7"), Update("8"), Update("9")});
		play.Login()
		    .Read("1,2,3", {Issue("8"), Issue("9")})
		    .On("SEND 2", Answer(400, Refusal("No.")))
		    .On("SEND 3", Answer(200, R"({"id":"1009","fields":{"summary":"new"}})"))
		    .End();
		CHECK(play.flush.ErrorText(true) ==
		      "Jira rejected 1 of 3 changes; 1 was applied and stays applied (Jira has no "
		      "rollback) and 1 was not sent. First rejected: update of SUP-8: No" +
		          SEE);
	}
	SECTION("the only change is stored differently") {
		Play play({Transit("7", "1", "3", "11")});
		play.Login()
		    .On("READ 1 [project,status]", Answer(200, Issues({Issue("7", StatusField("1"))})))
		    .On("SEND 1 look_again", Answer(204))
		    .On("READ_BACK 1 [status]", Answer(200, Issues({Issue("7", StatusField("5"))})))
		    .End();
		CHECK(play.flush.ErrorText(false).empty());
		CHECK(play.flush.ErrorText(true) ==
		      "Jira stored 1 of 1 changes differently than sent; it stays applied, do not run it again" + SEE);
	}
}

// ---- no access token, or no scope: Reply::stop (docs/design/login.md, 5)

namespace {

//! Why there is no token, and what helps. `said`: as jira_last_commit() shows it.
struct Halt {
	std::string stop, fix, when;
	std::string said() const {
		const auto reason = stop.compare(0, 6, "jira: ") == 0 ? stop.substr(6) : stop;
		return reason + (fix.empty() ? "" : ". " + fix);
	}
	//! `again`: "run the transaction again"
	std::string Advice(std::string again) const {
		if (fix.empty()) {
			again[0] = static_cast<char>(again[0] - 'a' + 'A');
		}
		return said() + (fix.empty() ? ". " : ", then ") + again + when;
	}
};

const std::string THE_TRANSACTION = "run the transaction again", THE_SKIPPED = "send only the skipped changes again";

const Halt L21 {"jira: the login of secret 'j' has expired or was revoked (invalid_grant: Unknown or invalid refresh "
                "token)",
                "Sign in again: CALL jira_login('j')", ""};
const Halt L23 {"jira: Atlassian gave no access token for secret 'j' (HTTP 503)", "",
                " within 10 minutes: the renewal may have worked, and then the old login ends"};
const Halt L25 {"Jira 401 on PUT /rest/api/3/issue/1007: Unauthorized; scope does not match. The login of secret 'j' "
                "lacks a scope for this. It has: read:jira-work. Add the scope to your app, CREATE OR REPLACE the "
                "secret with it in OAUTH_SCOPE, then CALL jira_login('j')",
                "", " after that"};
const Halt L29 {"jira: the access token of secret 'j' has ended, and a new one could not be stored: IO Error: disk "
                "full. Nothing was renewed, so the login is still good",
                "Correct it", ""};

const std::string SCOPE_401 = R"({"code":401,"message":"Unauthorized; scope does not match"})";

Reply With(Reply reply, const Halt &halt) {
	reply.stop = halt.stop;
	reply.next.fix = halt.fix;
	reply.next.when = halt.when;
	return reply;
}

Reply Edited(const std::string &number) {
	return Answer(200, R"({"id":"100)" + number + R"(","fields":{"summary":"new"}})");
}

Reply Uncounted() {
	auto reply = NotSent("a new access token was fetched");
	reply.retry_after = 0;
	reply.uncounted = true;
	return reply;
}

} // namespace

TEST_CASE("without a token nothing more is sent, and COMMIT says why", "[flush][stop]") {
	const auto halt = GENERATE(L21, L23, L25, L29);
	INFO(halt.stop);
	Play play({Update("7"), Update("8"), Update("9")});
	const auto at_start =
	    "Nothing was sent to Jira: " + halt.Advice(THE_TRANSACTION) + ". Of 3 changes, 3 were skipped (not sent)" + SEE;
	SECTION("before the first request") {
		play.On("LOGIN", With(NotSent(), halt)).End();
		CHECK(play.Outcomes() == "skipped,skipped,skipped");
		CHECK(play.flush.ErrorText(false) == at_start);
	}
	SECTION("before the first change") {
		play.Login().Read("1,2,3", {Issue("7"), Issue("8"), Issue("9")}).On("SEND 1", With(NotSent(), halt)).End();
		CHECK(play.Outcomes() == "skipped,skipped,skipped");
		CHECK(play.flush.ErrorText(false) == at_start);
	}
	SECTION("before the second change") {
		play.Login()
		    .Read("1,2,3", {Issue("7"), Issue("8"), Issue("9")})
		    .On("SEND 1", Edited("7"))
		    .On("SEND 2", With(NotSent(), halt))
		    .End();
		CHECK(play.Outcomes() == "applied matched,skipped,skipped");
		CHECK(play.flush.ErrorText(false) == "The COMMIT stopped: " + halt.Advice(THE_SKIPPED) +
		                                         ". Of 3 changes, 1 was applied and stays applied (Jira has no "
		                                         "rollback) and 2 were skipped (not sent)" +
		                                         SEE);
		CHECK(play.C(2).mailed == Mailed::NO);
	}
	CHECK(play.C(3).error_message == "not sent: " + halt.said());
	CHECK(play.C(3).http_status == 0);
}

TEST_CASE("a 401 for a scope is not a refused login", "[flush][stop]") {
	const auto refused = With(Answer(401, SCOPE_401, LoginVerdict::DEAD), L25);
	SECTION("of an edit") {
		Play play({Update("7"), Update("8")});
		play.Login().Read("1,2", {Issue("7"), Issue("8")}).On("SEND 1", refused).End();
		CHECK(play.Outcomes() == "skipped,skipped");
		CHECK(play.C(1).http_status == 401);
		CHECK(play.C(1).error_message == "not sent: " + L25.said());
		CHECK(play.flush.ErrorText(false) ==
		      "The COMMIT stopped: " + L25.Advice(THE_TRANSACTION) + ". Of 2 changes, 2 were skipped (not sent)" + SEE);
	}
	SECTION("of creates") {
		Play play({Insert("a"), Insert("b")});
		play.Login().On("SEND 1,2", refused).End();
		CHECK(play.Outcomes() == "skipped,skipped");
		CHECK((play.C(1).http_status == 401 && play.C(2).http_status == 401));
		CHECK(play.C(2).error_message == "not sent: " + L25.said());
	}
	SECTION("of the first request") {
		Play play({Update("7")});
		play.On("LOGIN", refused).End();
		CHECK(play.flush.ErrorText(false) == "Nothing was sent to Jira: " + L25.Advice(THE_TRANSACTION) +
		                                         ". Of 1 change, 1 was skipped (not sent)" + SEE);
	}
	SECTION("of a read before a change") {
		Play play({Update("7")});
		play.Login().On("READ 1 [project,updated]", refused).End();
		CHECK(play.C(1).error_message == "not sent: " + L25.said());
		CHECK(play.flush.ErrorText(false) == "Nothing was sent to Jira: " + L25.Advice(THE_TRANSACTION) +
		                                         ". Of 1 change, 1 was skipped (not sent)" + SEE);
	}
	SECTION("of /myself, which was asked about an answer") {
		Play play({Update("7"), Update("8")});
		play.Login()
		    .Read("1,2", {Issue("7"), Issue("8")})
		    .On("SEND 1", Answer(404, Refusal(GONE), LoginVerdict::NOT_KNOWN))
		    .On("LOGIN", refused)
		    .End();
		CHECK(play.Outcomes() == "unknown,skipped");
		CHECK(play.C(2).error_message == "not sent: " + L25.said());
	}
}

TEST_CASE("an answer that is not clear stays unknown, whatever stop says", "[flush][stop]") {
	// a proxy, and stop set by mistake; an answer that was lost, and then no token to look for it
	const auto reply = GENERATE(Answer(401, PAGE_OF_A_PROXY), Lost(), Answer(503, "{}"));
	INFO(reply.http_status << reply.cause);
	Play play({Update("7"), Update("8")});
	play.Login().Read("1,2", {Issue("7"), Issue("8")}).On("SEND 1", With(reply, L29)).End();
	CHECK(play.Outcomes() == "unknown,skipped");
	CHECK(play.C(1).mailed == Mailed::NOT_KNOWN);
	CHECK(play.C(1).error_message.find("; it could not be looked for: " + L29.said()) != std::string::npos);
	CHECK(play.C(2).error_message == "not sent: " + L29.said());
	const auto text = play.flush.ErrorText(false);
	CHECK(text.find("The outcome of 1 change is unknown (") == 0);
	CHECK(text.find("; it could not be looked for: " + L29.said() + "): check the issue") != std::string::npos);
	CHECK(text.find(". Of the others, 1 was skipped (not sent)" + SEE) != std::string::npos);
}

TEST_CASE("no token while a lost change is looked for", "[flush][stop]") {
	SECTION("an edit") {
		Play play({Update("7")});
		play.Login()
		    .Read("1", {Issue("7")})
		    .On("SEND 1", Lost())
		    .On("READ_BACK 1 [summary]", With(NotSent(), L21))
		    .End();
		CHECK(play.Outcomes() == "unknown");
		CHECK(play.C(1).error_message == "the connection was closed; it could not be looked for: " + L21.said());
		CHECK(play.flush.ErrorText(false) == "The outcome of 1 change is unknown (the connection was closed; it could "
		                                     "not be looked for: " +
		                                         L21.said() + "): check the issue before you run it again" + SEE);
	}
	SECTION("a create") {
		Play play({Insert("a")});
		play.Login().On("SEND 1", Lost()).On("after 1000 FIND_CREATED in 10000 2m", With(NotSent(), L23)).End();
		CHECK(play.Outcomes() == "unknown");
		CHECK(play.C(1).error_message == "the connection was closed; it may exist in Jira: look for row 1 of commit " +
		                                     COMMIT +
		                                     " before you run it again; it could not be looked for: " + L23.said());
	}
}

TEST_CASE("an answer with stop counts, and nothing is sent after it", "[flush][stop]") {
	SECTION("an edit that was made") {
		Play play({Update("7"), Update("8")});
		play.Login().Read("1,2", {Issue("7"), Issue("8")}).On("SEND 1", With(Edited("7"), L29)).End();
		CHECK(play.Outcomes() == "applied matched,skipped");
	}
	SECTION("a change that cannot be proven, as /myself cannot be asked") {
		Play play({Update("7"), Update("8")});
		auto unnamed = Edited("7");
		unnamed.login = LoginVerdict::NOT_KNOWN;
		play.Login().Read("1,2", {Issue("7"), Issue("8")}).On("SEND 1", With(unnamed, L29)).End();
		CHECK(play.Outcomes() == "unknown,skipped");
		CHECK(play.C(1).error_message.find(L29.said()) != std::string::npos);
	}
	SECTION("no token to read a transition back: it stays applied") {
		Play play({Transit("7", "1", "3", "11")});
		play.Login()
		    .On("READ 1 [project,status]", Answer(200, Issues({Issue("7", StatusField("1"))})))
		    .On("SEND 1 look_again", Answer(204))
		    .On("READ_BACK 1 [status]", With(NotSent(), L23))
		    .End();
		CHECK(play.Outcomes() == "applied unverifiable");
		CHECK(play.C(1).error_message == "not read back: " + L23.said());
		CHECK(play.flush.ErrorText(true).empty());
	}
}

TEST_CASE("a round without a token in time is not counted", "[flush][stop]") {
	auto options = Play::Options();
	options.max_retries = 0;
	Play play({Delete("7")}, options);
	const auto here = Answer(200, Issues({Issue("7")}));
	const std::string read = "READ 1 [project]", send = "SEND 1 look_again";
	play.Login().On(read, here).On(send, Uncounted()).On(read, here);
	SECTION("then it is made") {
		play.On(send, Answer(204)).End();
		CHECK(play.Outcomes() == "applied");
		CHECK(play.flush.ErrorText(true).empty());
	}
	SECTION("the third such round counts") {
		play.On(send, Uncounted()).On(read, here).On(send, Uncounted()).End();
		CHECK(play.Outcomes() == "skipped");
		CHECK(play.C(1).error_message == "not sent: a new access token was fetched");
	}
	SECTION("a 429 counts, whatever it says about a token") {
		auto busy = Busy();
		busy.uncounted = true;
		play.On(send, busy).End();
		CHECK(play.Outcomes() == "skipped");
	}
	SECTION("stop wins") {
		play.On(send, With(Uncounted(), L21)).End();
		CHECK(play.C(1).error_message == "not sent: " + L21.said());
	}
}

TEST_CASE("only what was skipped is to be sent again", "[flush][stop]") {
	SECTION("nothing was applied, though a change was rejected") {
		Play play({Update("7"), Update("8")});
		play.Login()
		    .Read("1,2", {Issue("7"), Issue("8")})
		    .On("SEND 1", Answer(400, Refusal("No.")))
		    .On("SEND 2", With(NotSent(), L29))
		    .End();
		CHECK(play.flush.ErrorText(false) == "The COMMIT stopped: " + L29.Advice(THE_TRANSACTION) +
		                                         ". Of 2 changes, 1 was rejected and 1 was skipped (not sent)" + SEE);
	}
	SECTION("a row that was refused when the login had died") {
		Play play({Insert("a"), Insert("b")});
		play.Login()
		    .On("SEND 1,2", Answer(201,
			                       R"({"issues":[{"id":"1021","key":"SUP-21"}],"errors":[{"status":400,)"
			                       R"("failedElementNumber":1,"elementErrors":{"errorMessages":["No."]}}]})",
			                       LoginVerdict::DEAD))
		    .End();
		const auto text = play.flush.ErrorText(false);
		INFO(text);
		// Jira may have rejected it only as it knew nobody
		CHECK(text.find("Check its EMAIL and API_TOKEN, then send only the skipped changes again. Of 2") !=
		      std::string::npos);
	}
	SECTION("the login was refused at the start") {
		Play play({Update("7")});
		play.On("LOGIN", Answer(401, Refusal("Who?"), LoginVerdict::DEAD)).End();
		CHECK(play.flush.ErrorText(false) ==
		      "Jira did not accept the login of secret 'j', so nothing was sent. Check its EMAIL and API_TOKEN, then "
		      "run the transaction again. Of 1 change, 1 was skipped (not sent)" +
		          SEE);
	}
}
