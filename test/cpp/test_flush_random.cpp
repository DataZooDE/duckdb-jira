// Whole flushes against a small Jira that knows what really happened: random changes, random answers, colleagues, a
// token that dies, a user who stops, a clock that jumps. JIRA_FUZZ_ROUNDS scales it, see random_input.hpp.
#include <catch2/catch_test_macros.hpp>
#include "jira_flush.hpp"
#include "random_input.hpp"

#include <algorithm>
#include <map>
#include <set>

using namespace duckdb::jira;
using Kind = Step::Kind;
using Status = ChangeStatus;

namespace {

const std::string COMMIT = "5e0c1f9a-0000-4000-8000-000000000002";
const std::string TOKEN = "s3cret-token";
const std::string EMAIL = "me@example.com";
const std::vector<std::string> NAMES = {"a.xml", "a.xml", "b.xml"};
const std::vector<std::string> CONTENTS = {"", "1 " + TOKEN, "2 " + TOKEN}; //!< the same size, and never to be shown

std::string Quoted(const std::string &text) {
	return "\"" + text + "\"";
}

std::string Doc(const std::string &text) {
	return R"({"type":"doc","version":1,"content":[{"type":"paragraph","content":[{"type":"text","text":")" + text +
	       R"("}]}]})";
}

struct Issue {
	std::string project = "10000", status = "1", text = "t0", summary = "s0";
	int updated = 0;
	size_t row = 0; //!< of the marker
	std::vector<std::pair<int, size_t>> children;
	bool deleted = false;
};

struct File {
	std::string issue, name, bytes, author;
	size_t seq = 0;   //!< of the upload; 0: not of this COMMIT
	Millis shown = 0; //!< from then on in the list of its issue
};

//! `from` blocks `to`.
struct IssueLink {
	int id;
	std::string from, to;
};

SentField Field(const std::string &id, FieldKind kind, const std::string &json) {
	SentField field;
	field.id = field.label = id;
	field.kind = kind;
	field.json = json;
	return field;
}

class World {
public:
	explicit World(Rng &rng_p) : rng(rng_p) {
		for (int i = 0; i < 4; i++) {
			Issue issue;
			issue.status = rng.Pick<std::string>({"1", "3", "5"});
			issues[std::to_string(100 + i)] = issue;
		}
		faults = rng.Pick<int>({0, 0, 3, 10, 40});
		colleagues = rng.Pick<int>({0, 0, 10, 50});
		cuts_headers = rng.Int(0, 5) == 0;
		dying = rng.Int(0, 5) == 0;
		administrator = rng.Int(0, 1) == 0;
		open_to_nobody = rng.Int(0, 1) == 0;
		lag = rng.Pick<int>({0, 0, 1500, 20000, 60000});
		stopping = rng.Pick<int>({0, 0, 0, 3, 20});
		knows_account = rng.Int(0, 5) != 0;
		if (rng.Int(0, 2) == 0) { // among all the others, a lost upload with a file beside it is rare
			files_only = true;
			faults = 20;
			colleagues = rng.Pick<int>({0, 30, 60});
			stopping = 0;
			lag = rng.Pick<int>({0, 1500, 1500});
		}
	}

	std::vector<StagedChange> Stage() {
		std::vector<StagedChange> changes;
		std::map<std::string, std::string> staged_status;
		const int count = rng.Int(1, 12);
		size_t statement = 1;
		for (int i = 0; i < count; i++) {
			StagedChange c;
			c.seq = changes.size() + 1;
			c.statement = statement += static_cast<size_t>(rng.Int(0, 3) == 0);
			c.op = rng.Pick<ChangeOp>({ChangeOp::INSERT, ChangeOp::INSERT, ChangeOp::UPDATE, ChangeOp::UPDATE,
			                           ChangeOp::TRANSITION, ChangeOp::TRANSITION, ChangeOp::DELETE, ChangeOp::COMMENT,
			                           ChangeOp::WORKLOG, ChangeOp::LINK, ChangeOp::UPLOAD, ChangeOp::UPLOAD});
			c.op = files_only ? ChangeOp::UPLOAD : c.op;
			c.table = c.op == ChangeOp::COMMENT   ? "comments"
			          : c.op == ChangeOp::WORKLOG ? "worklogs"
			          : c.op == ChangeOp::LINK    ? "links"
			          : c.op == ChangeOp::UPLOAD  ? "uploads"
			                                      : "issues";
			c.seen.project_id = "10000";
			const auto value = "v" + std::to_string(rng.Int(1, 3));
			if (c.op == ChangeOp::INSERT) {
				c.summary = rng.Int(0, 9) ? value : value + " " + TOKEN;
				c.fields = {Field("summary", FieldKind::TEXT, Quoted(c.summary))};
				changes.push_back(c);
				continue;
			}
			c.issue_id = std::to_string(100 + rng.Int(0, files_only ? 1 : 3));
			c.key = "SUP-" + c.issue_id;
			const auto &issue = issues[c.issue_id];
			if (c.op == ChangeOp::UPDATE && rng.Int(0, 1)) {
				c.fields = {Field("description", FieldKind::RICH_TEXT, Doc(value))};
				c.seen.rich_text["description"] = Doc(issue.text);
			} else if (c.op == ChangeOp::UPDATE) {
				c.fields = {Field("summary", FieldKind::TEXT, Quoted(value))};
			} else if (c.op == ChangeOp::TRANSITION) {
				const bool first = !staged_status.count(c.issue_id);
				// the statement can have seen the issue as it was, or as an earlier one of the transaction staged it
				c.seen.status_id = first || rng.Int(0, 1) ? issue.status : staged_status[c.issue_id];
				c.seen.status_name = "S" + c.seen.status_id;
				c.to_status_id = rng.Pick<std::string>({"1", "3", "5"});
				c.to_status_name = "S" + c.to_status_id;
				if (first && c.to_status_id != c.seen.status_id && rng.Int(0, 1)) {
					c.transition_id = c.seen.status_id + c.to_status_id;
				}
				staged_status[c.issue_id] = c.to_status_id;
			} else if (c.op == ChangeOp::COMMENT) {
				c.fields = {Field("body", FieldKind::RICH_TEXT, Doc(value))};
			} else if (c.op == ChangeOp::WORKLOG) {
				c.fields = {Field("timeSpentSeconds", FieldKind::NUMBER, "60")};
			} else if (c.op == ChangeOp::LINK) {
				c.linked_id = std::to_string(100 + (std::stoi(c.issue_id) - 100 + rng.Int(1, 3)) % 4);
				c.linked_key = "SUP-" + c.linked_id;
				c.link_type = "Blocks";
				c.link_outward = rng.Int(0, 1) == 0;
			} else if (c.op == ChangeOp::UPLOAD) {
				c.filename = c.summary = rng.Pick(NAMES);
				c.media_type = "text/plain";
				auto content = std::make_shared<FileContent>();
				content->bytes = rng.Pick(CONTENTS);
				c.content = content;
			}
			changes.push_back(c);
		}
		for (auto &issue : issues) {
			entitled[issue.first] = {issue.second.status, issue.second.text};
		}
		made.resize(changes.size(), false);
		mailed.resize(changes.size(), false);
		silent.resize(changes.size(), false);
		ignored.resize(changes.size(), false);
		refused_nobody.resize(changes.size(), false);
		held.resize(changes.size(), false);
		unclear.resize(changes.size(), false);
		return changes;
	}

	//! What Jira does with a step, and what comes back.
	Reply Do(const Step &step, const std::vector<StagedChange> &changes, Millis now) {
		Late(changes, now);
		if (dying && token && rng.Int(0, 15) == 0) {
			token = false;
			disturbed = true;
		}
		if (step.kind != Kind::SEND && step.kind != Kind::LOGIN && step.kind != Kind::RIGHTS) {
			Colleague(now);
		}
		auto reply = step.kind == Kind::SEND ? Change(step, changes, now) : Read(step, changes, now);
		for (size_t i = 0; i < changes.size(); i++) {
			held[i] = held[i] || Holds(changes[i]);
		}
		// no access token, or no scope: also, by mistake, on an answer that has nothing to do with it
		if (Chance(stopping)) {
			disturbed = true;
			reply.stop = "jira: no access token for " + EMAIL + ":" + TOKEN + ".";
		}
		return reply;
	}

	//! What Jira was still busy with when it was asked.
	void Late(const std::vector<StagedChange> &changes, Millis now) {
		for (auto &work : late) {
			if (work.first <= now && !work.second.empty()) {
				for (auto i : work.second) {
					Make(i, changes, silent[i], now);
				}
				work.second.clear();
			}
		}
	}

	bool Holds(const StagedChange &c) const {
		const auto found = issues.find(c.issue_id);
		if (found == issues.end()) {
			return false;
		}
		const auto &issue = found->second;
		if (c.op == ChangeOp::DELETE) {
			return issue.deleted;
		}
		if (c.op == ChangeOp::LINK) {
			const auto from = c.link_outward ? c.issue_id : c.linked_id, to = c.link_outward ? c.linked_id : c.issue_id;
			return !issue.deleted && std::any_of(links.begin(), links.end(), [&](const IssueLink &link) {
				return link.from == from && link.to == to;
			});
		}
		if (c.op == ChangeOp::TRANSITION) {
			return !issue.deleted && issue.status == c.to_status_id;
		}
		return c.op == ChangeOp::UPDATE && !issue.deleted &&
		       c.fields[0].json == (c.fields[0].id == "summary" ? Quoted(issue.summary) : Doc(issue.text));
	}

	//! By this COMMIT, after the change.
	bool DeletesAnEnd(const std::vector<StagedChange> &changes, size_t link) const {
		for (size_t i = link + 1; i < changes.size(); i++) {
			if (changes[i].op == ChangeOp::DELETE && made[i] &&
			    (changes[i].issue_id == changes[link].issue_id || changes[i].issue_id == changes[link].linked_id)) {
				return true;
			}
		}
		return false;
	}

	//! The file that the change says it made is there, exactly as sent, and no other change made it. One that another
	//! program added with our login and the same bytes cannot be told from it.
	bool IsThere(const StagedChange &c) const {
		const auto file = files.find(c.child_id);
		return file != files.end() && file->second.issue == c.issue_id && file->second.name == c.filename &&
		       file->second.bytes == c.content->bytes && (file->second.seq == c.seq || file->second.seq == 0) &&
		       (file->second.author == "me" || c.verification != Verification::MATCHED);
	}

	std::map<std::string, Issue> issues;
	std::map<std::string, File> files;
	std::map<std::string, std::set<std::string>> seen_files; //!< of an issue, by the last READ for an upload
	bool knows_account = true;
	std::vector<IssueLink> links;
	std::map<std::string, std::pair<std::string, std::string>> entitled; //!< the status and text that may be replaced
	std::vector<bool> made, mailed, silent, held, unclear, ignored;
	std::vector<bool> refused_nobody; //!< the token was dead: that says nothing about the row
	bool disturbed = false;           //!< something else than a good answer was given
	bool administrator = false;
	std::vector<std::pair<Millis, std::vector<size_t>>> late;

private:
	bool Chance(int percent) {
		return rng.Int(0, 99) < percent;
	}

	std::string AddFile(const std::string &issue, const std::string &name, const std::string &bytes,
	                    const std::string &author, size_t seq, Millis now) {
		const auto id = std::to_string(next_id++);
		files[id] = {issue, name, bytes, author, seq, now + lag};
		return ShownFile(id);
	}

	std::string ShownFile(const std::string &id) const {
		const auto &file = files.at(id);
		return R"({"id":")" + id + R"(","filename":")" + file.name + R"(","size":)" +
		       std::to_string(file.bytes.size()) +
		       (file.author.empty() ? "" : R"(,"author":{"accountId":")" + file.author + "\"}") + "}";
	}

	void Colleague(Millis now) {
		if (!Chance(colleagues)) {
			return;
		}
		disturbed = true;
		const bool adds = files_only && rng.Int(0, 9);
		const auto id = std::to_string(100 + rng.Int(0, files_only ? 1 : 3));
		auto &issue = issues[id];
		issue.updated++;
		switch (adds ? 7 : rng.Int(0, 9)) {
		case 0:
			Delete(issue);
			break;
		case 6:
			if (!links.empty() && rng.Int(0, 1)) {
				links.erase(links.begin() + rng.Int(0, static_cast<int>(links.size()) - 1));
			} else {
				links.push_back({next_id++, "100", "101"});
			}
			break;
		case 7:
		case 8:
		case 9: // also another program with our login
			AddFile(id, rng.Pick(NAMES), rng.Pick(CONTENTS), rng.Pick<std::string>({"me", "you"}), 0, now);
			break;
		case 1:
			issue.project = "10002";
			break;
		case 2:
			issue.text = "c" + std::to_string(rng.Int(1, 3));
			break;
		case 3:
			issue.summary = "c" + std::to_string(rng.Int(1, 3));
			break;
		default:
			issue.status = rng.Pick<std::string>({"1", "3", "5"});
			break;
		}
	}

	//! With its links, which their other ends show no more.
	void Delete(Issue &issue) {
		issue.deleted = true;
		links.erase(
		    std::remove_if(links.begin(), links.end(),
			               [&](const IssueLink &link) { return issues[link.from].deleted || issues[link.to].deleted; }),
		    links.end());
	}

	//! Before the next try of a change that did not run.
	void InThePause(const StagedChange &c) {
		if (c.op != ChangeOp::INSERT && colleagues && rng.Int(0, 1)) {
			auto &issue = issues[c.issue_id];
			issue.status = rng.Pick<std::string>({"1", "3", "5"});
			issue.text = "c" + std::to_string(rng.Int(1, 3));
			issue.updated++;
		}
	}

	LoginVerdict Verdict() const {
		return cuts_headers ? LoginVerdict::NOT_KNOWN : token ? LoginVerdict::PROVEN : LoginVerdict::DEAD;
	}

	Reply Answer(int status, const std::string &body = "") const {
		Reply reply;
		reply.kind = Reply::Kind::ANSWERED;
		reply.http_status = status;
		reply.body = body;
		reply.json = !body.empty() && (body[0] == '{' || body[0] == '[');
		reply.login = Verdict();
		return reply;
	}

	Reply None(Reply::Kind kind, bool cancelled = false) const {
		Reply reply;
		reply.kind = kind;
		reply.cause = "nothing came for " + EMAIL + ":" + TOKEN;
		reply.cancelled = cancelled;
		return reply;
	}

	std::string Refusal(const std::string &message) const {
		return R"({"errorMessages":[")" + message + R"x( (s3cret\u002dtoken)"],"errors":{}})x";
	}

	//! One change is made. Its answer, without the list around those of creates; 0: the change is refused.
	std::string Make(size_t i, const std::vector<StagedChange> &changes, bool silent, Millis now) {
		auto &c = changes[i];
		if (c.op == ChangeOp::INSERT) {
			Issue issue;
			issue.row = c.seq;
			issue.summary = c.summary;
			const auto id = std::to_string(next_id++);
			issues[id] = issue;
			visible[id] = now + lag;
			Mark(i, false);
			return R"({"id":")" + id + R"(","key":"SUP-)" + id + "\"}";
		}
		auto &issue = issues[c.issue_id];
		if (issue.deleted) {
			return "";
		}
		std::string answer = "{}";
		if (c.op == ChangeOp::DELETE) {
			Delete(issue);
		} else if (c.op == ChangeOp::LINK) {
			auto &other = issues[c.linked_id];
			if (other.deleted) {
				return "";
			}
			if (Holds(c)) { // the same again makes no second one, and touches neither end (measured)
				Mark(i, false);
				return "{}";
			}
			links.push_back(
			    {next_id++, c.link_outward ? c.issue_id : c.linked_id, c.link_outward ? c.linked_id : c.issue_id});
			other.updated++;
		} else if (c.op == ChangeOp::TRANSITION) {
			if (c.transition_id.substr(0, 1) != issue.status) {
				return "";
			}
			issue.status = c.transition_id.substr(1, 1);
			entitled[c.issue_id].first = issue.status;
		} else if (c.op == ChangeOp::UPDATE) {
			const bool summary = c.fields[0].id == "summary";
			auto value = c.fields[0].json;
			if (summary) {
				issue.summary = value.substr(1, value.size() - 2);
			} else {
				const auto at = value.find(R"("text":")") + 8;
				issue.text = value.substr(at, value.find('"', at) - at);
				entitled[c.issue_id].second = issue.text;
			}
			answer = Edited(c);
		} else if (c.op == ChangeOp::UPLOAD) {
			answer = "[" + AddFile(c.issue_id, c.filename, c.content->bytes, token ? "me" : "", c.seq, now) + "]";
		} else {
			const int id = next_id++;
			issue.children.push_back({id, c.seq});
			answer = R"({"id":")" + std::to_string(id) + R"(",")" + c.fields[0].id + "\":" + c.fields[0].json + "}";
		}
		issue.updated++;
		Mark(i, silent);
		return answer;
	}

	std::string Edited(const StagedChange &c) {
		auto &issue = issues[c.issue_id];
		return R"({"id":")" + c.issue_id + R"(","key":"x","fields":{)" +
		       (c.fields[0].id == "summary" ? R"("summary":")" + issue.summary + "\""
		                                    : R"("description":)" + Doc(issue.text)) +
		       "}}";
	}

	void Mark(size_t i, bool silent) {
		INFO("change " << i + 1 << " is made twice");
		REQUIRE_FALSE(made[i]);
		made[i] = true;
		mailed[i] = !silent;
	}

	Reply Change(const Step &step, const std::vector<StagedChange> &changes, Millis now) {
		const auto &c = changes[step.changes[0]];
		const bool creates = c.op == ChangeOp::INSERT;
		silent[step.changes[0]] = step.silent;
		if (Chance(faults)) {
			disturbed = true;
			const int how = rng.Int(0, 14);
			if (how == 0) {
				InThePause(c);
				auto reply = None(Reply::Kind::NOT_SENT);
				reply.uncounted = step.look_again && rng.Int(0, 1);
				return reply;
			}
			if (how == 1) {
				return None(Reply::Kind::NOT_SENT, true);
			}
			if (how == 2) {
				InThePause(c);
				auto reply = Answer(429, Refusal("Later"));
				reply.retry_after = rng.Pick<Millis>({-1, 0, 2000, 500000});
				return reply;
			}
			if (how == 3) {
				return Answer(rng.Pick<int>({400, 403, 404, 409, 413, 422}), Refusal("No"));
			}
			if (how == 4) {
				return Answer(401, Refusal("Who are you?"));
			}
			if (how == 5 && c.op == ChangeOp::UPDATE && !issues[c.issue_id].deleted) { // accepted and ignored
				ignored[step.changes[0]] = true;
				return Answer(200, Edited(c));
			}
			if (how == 5 && c.op == ChangeOp::UPLOAD) { // refused, but not in the form of Jira's API
				unclear[step.changes[0]] = stopped = Verdict() != LoginVerdict::PROVEN;
				return Answer(rng.Pick<int>({400, 404, 413}),
				              rng.Pick<std::string>({"", "Too large for " + TOKEN, "{}",
				                                     R"({"title":"No","detail":"for s3cret\u002dtoken"})"}));
			}
			if (how == 6 && creates) { // some rows fail
				std::vector<std::string> good;
				std::string bad;
				for (size_t row = 0; row < step.changes.size(); row++) {
					const auto i = step.changes[row];
					const int fate = rng.Int(0, 3);
					if (fate > 1) {
						good.push_back(Make(i, changes, silent[i], now));
						continue;
					}
					if (fate == 1) {
						unclear[i] = stopped = true;
						if (rng.Int(0, 1)) {
							Make(i, changes, silent[i], now);
						}
					}
					bad += (bad.empty() ? "" : ",") + std::string(R"({"status":)") + (fate == 1 ? "500" : "400") +
					       R"(,"failedElementNumber":)" + std::to_string(row) + R"(,"elementErrors":)" +
					       Refusal("Bad row") + "}";
				}
				return Bulk(good, bad);
			}
			// from here nobody can say whether it was made
			stopped = true;
			for (auto i : step.changes) {
				unclear[i] = true;
			}
			if (files_only && colleagues && rng.Int(0, 1)) { // another program with our login, at the same moment
				AddFile(c.issue_id, c.filename, rng.Pick(CONTENTS), "me", 0, now);
			}
			const int fate = rng.Int(0, 2);
			if (fate == 0) {
				late.push_back({now + rng.Pick<Millis>({500, 5000, 100000}), step.changes});
			} else if (fate == 1) {
				for (auto i : step.changes) {
					Make(i, changes, silent[i], now);
				}
			}
			switch (how) {
			case 7:
				return Answer(rng.Pick<int>({500, 502, 503, 504}), rng.Int(0, 1) ? "<html>" + TOKEN : Refusal("Down"));
			case 8:
				return Answer(rng.Pick<int>({200, 201, 401, 404, 429, 302}), "<html>Sign in, " + EMAIL);
			case 9:
				return Answer(rng.Pick<int>({408, 499, 405, 425}), Refusal("Slow"));
			case 10: {
				const auto reply = Answer(rng.Pick<int>({200, 201, 202}), rng.Int(0, 1) ? "{}" : R"({"issues":[{"id")");
				if (c.op == ChangeOp::LINK && reply.http_status == 201 && reply.json) {
					ignored[step.changes[0]] = true; // 201 is all that Jira says about a link: it goes on
					stopped = false;
				}
				return reply;
			}
			case 11:
				return Answer(c.op == ChangeOp::UPLOAD ? 409 : rng.Pick<int>({400, 404, 409}),
				              rng.Int(0, 1) ? "{}" : "");
			default:
				return None(Reply::Kind::LOST, rng.Int(0, 9) == 0);
			}
		}
		if (!token && !open_to_nobody) {
			for (auto i : step.changes) {
				refused_nobody[i] = true;
			}
			return creates ? Answer(400, R"({"issues":[],"errors":[)" + AllBad(step.changes.size()) + "]}")
			               : Answer(404, Refusal("Not found"));
		}
		if (creates) {
			std::vector<std::string> good;
			for (auto i : step.changes) {
				good.push_back(Make(i, changes, silent[i], now));
			}
			if (rng.Int(0, 3) == 0) {
				std::shuffle(good.begin(), good.end(), rng.gen);
			}
			return Bulk(good, "");
		}
		const auto answer = Make(step.changes[0], changes, step.silent, now);
		if (answer.empty()) {
			return issues[c.issue_id].deleted || c.op == ChangeOp::LINK ? Answer(404, Refusal("Not found"))
			                                                            : Answer(400, Refusal("No such way"));
		}
		if (c.op == ChangeOp::DELETE || c.op == ChangeOp::TRANSITION) {
			return Answer(204);
		}
		return Answer(c.op == ChangeOp::UPDATE || c.op == ChangeOp::UPLOAD ? 200 : 201,
		              c.op == ChangeOp::LINK ? "" : answer);
	}

	static std::string AllBad(size_t rows) {
		std::string bad;
		for (size_t row = 0; row < rows; row++) {
			bad +=
			    (row ? "," : "") + std::string(R"({"status":400,"failedElementNumber":)") + std::to_string(row) + "}";
		}
		return bad;
	}

	Reply Bulk(const std::vector<std::string> &good, const std::string &bad) const {
		std::string list;
		for (auto &one : good) {
			list += (list.empty() ? "" : ",") + one;
		}
		return Answer(good.empty() ? 400 : 201, R"({"issues":[)" + list + R"(],"errors":[)" + bad + "]}");
	}

	//! Only what can be the lost file is worth its bytes.
	void CheckDownload(const Step &step, const std::vector<StagedChange> &changes) const {
		REQUIRE(step.changes.size() == 1);
		const auto &c = changes[step.changes[0]];
		REQUIRE((c.op == ChangeOp::UPLOAD && c.status == Status::UNKNOWN && knows_account));
		REQUIRE(files.count(step.attachment_id));
		const auto &file = files.at(step.attachment_id);
		REQUIRE((file.issue == c.issue_id && file.name == c.filename && file.author == "me"));
		REQUIRE((file.bytes.size() == c.content->bytes.size() && step.max_bytes == file.bytes.size()));
		REQUIRE((file.seq == c.seq || file.seq == 0));
		REQUIRE_FALSE(seen_files.at(c.issue_id).count(step.attachment_id));
	}

	Reply Read(const Step &step, const std::vector<StagedChange> &changes, Millis now) {
		if (step.kind == Kind::DOWNLOAD) {
			CheckDownload(step, changes);
		}
		if (Chance(faults)) {
			disturbed = true;
			if (step.kind == Kind::DOWNLOAD && rng.Int(0, 1)) { // cut off
				const auto &bytes = files.at(step.attachment_id).bytes;
				return Answer(200, bytes.substr(0, bytes.size() / 2));
			}
			switch (rng.Int(0, 6)) {
			case 0:
				return None(Reply::Kind::LOST);
			case 1:
				return None(Reply::Kind::NOT_SENT, rng.Int(0, 2) == 0);
			case 2:
				return Answer(503, Refusal("Down"));
			case 3:
				return Answer(200, "<html>" + TOKEN);
			case 4:
				return Answer(200, "{}");
			case 5:
				return Answer(429, Refusal("Later"));
			default:
				return Answer(200,
				              R"({"issues":[{"id":"100","key":"A-1"},{"id":"777","key":"A-2"}],"issueErrors":[]})");
			}
		}
		std::string list;
		const auto add = [&](const std::string &json) {
			list += (list.empty() ? "" : ",") + json;
		};
		switch (step.kind) {
		case Kind::LOGIN: {
			auto reply = token ? Answer(200, "{}") : Answer(401, "Who are you?");
			reply.login = token ? LoginVerdict::PROVEN : LoginVerdict::DEAD;
			return reply;
		}
		case Kind::RIGHTS:
			return Answer(200, std::string(R"({"permissions":{"ADMINISTER":{"havePermission":)") +
			                       (token && administrator ? "true" : "false") + "}}}");
		case Kind::DOWNLOAD:
			return token ? Answer(200, files.at(step.attachment_id).bytes) : Answer(404, Refusal("Not found"));
		case Kind::PROJECT:
			return token || open_to_nobody ? Answer(200, R"({"id":")" + step.project_id + "\"}")
			                               : Answer(404, Refusal("No project"));
		case Kind::WAYS: {
			const auto &issue = issues[changes[step.changes[0]].issue_id];
			if (!token || issue.deleted) {
				return Answer(404, Refusal("Not found"));
			}
			for (std::string to : {"1", "3", "5"}) {
				if (to != issue.status && issue.status + to != "15") { // no jump
					add(R"({"id":")" + issue.status + to + R"(","name":"w","to":{"id":")" + to + R"(","name":"S)" + to +
					    R"("},"fields":{}})");
				}
			}
			return Answer(200, R"({"transitions":[)" + list + "]}");
		}
		case Kind::READ:
		case Kind::READ_BACK:
		case Kind::READ_MARKERS: {
			std::string errors;
			std::set<std::string> asked;
			for (auto i : step.changes) {
				std::vector<std::string> ids = {changes[i].issue_id};
				if (step.kind == Kind::READ && changes[i].op == ChangeOp::LINK) {
					ids.push_back(changes[i].linked_id);
				}
				for (auto &id : ids) {
					REQUIRE(asked.insert(id).second);
					if (!token || issues[id].deleted) {
						continue;
					}
					if (Chance(faults / 4)) {
						disturbed = true;
						errors += (errors.empty() ? "" : ",") + std::string(R"({"id":")") + id +
						          R"(","errorMessage":"Oops )" + TOKEN + "\"}";
						continue;
					}
					const bool no_files = Chance(faults / 4);
					disturbed = disturbed || no_files;
					add(Shown(id, now, no_files));
					if (step.kind == Kind::READ && changes[i].op == ChangeOp::UPLOAD) {
						seen_files[id].clear();
						for (auto &file : files) {
							if (file.second.issue == id && file.second.shown <= now) {
								seen_files[id].insert(file.first);
							}
						}
					}
				}
			}
			REQUIRE(!asked.empty());
			REQUIRE(asked.size() <= 100);
			return Answer(200, R"({"issues":[)" + list + R"(],"issueErrors":[)" + errors + "]}");
		}
		case Kind::FIND_CREATED: {
			REQUIRE(step.project_ids == std::vector<std::string> {"10000"});
			REQUIRE(step.minutes >= 1);
			std::vector<std::string> ids;
			for (auto &issue : issues) {
				if (token && issue.second.row && !issue.second.deleted && visible[issue.first] <= now) {
					ids.push_back(issue.first);
				}
			}
			const size_t from = step.page_token.empty() ? 0 : std::stoul(step.page_token.substr(1));
			for (size_t i = from; i < ids.size() && i < from + 3; i++) {
				add(Shown(ids[i], now));
			}
			return Answer(200, R"({"issues":[)" + list + "]," +
			                       (from + 3 < ids.size()
			                            ? R"("nextPageToken":"p)" + std::to_string(from + 3) + R"(","isLast":false})"
										: R"("isLast":true})"));
		}
		default: {
			REQUIRE(step.kind == Kind::FIND_CHILD);
			const auto &c = changes[step.changes[0]];
			const auto &issue = issues[c.issue_id];
			if (!token || issue.deleted) {
				return Answer(404, Refusal("Not found"));
			}
			for (size_t i = step.start_at; i < issue.children.size() && i < step.start_at + 2; i++) {
				add(R"({"id":")" + std::to_string(issue.children[i].first) +
				    R"(","properties":[{"key":"duckdb-jira","value":{"commit":")" + COMMIT + R"(","row":)" +
				    std::to_string(issue.children[i].second) + "}}]}");
			}
			return Answer(200, R"({"total":)" + std::to_string(issue.children.size()) + ",\"" +
			                       (c.op == ChangeOp::COMMENT ? "comments" : "worklogs") + "\":[" + list + "]}");
		}
		}
	}

	std::string Shown(const std::string &id, Millis now, bool no_files = false) {
		const auto &issue = issues[id];
		std::string attached;
		for (auto &file : files) {
			if (file.second.issue == id && file.second.shown <= now) {
				attached += (attached.empty() ? "" : ",") + ShownFile(file.first);
			}
		}
		std::string linked;
		for (auto &link : links) {
			if (link.from == id || link.to == id) {
				const auto &other = link.from == id ? link.to : link.from;
				linked += (linked.empty() ? "" : ",") + std::string(R"({"id":")") + std::to_string(link.id) +
				          R"(","type":{"name":"Blocks","inward":"is blocked by","outward":"blocks"},")" +
				          (link.from == id ? "outwardIssue" : "inwardIssue") + R"(":{"id":")" + other +
				          R"(","key":"SUP-)" + other + "\"}}";
			}
		}
		return R"({"id":")" + id + R"(","key":"SUP-)" + id + R"(","fields":{"attachment":)" +
		       (no_files ? "null" : "[" + attached + "]") + R"(,"issuelinks":[)" + linked + R"(],"project":{"id":")" +
		       issue.project + R"(","key":"P)" + issue.project + R"("},"updated":"u)" + std::to_string(issue.updated) +
		       R"(","status":{"id":")" + issue.status + R"(","name":"S)" + issue.status + R"("},"summary":")" +
		       issue.summary + R"(","description":)" + Doc(issue.text) + "}" +
		       (issue.row ? R"(,"properties":{"duckdb-jira":{"commit":")" + COMMIT + R"(","row":)" +
		                        std::to_string(issue.row) + "}}"
		                  : "") +
		       "}";
	}

	Rng &rng;
	int faults, colleagues, stopping;
	Millis lag;
	bool cuts_headers, dying, open_to_nobody;
	bool files_only = false;
	bool token = true;
	int next_id = 1000;
	std::map<std::string, Millis> visible;

public:
	bool stopped = false; //!< an answer left something open: nothing may be sent any more
};

//! The number after `start`; 0 without one.
size_t After(const std::string &text, const std::string &start) {
	const auto at = text.find(start);
	return at == std::string::npos ? 0 : std::strtoul(text.c_str() + at + start.size(), nullptr, 10);
}

//! The number before `end`: "3 were ..." or "3 of 5 changes were ...".
size_t Before(const std::string &text, const std::string &end) {
	const auto at = text.find(end);
	if (at == std::string::npos) {
		return 0;
	}
	auto from = text.substr(0, at);
	const std::string changes = " changes";
	if (from.size() > changes.size() && from.compare(from.size() - changes.size(), changes.size(), changes) == 0) {
		from = from.substr(0, from.rfind(" of "));
	}
	return std::strtoul(from.c_str() + from.find_last_of(' ') + 1, nullptr, 10); // npos + 1: the start
}

size_t Before(const std::string &text, const std::string &one, const std::string &several) {
	return Before(text, one) + Before(text, several);
}

void CheckText(const Flush &flush) {
	std::map<Status, size_t> count;
	size_t held_back = 0, different = 0;
	for (auto &c : flush.Changes()) {
		count[c.status]++;
		held_back += c.held_back;
		different += c.verification == Verification::DIFFERENT;
	}
	const auto total = flush.Changes().size(), rejected = count[Status::REJECTED] - held_back;
	const auto text = flush.ErrorText(false), strict = flush.ErrorText(true);
	INFO(text << "\n" << strict);
	if (count[Status::APPLIED] == total) {
		CHECK(text.empty());
		CHECK(strict.empty() == (different == 0));
		CHECK(After(strict, "Jira stored ") == different);
		return;
	}
	CHECK(strict == text);
	CHECK(Before(text, " was applied and stays applied", " were applied and stay applied") == count[Status::APPLIED]);
	CHECK(After(text, "The outcome of ") == count[Status::UNKNOWN]);
	CHECK(Before(text, " was skipped (not sent)", " were skipped (not sent)") == count[Status::SKIPPED]);
	CHECK(Before(text, " was not sent", " were not sent") == held_back);
	CHECK(After(text, "Jira rejected ") + Before(text, " was rejected", " were rejected") == rejected);
	const auto of = text.find(" changes");
	const auto named = After(text, ". Of ") + (of == std::string::npos ? 0 : After(text.substr(0, of), " of "));
	CHECK((named == total || count[Status::UNKNOWN])); // which speaks of "the others"
	const std::string see = ". See jira_last_commit()";
	CHECK((text.size() > see.size() && text.substr(text.size() - see.size()) == see));
	CHECK(text.find("..") == std::string::npos);
}

void PlayOne(Rng &rng) {
	World world(rng);
	auto staged = world.Stage();
	FlushOptions options;
	options.commit_id = COMMIT;
	options.secret = "j";
	if (rng.Int(0, 1)) {
		options.projects.ids = {"10000"};
		options.projects.keys = {"SUP"};
	}
	options.notify_users = rng.Int(0, 2) == 0;
	options.max_retries = rng.Int(0, 3);
	options.account_id = world.knows_account ? "me" : "";
	options.redact = [](const std::string &text) {
		auto out = text;
		for (auto &secret : {TOKEN, EMAIL}) {
			for (size_t at; (at = out.find(secret)) != std::string::npos;) {
				out.replace(at, secret.size(), "***");
			}
		}
		return out;
	};
	Flush flush(staged, options);
	const int stops = rng.Pick<int>({0, 0, 0, 4}), silence = rng.Pick<int>({0, 0, 0, 5});
	bool cancelled = false, given_up = false, deaf = false;
	Millis now = 1000;
	size_t last_sent = 0;
	std::map<std::string, std::string> status_read;
	//! By change: the flush was told something else than NOT_SENT about its SEND, or nothing at all.
	std::vector<bool> may_be_out(staged.size(), false);
	const auto out = [&](const Step &step) {
		for (auto i : step.kind == Kind::SEND ? step.changes : std::vector<size_t>()) {
			may_be_out[i] = true;
		}
	};
	int steps = 0;
	std::string log;
	for (;; steps++) {
		REQUIRE(steps < 1000);
		if (rng.Int(0, 99) < stops) {
			flush.Cancel();
			cancelled = true;
		}
		const auto step = flush.Next(now);
		if (step.kind == Kind::DONE) {
			break;
		}
		log += " " + std::to_string(static_cast<int>(step.kind));
		REQUIRE(step.wait >= 0);
		now += step.wait;
		const auto &changes = flush.Changes();
		if (step.kind == Kind::SEND) {
			INFO("steps" << log);
			REQUIRE_FALSE(world.stopped);
			REQUIRE_FALSE(cancelled);
			REQUIRE_FALSE(given_up);
			REQUIRE(!step.changes.empty());
			REQUIRE(step.changes.size() <= 50);
			REQUIRE((!step.silent || (world.administrator && !options.notify_users)));
			for (auto i : step.changes) {
				auto &c = changes[i];
				log += "/" + std::to_string(c.seq);
				REQUIRE(c.status == Status::PENDING);
				REQUIRE_FALSE(world.made[i]);
				REQUIRE_FALSE(world.unclear[i]);
				REQUIRE(c.seq >= last_sent); // the same again after a 429
				last_sent = c.seq;
				if (c.op == ChangeOp::INSERT) {
					REQUIRE(c.statement == changes[step.changes[0]].statement);
					continue;
				}
				REQUIRE(step.changes.size() == 1);
				for (size_t j = 0; j < i; j++) {
					REQUIRE((changes[j].issue_id != c.issue_id || changes[j].op == ChangeOp::INSERT ||
					         changes[j].status == Status::APPLIED));
				}
				const auto &issue = world.issues[c.issue_id];
				const bool text = c.op == ChangeOp::UPDATE && c.fields[0].id == "description";
				const bool looks = c.op == ChangeOp::DELETE || c.op == ChangeOp::TRANSITION ||
				                   c.op == ChangeOp::COMMENT || c.op == ChangeOp::LINK || c.op == ChangeOp::UPLOAD ||
				                   text;
				REQUIRE(step.look_again == looks);
				if (looks) {
					REQUIRE((options.projects.ids.empty() || issue.project == "10000"));
				}
				if (c.op == ChangeOp::LINK) {
					const auto &other = world.issues[c.linked_id];
					REQUIRE_FALSE(other.deleted);
					REQUIRE((options.projects.ids.empty() || other.project == "10000"));
				}
				if (c.op == ChangeOp::UPLOAD) { // whatever PROJECTS says: customers may see it elsewhere
					REQUIRE((issue.project == c.seen.project_id && !issue.deleted));
				}
				if (c.op == ChangeOp::TRANSITION) {
					REQUIRE(issue.status == world.entitled[c.issue_id].first);
				}
				if (text) {
					REQUIRE(issue.text == world.entitled[c.issue_id].second);
				}
			}
		}
		auto reply = world.Do(step, changes, now);
		if (step.kind == Kind::READ) {
			for (auto i : step.changes) {
				status_read[changes[i].issue_id] = world.issues[changes[i].issue_id].status;
			}
		}
		now += rng.Pick<Millis>({0, 100, 100, 700, 40000});
		if (rng.Int(0, 399) < stops) {
			flush.GiveUp("out of memory");
			out(step);
			given_up = true;
			world.disturbed = true;
			continue;
		}
		if (deaf || rng.Int(0, 99) < silence) {
			deaf = deaf || rng.Int(0, 1);
			world.disturbed = true;
			world.stopped = world.stopped || step.kind == Kind::SEND;
			if (rng.Int(0, 1)) {
				out(step);
				continue; // nobody says what became of it
			}
			reply = Reply();
			reply.cause = "no answer";
		}
		cancelled = cancelled || reply.cancelled;
		if (reply.kind != Reply::Kind::NOT_SENT) {
			out(step);
		}
		world.stopped = world.stopped || (!reply.stop.empty() && !reply.cancelled);
		flush.Done(step, reply, now);
	}
	REQUIRE(flush.Next(now).kind == Kind::DONE);
	world.Late(flush.Changes(), now + 1000000);

	const auto &changes = flush.Changes();
	std::string all = flush.ErrorText(true);
	REQUIRE(changes.size() == staged.size());
	for (size_t i = 0; i < changes.size(); i++) {
		auto &c = changes[i];
		all += "\n" + c.error_message + c.error_detail;
		INFO("steps" << log);
		INFO("change " << c.seq << " " << OpName(c.op) << " " << c.issue_id << " " << StatusName(c.status) << " "
		               << VerificationName(c.verification) << ": " << c.error_message);
		REQUIRE(c.seq == staged[i].seq);
		REQUIRE(c.status != Status::PENDING);
		// what was surely not sent is never unknown
		REQUIRE((may_be_out[i] || c.status != Status::UNKNOWN));
		REQUIRE((c.verification == Verification::NONE) == (c.status != Status::APPLIED || c.op == ChangeOp::DELETE));
		REQUIRE((!c.held_back || (c.status == Status::REJECTED && c.error_message.find("not sent: ") == 0)));
		if (c.status == Status::APPLIED) {
			const bool already = c.op == ChangeOp::TRANSITION && c.mailed == Mailed::NO && c.http_status == 0 &&
			                     status_read[c.issue_id] == c.to_status_id;
			// Jira said yes and did nothing: that is seen by `updated`, unless a colleague moved it or nobody answers
			const bool ignored = world.ignored[i] && (c.verification == Verification::DIFFERENT ||
			                                          (c.op == ChangeOp::LINK && !c.error_message.empty()));
			const bool there = c.op == ChangeOp::UPLOAD && world.IsThere(c);
			REQUIRE((c.op != ChangeOp::UPLOAD || there));
			REQUIRE((world.made[i] || world.held[i] || already || ignored || there));
			for (size_t j = 0; there && j < i; j++) {
				REQUIRE(changes[j].child_id != c.child_id);
			}
			if (c.op == ChangeOp::INSERT && !c.issue_id.empty() && c.verification != Verification::UNVERIFIABLE) {
				REQUIRE(world.issues[c.issue_id].row == c.seq);
				REQUIRE(c.key == "SUP-" + c.issue_id);
			}
			if (world.made[i]) {
				REQUIRE(((c.mailed == Mailed::YES) || !world.mailed[i]));
			}
		} else if (c.status == Status::UNKNOWN) {
			REQUIRE(c.mailed == Mailed::NOT_KNOWN);
		} else {
			REQUIRE((c.status == Status::SKIPPED || !world.refused_nobody[i]));
			REQUIRE_FALSE(world.made[i]);
			REQUIRE(c.mailed == Mailed::NO);
		}
		if (!world.disturbed && !cancelled) { // nothing in the way: nothing may be left open or undone
			REQUIRE(c.status != Status::UNKNOWN);
			REQUIRE(
			    (c.status != Status::SKIPPED || c.error_message.find("an earlier change of ") != std::string::npos));
			REQUIRE((c.status != Status::REJECTED || c.held_back));
			REQUIRE(c.error_message.find("since ") == std::string::npos); // nobody else was there
			REQUIRE((c.status != Status::APPLIED || c.verification != Verification::DIFFERENT));
			// but the links of an issue that is gone: nobody can read them back
			const bool gone = c.op == ChangeOp::LINK && world.DeletesAnEnd(changes, i);
			const bool whose = c.op == ChangeOp::UPLOAD && !world.knows_account;
			REQUIRE((c.status != Status::APPLIED || c.verification != Verification::UNVERIFIABLE || gone || whose));
		}
	}
	INFO(all);
	REQUIRE(all.find(TOKEN) == std::string::npos);
	REQUIRE(all.find(EMAIL) == std::string::npos);
	CheckText(flush);
}

} // namespace

TEST_CASE("whole flushes against a Jira that knows the truth", "[flush][property]") {
	const int rounds = FuzzRounds(3000);
	for (int round = 0; round < rounds; round++) {
		Rng rng;
		rng.gen.seed(FuzzSeed() + static_cast<unsigned>(round));
		INFO("JIRA_FUZZ_SEED=" << FuzzSeed() + static_cast<unsigned>(round));
		PlayOne(rng);
	}
}
