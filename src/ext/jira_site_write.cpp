#include "jira_site_write.hpp"

#include "jira_json.hpp"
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

} // namespace

struct SiteWriter::State {
	State(ClientContext &context, shared_ptr<Site> site_p)
	    : site(std::move(site_p)), parts(site->ForCommit(context)), logger(context.logger) {
		auto &login = site->Login();
		token.Add(login.token);
		token.Add(login.email + ":" + login.token);
	}

	const shared_ptr<Site> site;
	CommitParts parts; //!< account_id: empty until it is known
	const shared_ptr<Logger> logger;
	//! For bodies: an e-mail address can be a value there, and is compared with what was sent.
	http::Redactor token;

	enum class Way { READ, WRITE, LOOK_AGAIN };
	Reply Send(const Request &request, const http::Canceller &canceller, Way way, Response *answer = nullptr);
	Reply Try(Request request, const http::Canceller &canceller, Way way, bool &may_be_out, Response *answer);
	Reply Answered(const Request &request, http::Response &answer);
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

Reply SiteWriter::State::Answered(const Request &request, http::Response &answer) {
	Reply reply;
	reply.kind = Reply::Kind::ANSWERED;
	reply.http_status = answer.status;
	if (answer.Header("content-type").find("json") != string::npos) {
		ReplaceHalfSurrogates(answer.body);
		const auto start = answer.body.find_first_not_of(" \t\r\n");
		reply.json = start != string::npos && (answer.body[start] == '{' || answer.body[start] == '[');
	}
	reply.body = token.Redact(std::move(answer.body));
	const auto pause = AskedPause(answer, http::Clock::System().UnixSeconds());
	reply.retry_after = pause < 0 ? -1 : pause * 1000;
	reply.for_one_issue = answer.Header("ratelimit-reason") == "jira-per-issue-on-write";
	reply.login = Verdict(request, answer, reply);
	return reply;
}

Reply SiteWriter::State::Try(Request request, const http::Canceller &canceller, Way way, bool &may_be_out,
                             Response *answer) {
	if (request.origin != site->Login().origin) {
		return Without(Reply::Kind::NOT_SENT, "a request to another address than the site's");
	}
	const auto mistake = PauseMistake(*parts.traffic, parts.limits);
	if (!mistake.empty()) {
		auto reply = Without(Reply::Kind::NOT_SENT, mistake);
		reply.retry_after = parts.traffic->PauseLeft(std::chrono::steady_clock::now()) * 1000;
		return reply;
	}
	request.brief = true; // it does not wait for the streams of a scan
	auto policy = RetryPolicy(parts.limits, parts.traffic, http::Clock::System());
	if (way != Way::READ) {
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
	http::Exchange exchange(
	    {way == Way::READ ? *parts.reads : *parts.writes, parts.pool, parts.traffic->governor, http::Clock::System()},
	    request, stopping, policy, parts.login.get());
	may_be_out = true;
	auto outcome = exchange.Run();
	auto &attempt = outcome.attempt;
	if (attempt.Answered()) {
		if (answer) {
			answer->status = attempt.response.status;
			answer->headers = attempt.response.headers;
		}
		return Answered(request, attempt.response);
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

Reply SiteWriter::Write(const Request &request, const http::Canceller &canceller, bool look_again, Response *answer) {
	return state->Send(request, canceller, look_again ? State::Way::LOOK_AGAIN : State::Way::WRITE, answer);
}

} // namespace jira
} // namespace duckdb
