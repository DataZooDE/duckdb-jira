#include "jira_site_write.hpp"

#include "jira_gateway.hpp"
#include "jira_json.hpp"
#include "jira_site_login.hpp"
#include "jira_surrogates.hpp"

#include "datazoo/http_duckdb/query.hpp"

namespace duckdb {
namespace jira {

namespace http = datazoo::http;

namespace {

//! How old may be what was read right before a change, if the change has to wait for its turn.
constexpr std::chrono::seconds LOOK_AGAIN_WAIT {1};

Reply Without(Reply::Kind kind, string cause) {
	Reply reply;
	reply.kind = kind;
	reply.cause = std::move(cause);
	return reply;
}

//! Not sent, and what was read before is too old by now: to be read again, at once.
Reply ReadAgain(string cause) {
	auto reply = Without(Reply::Kind::NOT_SENT, std::move(cause));
	reply.retry_after = 0;
	reply.uncounted = true;
	return reply;
}

//! The header that was fetched before the request counts as sent. The exchange gets no other one.
class GivenHeader : public http::Authenticator {
public:
	GivenHeader(const http::Authenticator &login, string value_p)
	    : origin(login.For()), identity(login.Identity()), value(std::move(value_p)) {
	}
	const Origin &For() const override {
		return origin;
	}
	std::string Authorization(const std::string &, const http::Canceller &) override {
		return value;
	}
	std::string Identity() const override {
		return identity;
	}

private:
	const Origin origin;
	const string identity, value;
};

} // namespace

struct SiteWriter::State {
	State(ClientContext &context, shared_ptr<Site> site_p)
	    : site(std::move(site_p)), parts(site->ForCommit(context)), logger(context.logger) {
	}

	const shared_ptr<Site> site;
	CommitParts parts; //!< account_id: empty until it is known
	const shared_ptr<Logger> logger;

	string replacement; //!< the header that came after a refused one, until an answer accepts it
	//! The change that LOOK_AGAIN gave back for a new header, until one is accepted. The reads in between accept that
	//! header, but if this change is refused again, no other one helps.
	string refused_change;

	enum class Way { READ, DOWNLOAD, WRITE, LOOK_AGAIN };
	static bool Reads(Way way) {
		return way == Way::READ || way == Way::DOWNLOAD;
	}
	Reply Send(const Request &request, const http::Canceller &canceller, Way way, Response *answer = nullptr);
	Reply Try(Request request, const http::Canceller &canceller, Way way, bool &may_be_out, Response *answer);
	bool Authorize(const string &refused, const http::Canceller &canceller, string &header, Reply &failed) const;
	string WhyRefused(const Request &request, http::Response answer) const;
	Reply Answered(const Request &request, http::Response &answer, Way way);
	LoginVerdict Verdict(const Request &request, const http::Response &answer, const Reply &reply);
};

//! writes.md, P-3.
LoginVerdict SiteWriter::State::Verdict(const Request &request, const http::Response &answer, const Reply &reply) {
	auto named = answer.Header("x-aaccountid");
	const auto reason = answer.Header("x-seraph-loginreason");
	const bool failed = answer.status == 401 || (!reason.empty() && reason != "OK");
	const auto myself = site->Api().Myself();
	if (!failed && answer.status == 200 && reply.json && request.method == myself.method &&
	    request.target == myself.target) {
		const auto doc = ReadJson(reply.body);
		const auto id = JsonText(JsonRoot(doc), "accountId");
		named = named.empty() || named == id ? id : string(); // the header and the text disagree: nobody
		if (parts.account_id.empty()) {
			parts.account_id = named;
		}
	}
	if (!named.empty() && named == parts.account_id) {
		return LoginVerdict::PROVEN;
	}
	return failed ? LoginVerdict::DEAD : LoginVerdict::NOT_KNOWN;
}

Reply SiteWriter::State::Answered(const Request &request, http::Response &answer, Way way) {
	Reply reply;
	reply.kind = Reply::Kind::ANSWERED;
	reply.http_status = answer.status;
	const bool file = way == Way::DOWNLOAD && answer.status == 200;
	if (!file && answer.Header("content-type").find("json") != string::npos) {
		ReplaceHalfSurrogates(answer.body);
		const auto start = answer.body.find_first_not_of(" \t\r\n");
		reply.json = start != string::npos && (answer.body[start] == '{' || answer.body[start] == '[');
	}
	// an e-mail address can be a value there, and is compared with what was sent
	reply.body = file ? std::move(answer.body) : parts.bodies->Redact(std::move(answer.body));
	const auto pause = AskedPause(answer, http::Clock::System().UnixSeconds());
	reply.retry_after = pause < 0 ? -1 : pause * 1000;
	reply.for_one_issue = answer.Header("ratelimit-reason") == "jira-per-issue-on-write";
	reply.login = Verdict(request, answer, reply);
	return reply;
}

//! The header of the next request, another one than `refused`. False: nothing is out, and `failed` says why.
bool SiteWriter::State::Authorize(const string &refused, const http::Canceller &canceller, string &header,
                                  Reply &failed) const {
	try {
		header = parts.login->Authorization(refused, canceller);
		if (canceller.Stopped()) { // a renewal is not left halfway, so this can be some time after Ctrl-C
			throw InterruptException();
		}
	} catch (InterruptException &) {
		failed = Without(Reply::Kind::NOT_SENT, "cancelled");
		failed.cancelled = true;
		return false;
	} catch (LoginStopped &e) {
		const auto redacted = [&](const string &text) {
			return parts.redactor->Redact(text);
		};
		failed = Without(Reply::Kind::NOT_SENT, redacted(e.trouble.reason + ". " + e.trouble.advice));
		failed.stop = redacted(e.trouble.reason);
		failed.next = {redacted(e.trouble.next.fix), redacted(e.trouble.next.when)};
		return false;
	} catch (std::exception &e) {
		const string ours = "jira: ";
		auto why = parts.redactor->Redact(ErrorData(e).RawMessage());
		why = why.compare(0, ours.size(), ours) == 0 ? why.substr(ours.size()) : why;
		failed = Without(Reply::Kind::NOT_SENT, why);
		failed.stop = why;
		return false;
	}
	if (!http::IsHeaderValue(header)) { // the exchange would say so when the request counts as sent
		failed = Without(Reply::Kind::NOT_SENT, "the login contains a line break or another control character");
		return false;
	}
	return true;
}

//! As every other statement says it (L25).
string SiteWriter::State::WhyRefused(const Request &request, http::Response answer) const {
	try {
		site->CheckAnswer(request, answer, false);
	} catch (std::exception &e) {
		return ErrorData(e).RawMessage();
	}
	return "Jira refused the login";
}

Reply SiteWriter::State::Try(Request request, const http::Canceller &canceller, Way way, bool &may_be_out,
                             Response *answer) {
	if (!site->Base().Covers(request)) {
		return Without(Reply::Kind::NOT_SENT, OTHER_ADDRESS);
	}
	const auto mistake = PauseMistake(*parts.traffic, parts.limits);
	if (!mistake.empty()) {
		auto reply = Without(Reply::Kind::NOT_SENT, mistake);
		reply.retry_after = parts.traffic->PauseLeft(std::chrono::steady_clock::now()) * 1000;
		return reply;
	}
	request.brief = true; // it does not wait for the streams of a scan
	auto policy = RetryPolicy(parts.limits, parts.traffic, http::Clock::System());
	if (!Reads(way)) {
		request.repeat = http::Repeat::NOT_PROCESSED_ONLY; // whatever the caller thinks: never twice
		request.leave_when_stopped = false;
	}
	if (way == Way::LOOK_AGAIN) {
		policy.max_retries = 0;
		policy.longest_wait = LOOK_AGAIN_WAIT;
	}
	const auto remember = policy.observe;
	policy.observe = [&](const Request &sent, const http::Attempt &attempt) {
		http::LogAttempt(*logger, parts.redactor.get(), sent, attempt);
		remember(sent, attempt);
	};
	auto stopping = canceller;
	if (canceller.stopped) {
		stopping.stopped = [&canceller] {
			try {
				return canceller.stopped();
			} catch (...) { // the exchange would forget what became of the request
				return true;
			}
		};
	}
	string header;
	Reply failed;
	const auto asked = std::chrono::steady_clock::now();
	if (!Authorize(string(), stopping, header, failed)) {
		return failed;
	}
	if (way == Way::LOOK_AGAIN && std::chrono::steady_clock::now() - asked > LOOK_AGAIN_WAIT) {
		return ReadAgain("a new access token had to be fetched first");
	}
	http::Attempt attempt;
	while (true) {
		GivenHeader login(*parts.login, header);
		http::Exchange exchange(
		    {Reads(way) ? *parts.reads : *parts.writes, parts.pool, parts.traffic->governor, http::Clock::System()},
		    request, stopping, policy, &login);
		may_be_out = true;
		attempt = exchange.Run().attempt;
		if (!attempt.Answered()) {
			break;
		}
		auto &response = attempt.response;
		const auto kind = KindOf401(response);
		const auto change = Reads(way) ? string() : request.method + " " + request.target;
		const bool may_renew = header != replacement && (change.empty() || change != refused_change);
		Reply why; // `stop` and what belongs to it
		if (kind == Unauthorized::SCOPE) {
			may_be_out = false; // it did not run (RFC 9110, 15.5.2)
			why.stop = why.cause = WhyRefused(request, response);
			why.next.when = " after that"; // the reason ends with what is to be done about the scope
		} else if (may_renew && (Reads(way) ? ReadWantsNewToken(response) : kind == Unauthorized::TOKEN)) {
			may_be_out = false;
			string next;
			if (!Authorize(header, stopping, next, failed)) {
				if (failed.cancelled) {
					return failed;
				}
				why = failed;
			} else if (next != header) {
				replacement = header = std::move(next);
				if (way == Way::LOOK_AGAIN) {
					refused_change = change;
					return ReadAgain("Jira refused the access token, and a new one had to be fetched");
				}
				continue;
			}
		}
		if (answer) {
			answer->status = response.status;
			answer->headers = response.headers;
		}
		auto reply = Answered(request, response, way);
		if (!why.stop.empty()) {
			reply.stop = why.stop;
			reply.next = why.next;
			reply.cause = why.cause;
		}
		if (reply.http_status != 401 && reply.login != LoginVerdict::DEAD && (reply.json || reply.http_status == 204)) {
			replacement.clear();
			if (!Reads(way)) {
				refused_change.clear();
			}
		}
		return reply;
	}
	auto cause = attempt.error;
	if (attempt.failure == http::Failure::TLS) {
		cause +=
		    ". If the site or a proxy uses a certificate authority of your own, name its file in jira_ca_cert_file";
	}
	auto reply = Without(attempt.sent == http::Sent::NO ? Reply::Kind::NOT_SENT : Reply::Kind::LOST,
	                     parts.redactor->Redact(cause));
	reply.cancelled = attempt.failure == http::Failure::CANCELLED;
	const auto left = parts.traffic->PauseLeft(std::chrono::steady_clock::now());
	if (reply.kind == Reply::Kind::NOT_SENT && left > 0) {
		reply.retry_after = left * 1000;
	}
	return reply;
}

Reply SiteWriter::State::Send(const Request &request, const http::Canceller &canceller, Way way, Response *answer) {
	bool may_be_out = false;
	string cause;
	try {
		return Try(request, canceller, way, may_be_out, answer);
	} catch (std::exception &e) {
		cause = parts.redactor->Redact(ErrorData(e).RawMessage());
	} catch (...) { // NOLINT: the flush has to know what became of the change
		cause = "an unknown error";
	}
	return Without(may_be_out ? Reply::Kind::LOST : Reply::Kind::NOT_SENT, cause);
}

SiteWriter::SiteWriter(ClientContext &context, shared_ptr<Site> site) : state(new State(context, std::move(site))) {
}

SiteWriter::~SiteWriter() = default;

Reply SiteWriter::Read(const Request &request, const http::Canceller &canceller) {
	return state->Send(request, canceller, State::Way::READ);
}

Reply SiteWriter::Download(const Request &request, const http::Canceller &canceller) {
	return state->Send(request, canceller, State::Way::DOWNLOAD);
}

const std::string &SiteWriter::AccountId() const {
	return state->parts.account_id;
}

Reply SiteWriter::Write(const Request &request, const http::Canceller &canceller, bool look_again, Response *answer) {
	return state->Send(request, canceller, look_again ? State::Way::LOOK_AGAIN : State::Way::WRITE, answer);
}

} // namespace jira
} // namespace duckdb
