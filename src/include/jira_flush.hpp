// The flush of the staged changes at COMMIT: what is sent next, what an answer means for each change, and what COMMIT
// says. It decides and sends nothing: src/ext/jira_commit.cpp does each Step and reports the Reply
// (docs/design/writes.md, P-8). No DuckDB, no clock: whoever calls says what time it is.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "jira_change.hpp"
#include "jira_ids.hpp"
#include "jira_next_step.hpp"

namespace duckdb {
namespace jira {

//! Milliseconds of a clock that never goes back.
using Millis = int64_t;

struct FlushOptions {
	std::string commit_id;     //!< a random UUID
	std::string secret, site;  //!< for texts
	//! Of the login, as X-AACCOUNTID names it. Empty: a file cannot be told from a colleague's, so a lost upload stays
	//! unknown.
	std::string account_id;
	NextStep refused_login;    //!< what helps when Jira does not accept the login
	ProjectScope projects;     //!< PROJECTS: read again before an issue is changed
	bool notify_users = false; //!< jira_notify_users
	int max_retries = 5;       //!< of a change that Jira put off (429) and that needs a new look first
	Millis max_wait = 120000;  //!< jira_max_retry_wait
	Millis settle = 30000;     //!< how long a lost change is looked for
	//! Removes credentials. Called for every text of the site after its JSON was decoded.
	std::function<std::string(const std::string &)> redact;
};

struct Step {
	enum class Kind {
		LOGIN,        //!< GET /myself
		RIGHTS,       //!< GET /mypermissions of project_id: may its edits be silent?
		PROJECT,      //!< GET /project/<project_id>: is it still visible?
		READ,         //!< bulkfetch of the issues of `changes`, at most 100, with `fields`
		WAYS,         //!< the transitions of the issue of `changes`, with their fields
		SEND,         //!< `changes` themselves: one, or up to 50 creates of one statement
		READ_BACK,    //!< as READ, after the change
		READ_MARKERS, //!< bulkfetch of the created issues of `changes`, with `fields` and the marker
		FIND_CREATED, //!< search for the marker among what this login created: `minutes`, `project_ids`, `page_token`
		FIND_CHILD,   //!< the comments or worklogs of the issue of `changes`, with the marker
		DOWNLOAD,     //!< the bytes of the file `attachment_id`, at most `max_bytes`
		DONE
	};
	Kind kind = Kind::DONE;
	std::vector<size_t> changes; //!< positions in Changes()
	std::string project_id;
	std::vector<std::string> fields;
	std::vector<std::string> project_ids; //!< FIND_CREATED: where the lost creates went, never empty
	int minutes = 0;                      //!< FIND_CREATED: how far back, by the clock of the site
	std::string page_token;               //!< FIND_CREATED: of the page before
	size_t start_at = 0;                  //!< FIND_CHILD
	std::string attachment_id;            //!< DOWNLOAD
	uint64_t max_bytes = 0;               //!< DOWNLOAD: the size that Jira names; 0 is an empty file, not "no limit"
	Millis wait = 0;                      //!< before it, and it can be cancelled
	Millis until = -1;                    //!< a later answer is of no use; -1: always of use
	bool silent = false;                  //!< SEND: with notifyUsers=false
	//! SEND: an answer 429, and a request that was not sent, come back instead of being repeated: what was read before
	//! must be read again. For deletes, transitions and rich text.
	bool look_again = false;
};

enum class LoginVerdict {
	PROVEN,   //!< the answer names our account
	DEAD,     //!< it says that the login failed
	NOT_KNOWN //!< neither: LOGIN is asked next
};

struct Reply {
	enum class Kind {
		ANSWERED,
		NOT_SENT, //!< Jira cannot have seen it
		LOST      //!< it can have, and there is no answer
	};
	Kind kind = Kind::LOST;
	int http_status = 0;
	//! Without half surrogates and the token; to be redacted once decoded. But a 200 to a DOWNLOAD: as it came, byte
	//! for byte, as it is compared. It is never shown.
	std::string body;
	bool json = false;          //!< by its content type and its first character: never a page of a proxy
	std::string cause;          //!< without an answer: why. With `stop`: that and the advice for a single statement
	Millis retry_after = -1;    //!< -1: Jira names no time
	bool for_one_issue = false; //!< RateLimit-Reason jira-per-issue-on-write
	bool cancelled = false;     //!< without an answer: by the user; a change is NOT_SENT then
	LoginVerdict login = LoginVerdict::NOT_KNOWN;
	//! Not empty: nothing more can be sent, and this is why: no access token to be had, or a missing scope. Not the
	//! same as a login that is DEAD: an outage must not be reported as a refused login. For a change the kind says
	//! whether it can have been made: an answer that is not clear is `unknown` whatever stands here. Only the reason:
	//! what helps is `next`, as only the flush knows whether something was applied.
	std::string stop;
	NextStep next; //!< with `stop`
	//! NOT_SENT only because a new token had to be fetched first, which took longer than what was read may be old. Read
	//! again and send, without counting it as one of max_retries.
	bool uncounted = false;
};

class Flush {
public:
	Flush(std::vector<StagedChange> changes, FlushOptions options);
	~Flush();
	Flush(const Flush &) = delete;
	Flush &operator=(const Flush &) = delete;

	//! The next request; DONE when there is none. A change is given out with SEND once, and again only after an answer
	//! 429 or NOT_SENT. Every Step but DONE is answered with Done before the next call; without it, it counts as lost.
	Step Next(Millis now);
	void Done(const Step &step, const Reply &reply, Millis now);

	//! Nothing can be sent at all: every change is skipped.
	void NotStarted(const std::string &why);
	//! The user stopped the COMMIT: no new change is sent. What is lost is still looked for, with a canceller of its
	//! own. The same as a Reply that is `cancelled`; a second one of those ends the looking too.
	void Cancel();
	//! What is not settled stays unknown, also what was given out with SEND and has no answer yet; the next Step is
	//! DONE. For a second stop, and for an exception on the way.
	void GiveUp(const std::string &why);

	//! No change is PENDING once Next has returned DONE.
	const std::vector<StagedChange> &Changes() const;
	//! Issues that were changed or can have been changed, as far as their ids are known: for the reads that follow.
	std::vector<std::string> TouchedIssues() const;
	//! What COMMIT says; empty if it succeeds. `strict`: a value that was stored differently fails it too.
	std::string ErrorText(bool strict) const;

private:
	struct State;
	std::unique_ptr<State> state;
};

} // namespace jira
} // namespace duckdb
