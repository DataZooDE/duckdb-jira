#include "jira_site.hpp"

#include "jira_error.hpp"
#include "jira_extension.hpp"
#include "jira_internal.hpp"
#include "jira_json.hpp"
#include "jira_login_text.hpp"
#include "jira_metadata.hpp"
#include "jira_names.hpp"
#include "jira_retry.hpp"
#include "jira_site_login.hpp"
#include "jira_site_write.hpp"
#include "jira_surrogates.hpp"

#include "datazoo/http/httplib_transport.hpp"
#include "datazoo/http_duckdb/query.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "duckdb_compat.hpp"

#include <openssl/evp.h>

#include <atomic>
#include <cstdlib>
#include <map>
#ifndef _WIN32
#include <pthread.h>
#endif

namespace duckdb {
namespace jira {

namespace http = datazoo::http;

namespace {

constexpr const char *CANNOT = "Jira cannot be reached";
constexpr const char *LIMITS = "Try again later; jira_max_retries is how often a request is repeated, "
                               "jira_max_retry_wait how long it may wait";
constexpr std::chrono::seconds READ_TIMEOUT {60}; // without a byte
//! 50 creates in one request took 17 s (J-120), and a change without an answer is one whose outcome nobody knows.
constexpr std::chrono::seconds WRITE_TIMEOUT {180};
constexpr std::chrono::minutes TRANSPORT_AGE {5}; // a changed trust store of the system is noticed then
constexpr size_t MAX_TRANSPORTS = 16;

//! Of all parts, each with its length: what outlives a secret keeps only this.
string Hash(const vector<string> &parts) {
	string text;
	for (auto &part : parts) {
		text += std::to_string(part.size()) + ":" + part;
	}
	unsigned char digest[EVP_MAX_MD_SIZE];
	unsigned int size = 0;
	if (EVP_Digest(text.data(), text.size(), digest, &size, EVP_sha256(), nullptr) != 1) {
		throw IOException("jira: SHA-256 is not available");
	}
	return string(reinterpret_cast<const char *>(digest), size);
}

//! What all requests of this process share.
class Wire {
public:
	//! Never destroyed: OpenSSL may be gone before static destructors run. A forked child gets its own, because it must
	//! neither use the parent's connections nor wait for a lock that another thread held at that moment.
	static Wire &Get() {
		static std::atomic<Wire *> wire {nullptr};
		static std::once_flag once;
		std::call_once(once, [] {
			wire = new Wire();
#ifndef _WIN32
			pthread_atfork(nullptr, nullptr, [] { wire = new Wire(); });
#endif
		});
		return *wire.load();
	}

	http::ConnectionPool pool;

	//! One per address, kept for good: a pause that a site asked for outlives the query that ran into it.
	std::shared_ptr<SiteTraffic> TrafficOf(const string &address) {
		std::lock_guard<std::mutex> guard(lock);
		auto &traffic = traffics[address];
		if (!traffic) {
			traffic = std::make_shared<SiteTraffic>();
		}
		return traffic;
	}

	//! Reading the trust store takes long, so one transport serves many requests. Throws std::invalid_argument for a CA
	//! file without certificates.
	std::shared_ptr<http::Transport> TransportOf(const string &ca_pem, std::chrono::seconds read_timeout) {
		const auto key = Hash({ca_pem, std::to_string(read_timeout.count())});
		const auto now = std::chrono::steady_clock::now();
		std::lock_guard<std::mutex> guard(lock);
		for (auto it = transports.begin(); it != transports.end();) {
			it = now - it->second.made > TRANSPORT_AGE ? transports.erase(it) : std::next(it);
		}
		const auto found = transports.find(key);
		if (found != transports.end()) {
			return found->second.transport;
		}
		http::TransportConfig config; // its defaults: certificates are checked, 30 s to connect
		config.read_timeout = read_timeout;
		config.ca_pem = ca_pem;
		config.user_agent = "duckdb-jira/" + JiraExtension().Version();
		auto transport = std::make_shared<http::HttplibTransport>(config);
		if (transports.size() >= MAX_TRANSPORTS) {
			transports.clear();
		}
		transports[key] = {transport, now};
		return transport;
	}

private:
	struct Made {
		std::shared_ptr<http::Transport> transport;
		http::TimePoint made;
	};
	std::mutex lock;
	std::map<string, std::shared_ptr<SiteTraffic>> traffics;
	std::map<string, Made> transports;
};

Value Setting(ClientContext &context, const char *name) {
	Value value;
	duckdb_compat::TryGetContextSetting(context, name, value);
	return value;
}

int64_t Number(ClientContext &context, const char *name) {
	return Setting(context, name).GetValue<int64_t>(); // the settings refuse NULL
}

RetryLimits Limits(ClientContext &context) {
	RetryLimits limits;
	limits.max_retries = static_cast<int>(Number(context, "jira_max_retries"));
	limits.max_wait_seconds = Number(context, "jira_max_retry_wait");
	return limits;
}

//! Whom to trust: the file that the user named, or the system's store if there is none.
struct Trust {
	string name, path, pem;
};

Trust ReadTrust(ClientContext &context, const Origin &origin) {
	Trust trust;
	auto &name = trust.name, &path = trust.path, &pem = trust.pem;
	if (origin.Secure()) {
		const auto setting = Setting(context, "jira_ca_cert_file");
		name = "jira_ca_cert_file";
		path = setting.IsNull() ? string() : setting.ToString();
		if (path.empty()) {
			const auto env = std::getenv("SSL_CERT_FILE");
			name = "SSL_CERT_FILE";
			path = env ? env : "";
		}
	}
	if (!path.empty()) {
		try {
			auto file = FileSystem::GetFileSystem(context).OpenFile(path, FileOpenFlags::FILE_FLAGS_READ);
			pem.resize(static_cast<size_t>(file->GetFileSize()));
			file->Read(&pem[0], pem.size());
		} catch (std::exception &e) {
			throw InvalidInputException("jira: cannot read " + name + " '" + path + "': " + ErrorData(e).RawMessage());
		}
		if (pem.empty()) { // the library would take the system's trust store
			throw InvalidInputException("jira: cannot use " + name + " '" + path + "': the file is empty");
		}
	}
	return trust;
}

std::shared_ptr<http::Transport> TransportFor(const Trust &trust, std::chrono::seconds read_timeout) {
	try {
		return Wire::Get().TransportOf(trust.pem, read_timeout);
	} catch (std::invalid_argument &e) {
		throw InvalidInputException("jira: cannot use " + trust.name + " '" + trust.path + "': " + e.what());
	}
}

std::shared_ptr<http::Transport> OpenTransport(ClientContext &context, const Origin &origin) {
	return TransportFor(ReadTrust(context, origin), READ_TIMEOUT);
}

//! Fails at once if the site is known to want a longer pause than a request may wait.
void CheckPause(const SiteTraffic &traffic, const RetryLimits &limits) {
	const auto mistake = PauseMistake(traffic, limits);
	if (!mistake.empty()) {
		throw IOException("jira: " + mistake);
	}
}

//! Sends nothing but what is below the base. Behind the gateway all sites share one origin, by which the exchange
//! decides who gets the login; and the requests of a scan pass nothing else that could look.
class FencedTransport : public http::Transport {
public:
	FencedTransport(std::shared_ptr<http::Transport> inner_p, SiteBase base_p)
	    : inner(std::move(inner_p)), base(std::move(base_p)) {
	}
	std::unique_ptr<http::Connection> Open(const Origin &origin) override {
		return std::unique_ptr<http::Connection>(new Fenced(inner->Open(origin), base));
	}
	//! The pool keeps the connections with their fence.
	std::string Identity(const Origin &origin) const override {
		return inner->Identity(origin) + base.prefix;
	}

private:
	class Fenced : public http::Connection {
	public:
		Fenced(std::unique_ptr<http::Connection> inner_p, SiteBase base_p)
		    : inner(std::move(inner_p)), base(std::move(base_p)) {
		}
		http::Attempt Send(const Request &request, const http::HeaderList &extra,
		                   const http::Canceller &canceller) override {
			if (!base.Covers(request)) {
				http::Attempt refused;
				refused.failure = http::Failure::SINK; // the caller's fault: not repeated
				refused.error = OTHER_ADDRESS;
				return refused;
			}
			return inner->Send(request, extra, canceller);
		}

	private:
		const std::unique_ptr<http::Connection> inner;
		const SiteBase base;
	};

	const std::shared_ptr<http::Transport> inner;
	const SiteBase base;
};

//! A site's own address needs no fence: the exchange compares it.
std::shared_ptr<http::Transport> Fence(std::shared_ptr<http::Transport> transport, const SiteBase &base) {
	return base.prefix.empty() ? transport : std::make_shared<FencedTransport>(std::move(transport), base);
}

//! What is remembered about one login, for all its Sites.
struct LoginState {
	SiteNames names;
	SiteColumns columns;
	RecentIssues recent;

	std::mutex lock; // for what follows; never held while a request is under way
	bool known = false;
	Myself me;
	http::TimePoint me_at;
};

//! The logins of one DuckDB instance.
class Logins : public ObjectCacheEntry {
public:
	static string ObjectType() {
		return "jira_logins";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx(); // never evicted
	}

	static std::shared_ptr<LoginState> Of(ClientContext &context, const string &identity) {
		auto logins = ObjectCache::GetObjectCache(context).GetOrCreate<Logins>(ObjectType());
		std::lock_guard<std::mutex> guard(logins->lock);
		auto &state = logins->states[identity];
		if (!state) {
			state = std::make_shared<LoginState>();
		}
		return state;
	}

private:
	std::mutex lock;
	std::map<string, std::shared_ptr<LoginState>> states;
};

//! For reads: a 401 for a missing scope, or a page of a proxy, is no reason to renew a token.
void RenewWhereItHelps(http::Policy &policy) {
	policy.renew = [](const http::Attempt &attempt) {
		return ReadWantsNewToken(attempt.response);
	};
}

//! What a scan uses until its last request is over, which can be after its query and after DETACH.
struct ScanParts {
	std::shared_ptr<http::Transport> transport;
	std::shared_ptr<SiteTraffic> traffic;
	std::shared_ptr<SiteLogin> login;
};

} // namespace

string PauseMistake(const SiteTraffic &traffic, const RetryLimits &limits) {
	const auto left = traffic.PauseLeft(std::chrono::steady_clock::now());
	if (left <= limits.max_wait_seconds) {
		return string();
	}
	const auto seconds = std::to_string(left);
	return "the site asked for a pause, and " + seconds + " seconds of it are left; jira_max_retry_wait allows " +
	       std::to_string(limits.max_wait_seconds) + ". Try again later, or SET jira_max_retry_wait = " + seconds;
}

SiteWire SiteWire::Open(ClientContext &context, const Origin &origin) {
	http::RequireExternalAccess(context, CANNOT); // before a CA file is read
	return {OpenTransport(context, origin), Wire::Get().pool, Limits(context)};
}

std::shared_ptr<SiteTraffic> SiteWire::TrafficOf(const string &address) {
	return Wire::Get().TrafficOf(address);
}

struct Site::State {
	State(ClientContext &context, Credentials credentials_p)
	    : credentials(std::move(credentials_p)), login(SiteLogin::Of(context, credentials)),
	      api(CloudApi(login->Base())), remembered(Logins::Of(context, login->MemoryIdentity())) {
	}

	const Credentials credentials;
	const std::shared_ptr<SiteLogin> login;
	const std::unique_ptr<SiteApi> api;
	const std::shared_ptr<LoginState> remembered;

	//! The secret was replaced or dropped: its old login is not used any more.
	void CheckSecret(ClientContext &context) const {
		if (TokenIdentityOf(ReadSecret(context, credentials.secret_name)) != login->TokenIdentity()) {
			throw InvalidInputException(SecretChanged(credentials.secret_name).Text());
		}
	}
	LoginName Name() const {
		return {LoginKindOf(credentials.provider), credentials.secret_name, credentials.granted_scope};
	}
	string Clean(const string &text) const {
		return login->Texts()->Redact(text);
	}
	//! As the user knows it, without the gateway.
	string PathOf(const Request &request) const {
		return Clean(login->Base().Shown(request.target));
	}
};

Site::Site(std::unique_ptr<State> state_p) : state(std::move(state_p)) {
}

Site::~Site() = default;

const Credentials &Site::Login() const {
	return state->credentials;
}

const SiteBase &Site::Base() const {
	return state->login->Base();
}

const SiteApi &Site::Api() const {
	return *state->api;
}

SiteNames &Site::Names() {
	return state->remembered->names;
}

SiteColumns &Site::Columns() {
	return state->remembered->columns;
}

RecentIssues &Site::Recent() {
	return state->remembered->recent;
}

bool Site::SameLogin(const Site &other) const {
	return state->login->TokenIdentity() == other.state->login->TokenIdentity();
}

std::function<std::string(const std::string &)> Site::Redactor() const {
	const auto redactor = state->login->Texts();
	return [redactor](const std::string &text) {
		return redactor->Redact(text);
	};
}

CommitParts Site::ForCommit(ClientContext &context) const {
	http::RequireExternalAccess(context, CANNOT); // before a CA file is read
	const auto &base = Base();
	const auto limits = Limits(context);
	const auto traffic = Wire::Get().TrafficOf(base.Text());
	CheckPause(*traffic, limits);
	const auto trust = ReadTrust(context, base.origin);
	CommitParts parts {Fence(TransportFor(trust, READ_TIMEOUT), base),
	                   Fence(TransportFor(trust, WRITE_TIMEOUT), base),
	                   Wire::Get().pool,
	                   traffic,
	                   state->login->ForStatement(context),
	                   state->login->Texts(),
	                   state->login->Bodies(),
	                   limits,
	                   string()};
	std::lock_guard<std::mutex> guard(state->remembered->lock);
	if (state->remembered->known) {
		parts.account_id = state->remembered->me.account_id;
	}
	return parts;
}

Response Site::Ask(ClientContext &context, const Request &request) {
	auto outcome = Try(context, request, nullptr);
	if (!outcome.attempt.Answered()) {
		NoAnswer(request, outcome);
	}
	return std::move(outcome.attempt.response);
}

http::Outcome Site::Try(ClientContext &context, const Request &request_p,
                        const std::function<void(http::Policy &)> &adjust) {
	http::RequireExternalAccess(context, CANNOT);
	state->CheckSecret(context);
	auto request = request_p;
	if (!Base().Covers(request)) {
		throw InvalidInputException(string("jira: ") + OTHER_ADDRESS);
	}
	request.brief = true; // it does not wait for the streams of a scan
	const auto limits = Limits(context);
	const auto traffic = Wire::Get().TrafficOf(Base().Text());
	CheckPause(*traffic, limits);
	const auto transport = Fence(OpenTransport(context, request.origin), Base());
	const auto login = state->login->ForStatement(context);
	const http::QueryCanceller canceller(context);

	auto policy = RetryPolicy(limits, traffic, http::Clock::System());
	RenewWhereItHelps(policy);
	if (adjust) {
		adjust(policy);
	}
	const auto remember = policy.observe;
	const auto logger = context.logger;
	const auto redactor = state->login->Texts();
	policy.observe = [&](const Request &sent, const http::Attempt &attempt) {
		http::LogAttempt(*logger, redactor.get(), sent, attempt);
		remember(sent, attempt);
	};
	http::Outcome outcome;
	try {
		outcome = http::Exchange({*transport, Wire::Get().pool, traffic->governor, http::Clock::System()}, request,
		                         canceller.Get(), policy, login.get())
		              .Run();
	} catch (std::invalid_argument &e) {
		throw InvalidInputException(string("jira: ") + e.what());
	}
	if (outcome.attempt.failure == http::Failure::CANCELLED) {
		canceller.Check(); // knows why
		throw InterruptException();
	}
	return outcome;
}

Response Site::Send(ClientContext &context, const Request &request) {
	auto answer = Ask(context, request);
	CheckAnswer(request, answer);
	return answer;
}

void Site::CheckAnswer(const Response &answer) const {
	const auto reason = answer.Header("x-seraph-loginreason");
	if (!reason.empty() && reason != "OK") {
		throw IOException("Jira answered as if nobody had logged in. " + RefusedLoginAdvice(state->Name()));
	}
}

void Site::CheckAnswer(const Request &request, Response &answer, bool may_repeat) const {
	const auto type = answer.Header("content-type");
	if (type.empty() || type.find("json") != string::npos) { // a file that jira_request reads stays as it is
		ReplaceHalfSurrogates(answer.body);
	}
	const auto start = answer.body.find_first_not_of(" \t\r\n");
	const bool html = start != string::npos && answer.body[start] == '<';
	if (answer.status >= 200 && answer.status < 300 && !html) {
		CheckAnswer(answer);
		return;
	}
	const auto method = request.method, path = state->PathOf(request);
	if (answer.status >= 300 && answer.status < 400) {
		throw IOException(
		    "Jira " + std::to_string(answer.status) + " on " + method + " " + path +
		    ": a redirect to another address. It is not followed, so that the login goes to this site only. "
		    "Check SITE of secret " +
		    Literal(state->credentials.secret_name));
	}
	const bool scope_missing = KindOf401(answer) == Unauthorized::SCOPE;
	auto error = ParseError(answer.status, state->Clean(answer.body)); // before the text is cut
	if (error.kind != ErrorKind::NOT_JSON) {                           // else the words are ours
		for (auto &message : error.messages) {
			message = state->Clean(message); // JSON has more ways to write a character than the redactor knows
		}
		for (auto &field : error.fields) {
			field.first = state->Clean(field.first);
			field.second = state->Clean(field.second);
		}
	}
	const auto pause = AskedPause(answer, http::Clock::System().UnixSeconds());
	const auto asks = pause > 0 ? " and asks for a pause of " + std::to_string(pause) + " seconds" : string();
	const auto login = answer.Header("x-seraph-loginreason");
	string advice;
	if (error.kind == ErrorKind::AUTH || (!login.empty() && login != "OK")) {
		advice = scope_missing ? MissingScopeAdvice(state->Name()) : RefusedLoginAdvice(state->Name());
	} else if (error.kind == ErrorKind::NOT_JSON) {
		advice = "Check SITE of secret " + Literal(state->credentials.secret_name);
	} else if (error.kind == ErrorKind::FORBIDDEN) {
		advice = "The user of secret " + Literal(state->credentials.secret_name) + " may not do this";
	} else if (error.kind == ErrorKind::RATE_LIMITED && may_repeat) {
		advice = "The site limits the requests of this user" + asks + ". " + LIMITS;
	} else if (error.kind == ErrorKind::TRANSIENT && may_repeat) {
		advice = "The site is not available now" + asks + ". " + LIMITS;
	}
	auto text = FormatError(error, method, path);
	if (!advice.empty()) {
		text += (text.back() == '.' ? " " : ". ") + advice;
	}
	throw IOException(text);
}

void Site::NoAnswer(const Request &request, const http::Outcome &outcome) const {
	auto &attempt = outcome.attempt;
	auto text = "Jira did not answer " + request.method + " " + state->PathOf(request) +
	            (outcome.attempts > 1 ? " after " + std::to_string(outcome.attempts) + " attempts" : string()) + ": " +
	            state->Clean(attempt.error);
	if (attempt.failure == http::Failure::TLS) {
		text += ". If the site or a proxy uses a certificate authority of your own, name its file in jira_ca_cert_file";
	} else if (attempt.failure != http::Failure::TOO_LARGE) {
		text += ". Check SITE of secret " + Literal(state->credentials.secret_name) +
		        " and the way to it; jira_max_retries is how often a request is repeated";
	}
	throw IOException(text);
}

Myself Site::ReadMyself(Response &answer) {
	const auto request = Api().Myself();
	CheckAnswer(request, answer);
	const auto doc = ReadJson(answer.body);
	const auto root = JsonRoot(doc);
	Myself me;
	me.account_id = JsonText(root, "accountId");
	me.name = JsonText(root, "displayName");
	me.time_zone = JsonText(root, "timeZone");
	me.locale = JsonText(root, "locale");
	if (me.account_id.empty()) {
		throw IOException("Jira answered GET " + state->PathOf(request) +
		                  " without an accountId. Check SITE of secret " + Literal(state->credentials.secret_name) +
		                  ", and that no proxy changes the answers");
	}
	auto &login = *state->remembered;
	std::lock_guard<std::mutex> guard(login.lock);
	login.known = true;
	login.me = me;
	login.me_at = std::chrono::steady_clock::now();
	return me;
}

Myself Site::Me(ClientContext &context, bool fresh) {
	if (!fresh) {
		const auto ttl = Number(context, "jira_metadata_ttl");
		auto &login = *state->remembered;
		std::lock_guard<std::mutex> guard(login.lock);
		const auto age = std::chrono::steady_clock::now() - login.me_at;
		if (login.known && std::chrono::duration_cast<std::chrono::seconds>(age).count() < ttl) {
			return login.me;
		}
	}
	auto answer = Ask(context, Api().Myself());
	return ReadMyself(answer);
}

bool Site::Proven(const Response &answer) const {
	const auto user = answer.Header("x-aaccountid");
	auto &login = *state->remembered;
	std::lock_guard<std::mutex> guard(login.lock);
	return login.known && user == login.me.account_id;
}

void Site::ProveLogin(ClientContext &context, const std::string &answered_as) {
	const auto me = Me(context, true);
	if (!answered_as.empty() && answered_as != me.account_id) {
		throw IOException("Jira answered as another user than the one of secret " +
		                  Literal(state->credentials.secret_name) +
		                  ". Run the statement again, and check that no proxy keeps answers for others");
	}
}

PagedScanOptions Site::ScanOptions(ClientContext &context) {
	http::RequireExternalAccess(context, CANNOT); // before a CA file is read
	state->CheckSecret(context);
	const auto limits = Limits(context);
	auto parts = std::make_shared<ScanParts>();
	parts->traffic = Wire::Get().TrafficOf(Base().Text());
	CheckPause(*parts->traffic, limits);
	parts->transport = Fence(OpenTransport(context, Base().origin), Base());
	parts->login = state->login;

	PagedScanOptions options {1,
	                          static_cast<size_t>(Number(context, "jira_max_streams")),
	                          nullptr,
	                          {*parts->transport, Wire::Get().pool, parts->traffic->governor, http::Clock::System()}};
	options.policy = RetryPolicy(limits, parts->traffic, http::Clock::System());
	RenewWhereItHelps(options.policy);
	options.login = parts->login->ForStatement(context);
	options.redactor = parts->login->Texts();
	options.owner = parts;
	return options;
}

shared_ptr<Site> SiteOf(ClientContext &context, const string &secret_name) {
	return make_shared_ptr<Site>(
	    std::unique_ptr<Site::State>(new Site::State(context, ReadSecret(context, secret_name))));
}

shared_ptr<Site> PresentSite(ClientContext &context, const Site &attached) {
	auto &then = attached.Login();
	auto now = ReadSecret(context, then.secret_name);
	const auto refuse = [&] {
		throw InvalidInputException(
		    "jira: secret " + Literal(then.secret_name) +
		    " is for another site, user or provider than when it was attached. DETACH and ATTACH again");
	};
	if (now.origin != then.origin || now.provider != then.provider || now.email != then.email) {
		refuse();
	}
	if (LoginKindOf(now.provider) == LoginKind::BROWSER) {
		if (now.login_id.empty()) { // a new secret has no user yet, so it is not another one
			throw IOException(NoLoginYet(then.secret_name));
		}
		if (now.account_id != then.account_id) {
			refuse();
		}
	}
	// only now: SiteLogin may ask the site of the secret for its cloud id
	return make_shared_ptr<Site>(std::unique_ptr<Site::State>(new Site::State(context, std::move(now))));
}

} // namespace jira
} // namespace duckdb
