// The login of a Site: whose it is, where its requests go, and the header they get (docs/design/login.md, 3 to 5).
#include "jira_site_login.hpp"

#include "jira_internal.hpp"
#include "jira_login_text.hpp"
#include "jira_renewal_lock.hpp"
#include "jira_site_write.hpp"
#include "jira_stored_login.hpp"

#include "datazoo/http_duckdb/query.hpp"
#include "datazoo/oauth2/provider.hpp"
#include "duckdb/storage/object_cache.hpp"

#include <algorithm>
#include <map>
#include <mutex>

namespace duckdb {
namespace jira {

namespace http = datazoo::http;
namespace oauth2 = datazoo::oauth2;

namespace {

constexpr std::chrono::seconds TOKEN_TIMEOUT {30}; // for all that one fetch of a token waits for
//! A renewal that is out gets it to bring its token home, whatever ends the statement: the old one may be used up.
constexpr std::chrono::seconds TIME_TO_COME_HOME {10};
constexpr int64_t MIN_LEFT = 60; // seconds that a stored access token must still be good for
constexpr int MOST_ROUNDS = 3;   // of one renewal, if other processes change the secret meanwhile
constexpr const char *GATEWAY = "/ex/jira/";

//! A login that stays as it is: an API token.
class FixedLogin : public http::Authenticator {
public:
	FixedLogin(Origin origin_p, string value_p, string identity_p)
	    : origin(std::move(origin_p)), value(std::move(value_p)), identity(std::move(identity_p)) {
	}
	const Origin &For() const override {
		return origin;
	}
	std::string Authorization(const std::string &, const http::Canceller &) override {
		return value; // there is no better one
	}
	std::string Identity() const override {
		return identity;
	}

private:
	const Origin origin;
	const string value, identity;
};

class AtlassianHttp : public LoginHttp {
public:
	AtlassianHttp(ClientContext &context, const Credentials &login)
	    : site(login.origin), hosts(HostsOf(site)), wire(SiteWire::Open(context, site)), logger(context.logger),
	      redactor(std::make_shared<http::Redactor>()), identity(TokenIdentityOf(login)),
	      token_traffic(SiteWire::TrafficOf(hosts.login.Base() + "/oauth/token " + login.client_id)) {
		redactor->Add(login.client_secret);
		redactor->Add(login.token);
	}

	const AtlassianHosts &Hosts() const override {
		return hosts;
	}

	datazoo::oauth2::TokenAccess Token() override {
		datazoo::oauth2::TokenAccess access {
		    {*wire.transport, wire.pool, token_traffic->governor, http::Clock::System()}};
		access.redactor = redactor.get();
		access.timeout = TOKEN_TIMEOUT;
		access.policy = PolicyFor(token_traffic);
		access.identity = identity;
		return access;
	}

	Response Get(const Request &request_p, const string &bearer, const http::Canceller &canceller) override {
		auto request = request_p;
		const bool known = request.origin == hosts.api ||
		                   (bearer.empty() && (request.origin == site || request.origin == hosts.login));
		if (!known || !SiteBase(request.origin).Covers(request)) {
			throw InvalidInputException(OTHER_ADDRESS);
		}
		const auto base = BaseOf(request);
		const auto traffic = SiteWire::TrafficOf(base.Text());
		const auto mistake = PauseMistake(*traffic, wire.limits);
		if (!mistake.empty()) {
			throw IOException(mistake);
		}
		request.brief = true;
		redactor->Add(bearer);
		// its identity: a connection that is kept belongs to one token
		FixedLogin login(request.origin, "Bearer " + bearer,
		                 datazoo::oauth2::LoginIdentity({"bearer", base.Text(), "", "", bearer, ""}));
		http::Outcome outcome;
		try {
			outcome = http::Exchange({*wire.transport, wire.pool, traffic->governor, http::Clock::System()}, request,
			                         canceller, PolicyFor(traffic), bearer.empty() ? nullptr : &login)
			              .Run();
		} catch (std::invalid_argument &e) {
			throw InvalidInputException(string(e.what()));
		}
		auto &attempt = outcome.attempt;
		if (attempt.Answered()) {
			return std::move(attempt.response);
		}
		if (attempt.failure == http::Failure::CANCELLED) {
			throw InterruptException();
		}
		auto why = "no answer to " + request.method + " " + base.Shown(request.target) +
		           (outcome.attempts > 1 ? " after " + std::to_string(outcome.attempts) + " attempts" : string()) +
		           ": " + attempt.error;
		if (attempt.failure == http::Failure::TLS) {
			why += ". If the site or a proxy uses a certificate authority of your own, name its file in "
			       "jira_ca_cert_file";
		}
		throw IOException(redactor->Redact(why));
	}

	std::shared_ptr<http::Redactor> Redactor() const override {
		return redactor;
	}

private:
	//! Whose pauses and permits count: behind the gateway those of the site.
	SiteBase BaseOf(const Request &request) const {
		const string gateway = GATEWAY;
		if (request.origin != hosts.api || request.target.compare(0, gateway.size(), gateway) != 0) {
			return SiteBase(request.origin);
		}
		const auto end = request.target.find('/', gateway.size());
		return end == string::npos ? SiteBase(request.origin) : SiteBase(request.origin, request.target.substr(0, end));
	}

	http::Policy PolicyFor(const std::shared_ptr<SiteTraffic> &traffic) const {
		auto policy = RetryPolicy(wire.limits, traffic, http::Clock::System());
		const auto remember = policy.observe;
		const auto log = logger;
		const auto clean = redactor;
		policy.observe = [remember, log, clean](const Request &sent, const http::Attempt &attempt) {
			http::LogAttempt(*log, clean.get(), sent, attempt);
			remember(sent, attempt);
		};
		return policy;
	}

	const Origin site;
	const AtlassianHosts hosts;
	const SiteWire wire;
	const shared_ptr<Logger> logger;
	const std::shared_ptr<http::Redactor> redactor;
	const string identity;
	const std::shared_ptr<SiteTraffic> token_traffic;
};

//! The cloud ids that the sites named, for the life of the DuckDB instance.
class CloudIds : public ObjectCacheEntry {
public:
	static string ObjectType() {
		return "jira_cloud_ids";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx(); // never evicted
	}

	//! Two statements that begin at once may both ask.
	static string Of(ClientContext &context, const Credentials &login) {
		const auto ids = ObjectCache::GetObjectCache(context).GetOrCreate<CloudIds>(ObjectType());
		const auto site = login.origin.Base();
		{
			std::lock_guard<std::mutex> guard(ids->lock);
			const auto known = ids->by_site.find(site);
			if (known != ids->by_site.end()) {
				return known->second;
			}
		}
		const auto id = Ask(context, login);
		std::lock_guard<std::mutex> guard(ids->lock);
		return ids->by_site.emplace(site, id).first->second;
	}

private:
	static string Ask(ClientContext &context, const Credentials &login) {
		const auto asking = LoginHttp::Open(context, login);
		const auto request = TenantInfoRequest(login.origin);
		const http::QueryCanceller canceller(context);
		string why;
		try {
			const auto answer = asking->Get(request, string(), canceller.Get());
			if (answer.status == 200) {
				return ParseTenantInfo(answer.body);
			}
			why = "HTTP " + std::to_string(answer.status) + " on " + request.method + " " + request.target;
		} catch (InterruptException &) {
			canceller.Check(); // knows why
			throw;
		} catch (IOException &e) {
			why = ErrorData(e).RawMessage();
		} catch (std::invalid_argument &e) {
			const string ours = "jira: ";
			why = e.what();
			why = why.compare(0, ours.size(), ours) == 0 ? why.substr(ours.size()) : why;
		}
		throw IOException(NoCloudId(login.secret_name, HostOf(login.origin), why));
	}

	std::mutex lock; // never held while a request is under way
	std::map<string, string> by_site;
};

//! With a token that the user wrote into the secret.
class StaticSiteLogin : public SiteLogin {
public:
	StaticSiteLogin(const Credentials &login, SiteBase base_p, const string &header)
	    : base(std::move(base_p)), identity(TokenIdentityOf(login)),
	      authenticator(std::make_shared<FixedLogin>(base.origin, header, identity)),
	      texts(std::make_shared<http::Redactor>()), bodies(std::make_shared<http::Redactor>()) {
		for (auto &redactor : {texts, bodies}) {
			redactor->Add(login.token);
			if (!login.email.empty()) {
				redactor->Add(login.email + ":" + login.token); // in base64: the header
			}
		}
		texts->Add(login.email);
	}

	const SiteBase &Base() const override {
		return base;
	}
	string TokenIdentity() const override {
		return identity;
	}
	string MemoryIdentity() const override {
		return identity;
	}
	std::shared_ptr<http::Authenticator> ForStatement(ClientContext &) override {
		return authenticator;
	}
	std::shared_ptr<http::Redactor> Texts() const override {
		return texts;
	}
	std::shared_ptr<http::Redactor> Bodies() const override {
		return bodies;
	}

private:
	const SiteBase base;
	const string identity;
	const std::shared_ptr<FixedLogin> authenticator;
	const std::shared_ptr<http::Redactor> texts, bodies;
};

string Words(const std::exception &error) {
	return ErrorData(error).RawMessage();
}

//! The library repeats the error of one thread to all that waited for it, and keeps only its text.
constexpr char BETWEEN_PARTS = '\x1f';

string Packed(const LoginTrouble &trouble) {
	string text;
	for (auto &part : {trouble.reason, trouble.advice, trouble.next.fix, trouble.next.when}) {
		text += StringUtil::Replace(part, string(1, BETWEEN_PARTS), " ") + BETWEEN_PARTS;
	}
	return text;
}

//! False: a text of the library itself.
bool Unpack(const string &text, LoginTrouble &trouble) {
	size_t start = 0;
	for (auto part : {&trouble.reason, &trouble.advice, &trouble.next.fix, &trouble.next.when}) {
		const auto end = text.find(BETWEEN_PARTS, start);
		if (end == string::npos) {
			return false;
		}
		*part = text.substr(start, end - start);
		start = end + 1;
	}
	return true;
}

//! What this process knows of one login, for all its SiteLogins in all DuckDB instances.
struct KnownLogin {
	explicit KnownLogin(string identity_p) : identity(std::move(identity_p)) {
	}
	const string identity;
	const std::shared_ptr<http::Redactor> redactor = std::make_shared<http::Redactor>();
	int users = 0; //!< under the lock of AllLogins

	std::mutex storing; //!< for what follows, and held while it is stored: an older one never comes after a newer one
	LoginTokens tokens; //!< the newest ones that this process has seen
	bool unstored = false; //!< they are nowhere but here
	string why;            //!< they could not be stored
};

struct AllLogins {
	std::mutex lock;
	std::map<string, std::shared_ptr<KnownLogin>> by_identity;

	static AllLogins &Get() {
		static const auto all = new AllLogins(); // never destroyed, as the Wire
		return *all;
	}
};

//! Held by each SiteLogin and by what it gave to a statement. With the last one the tokens go, unless they are nowhere
//! else.
class LoginInUse {
public:
	explicit LoginInUse(const string &identity) {
		auto &all = AllLogins::Get();
		std::lock_guard<std::mutex> guard(all.lock);
		auto &known = all.by_identity[identity];
		if (!known) {
			known = std::make_shared<KnownLogin>(identity);
		}
		known->users++;
		login = known;
	}
	~LoginInUse() {
		auto &all = AllLogins::Get();
		std::lock_guard<std::mutex> guard(all.lock);
		if (--login->users == 0 && !login->unstored) {
			TokensOfProcess().Forget(login->identity);
			all.by_identity.erase(login->identity);
		}
	}
	LoginInUse(const LoginInUse &) = delete;
	LoginInUse &operator=(const LoginInUse &) = delete;
	KnownLogin &operator*() const {
		return *login;
	}

private:
	std::shared_ptr<KnownLogin> login;
};

//! What a statement needs to fetch a token, on any thread and without its context.
struct TokenSource {
	std::shared_ptr<LoginInUse> login;
	Credentials secret;
	std::shared_ptr<StoredLogin> stored; //!< BROWSER only
	std::shared_ptr<LoginHttp> wire;
	weak_ptr<DatabaseInstance> database; //!< the logger of `wire` is of no use without it

	LoginName Name() const {
		return {LoginKindOf(secret.provider), secret.secret_name, secret.granted_scope};
	}
	oauth2::Client Client() const {
		return {secret.client_id, secret.client_secret, "", nullptr};
	}
	shared_ptr<DatabaseInstance> Database() const {
		auto db = database.lock();
		if (!db) {
			throw IOException("jira: the database is closed");
		}
		return db;
	}
	void Learn(const LoginTokens &tokens) const {
		(**login).redactor->Add(tokens.refresh_token);
		(**login).redactor->Add(tokens.access_token);
	}
	bool HasUnstored() const {
		std::lock_guard<std::mutex> guard((**login).storing);
		return (**login).unstored;
	}
	//! At the start of a statement. While another process renews it stays in memory, for the next one or a renewal.
	void StoreIfFree() const {
		if (!HasUnstored()) {
			return;
		}
		const RenewalLock lock(stored->File(), std::chrono::steady_clock::now(), [] { return true; });
		if (lock.Now() != RenewalLock::State::BUSY) {
			std::lock_guard<std::mutex> guard((**login).storing);
			StoreUnstored();
		}
	}
	//! Tries again to store what could not be stored. False: it still cannot. Under `storing`.
	bool StoreUnstored() const {
		auto &known = **login;
		if (!known.unstored) {
			return true;
		}
		const auto result = stored->Keep(secret.login_id, known.tokens, [&](const string &refresh_token) {
			return TokensOfProcess().Spent(known.identity, refresh_token);
		});
		known.unstored = result.kept == StoredLogin::Kept::FAILED;
		known.why = result.why;
		if (result.kept == StoredLogin::Kept::NEWER) {
			Learn(result.tokens);
			known.tokens = result.tokens;
		}
		return !known.unstored;
	}
};

bool IsStopped(const http::Canceller &canceller) {
	try {
		return canceller.Stopped();
	} catch (...) { // an exchange would forget what came of its request
		return true;
	}
}

//! The system's clock, which notices while it waits that the statement was stopped: while an exchange sleeps, nothing
//! of it is out.
class NoticingClock : public http::Clock {
public:
	explicit NoticingClock(const http::Canceller &outer_p) : outer(outer_p) {
	}
	http::TimePoint Now() override {
		return System().Now();
	}
	int64_t UnixSeconds() override {
		return System().UnixSeconds();
	}
	void Sleep(std::chrono::milliseconds time) override {
		System().Sleep(time);
		stopped = stopped || IsStopped(outer);
	}
	bool stopped = false;

private:
	const http::Canceller &outer;
};

//! One renewal of a login that is kept in a secret (login.md, 5, steps 1 to 5). TokenStore runs one at a time for each
//! login. Its LoginErrors are Packed, as several threads can share one.
class StoredGrant : public oauth2::Grant {
public:
	StoredGrant(const TokenSource &source_p, string refused_p, const http::Canceller &outer_p)
	    : source(source_p), known(**source_p.login), refused(std::move(refused_p)), outer(outer_p) {
	}

	//! Everything is stored before it returns, so before the next one can start; so `rotated` is never needed.
	Result Fetch(const std::string &, const http::Canceller &) override {
		const auto db = source.Database(); // until the token is stored
		const auto end = std::chrono::steady_clock::now() + TOKEN_TIMEOUT;
		// Taken before anything is written or sent, and not for a token that is good. Then all is looked at again, as
		// another process can have been faster.
		std::unique_ptr<RenewalLock> lock;
		const auto alone = [&] {
			const bool is_new = !lock;
			if (is_new) {
				const auto until = std::min(outer.deadline, std::chrono::steady_clock::now() + RENEWAL_LOCK_WAIT);
				lock.reset(new RenewalLock(source.stored->File(), until, [&] { return IsStopped(outer); }));
			}
			return !is_new;
		};
		if (source.HasUnstored()) {
			alone();
		}
		for (int round = 1;; round++) {
			LoginTokens newest;
			{
				std::lock_guard<std::mutex> guard(known.storing);
				if (!source.StoreUnstored()) {
					if (IsGood(known.tokens)) {
						return Use(known.tokens);
					}
					throw LoginStopped(NotStored(source.secret.secret_name, known.why));
				}
				newest = known.tokens;
			}
			const auto now = Look();
			const bool is_ours = now.there && now.login.login_id == source.secret.login_id;
			const bool is_older = is_ours && IsOlder(now.login.tokens, newest);
			if (now.there && (!is_ours || is_older || !IsGood(now.login.tokens)) && !alone()) {
				round--;
				continue;
			}
			if (now.there) {
				CheckLogin(now.login);
				if (is_older) { // somebody has written it back over ours
					std::lock_guard<std::mutex> guard(known.storing);
					known.unstored = true;
					if (round < MOST_ROUNDS) {
						continue;
					}
				} else if (IsGood(now.login.tokens)) {
					return Take(now.login.tokens);
				}
				try {
					source.stored->CheckWritable();
				} catch (std::exception &error) {
					throw LoginStopped(CannotStore(source.secret.secret_name, Words(error)));
				}
			} else if (IsGood(newest)) {
				return Use(newest);
			}
			LoginTokens ours;
			try {
				ours = Renew(now.there ? now.login.tokens.refresh_token : string(), newest.refresh_token, end);
			} catch (oauth2::LoginError &error) {
				if (round < MOST_ROUNDS && IsRefused(error) && now.there && HasChanged(now)) {
					continue; // another process was faster
				}
				throw;
			}
			std::lock_guard<std::mutex> guard(known.storing);
			known.tokens = ours;
			known.unstored = now.there;
			source.StoreUnstored();
			// tokens of another process that have ended already: its refresh token is the one to go on with
			if (IsGood(known.tokens) || known.tokens.refresh_token == ours.refresh_token || round >= MOST_ROUNDS) {
				return Use(known.tokens);
			}
		}
	}

private:
	static int64_t Now() {
		return http::Clock::System().UnixSeconds();
	}
	bool IsGood(const LoginTokens &tokens) const {
		return !tokens.access_token.empty() && tokens.access_token != refused && tokens.expires_at > Now() + MIN_LEFT;
	}
	//! The stored refresh token was sent from here already, and what came of it is not in the file.
	bool IsOlder(const LoginTokens &there, const LoginTokens &newest) const {
		auto &store = TokensOfProcess();
		return !newest.refresh_token.empty() && there.refresh_token != newest.refresh_token &&
		       store.Spent(known.identity, there.refresh_token) && !store.Spent(known.identity, newest.refresh_token);
	}
	static bool IsRefused(const oauth2::LoginError &error) {
		return error.problem == oauth2::LoginProblem::NEEDS_LOGIN || error.error.code == "unauthorized_client";
	}

	StoredLogin::Content Look() const {
		try {
			return source.stored->Look();
		} catch (std::exception &error) { // nobody knows what is there, so nothing is put in its place
			throw LoginStopped(CannotStore(source.secret.secret_name, Words(error)));
		}
	}
	bool HasChanged(const StoredLogin::Content &before) const {
		try {
			const auto now = source.stored->Look();
			return now.there && (now.login.login_id != before.login.login_id ||
			                     now.login.tokens.refresh_token != before.login.tokens.refresh_token);
		} catch (std::exception &) { // the refusal says more
			return false;
		}
	}

	//! Throws L22 if the secret holds another login, and takes that one over for the next statement.
	void CheckLogin(const LoginRecord &there) const {
		auto &name = source.secret.secret_name;
		if (there.login_id == source.secret.login_id) {
			return;
		}
		string why;
		try {
			source.stored->TakeOver();
		} catch (std::exception &error) {
			why = Words(error);
		}
		if (there.login_id.empty()) {
			throw LoginStopped(SecretChanged(name));
		}
		throw LoginStopped(SignedInAgain(name, why));
	}

	//! Tokens of another process.
	Result Take(const LoginTokens &tokens) const {
		source.Learn(tokens);
		std::lock_guard<std::mutex> guard(known.storing);
		known.tokens = tokens;
		return Use(tokens);
	}
	static Result Use(const LoginTokens &tokens) {
		Result result;
		result.tokens.access_token = tokens.access_token;
		result.tokens.refresh_token = tokens.refresh_token;
		result.tokens.expires_in = std::max<int64_t>(tokens.expires_at - Now(), 1); // 0 means that nobody knows
		return result;
	}

	LoginTokens Renew(const string &stored, const string &newest, http::TimePoint end) const {
		using oauth2::LoginError;
		using oauth2::LoginProblem;
		const auto start = std::chrono::steady_clock::now();
		if (IsStopped(outer)) {
			throw LoginError(LoginProblem::CANCELLED, "cancelled before the renewal");
		}
		if (start >= outer.deadline || start >= end) {
			const LoginError late(LoginProblem::DEADLINE, "no time left");
			throw LoginError(late.problem, Packed(LoginFailed(source.Name(), late, false)));
		}
		NoticingClock clock(outer);
		http::Canceller patient;
		http::TimePoint stopped_at = http::TimePoint::max();
		patient.stopped = [&] {
			const auto now = std::chrono::steady_clock::now();
			if (stopped_at == http::TimePoint::max() && IsStopped(outer)) {
				stopped_at = now;
			}
			return clock.stopped || (stopped_at <= now && now - stopped_at >= TIME_TO_COME_HOME);
		};
		patient.deadline = std::max(outer.deadline, start + TIME_TO_COME_HOME);

		const auto given = source.wire->Token();
		oauth2::TokenAccess access {{given.parts.transport, given.parts.pool, given.parts.governor, clock}};
		access.redactor = known.redactor.get();
		access.timeout = std::min(given.timeout, std::chrono::duration_cast<std::chrono::milliseconds>(end - start));
		access.identity = given.identity;
		access.policy = given.policy;
		const auto give_up = given.policy.give_up;
		access.policy.give_up = [&, give_up](const http::Attempt &attempt, int number) {
			return IsStopped(outer) || (give_up && give_up(attempt, number));
		};
		bool may_be_out = false;
		const auto observe = given.policy.observe;
		access.policy.observe = [&, observe](const Request &sent, const http::Attempt &attempt) {
			const auto status = attempt.response.status;
			may_be_out |= attempt.Answered() ? status < 300 || status >= 500 : attempt.sent != http::Sent::NO;
			observe(sent, attempt);
		};
		oauth2::RefreshGrant grant(
		    access, AtlassianProvider(source.wire->Hosts()), source.Client(), TokensOfProcess(), known.identity,
		    [&] { return stored; }, nullptr);
		try {
			const auto answer = grant.Fetch(newest, patient).tokens;
			LoginTokens tokens;
			tokens.refresh_token = answer.refresh_token;
			tokens.access_token = answer.access_token;
			tokens.expires_at = Now() + answer.expires_in;
			return tokens;
		} catch (LoginError &error) {
			if (error.problem == LoginProblem::CANCELLED || (!IsRefused(error) && IsStopped(outer))) {
				throw LoginError(LoginProblem::CANCELLED, "cancelled during the renewal"); // concerns this one only
			}
			throw LoginError(error.problem, Packed(LoginFailed(source.Name(), error, may_be_out)), error.error,
			                 error.status);
		}
	}

	const TokenSource &source;
	KnownLogin &known;
	const string refused;
	const http::Canceller &outer;
};

//! Client credentials: a new token costs nothing, and none is stored.
class JobGrant : public oauth2::Grant {
public:
	JobGrant(const TokenSource &source_p, const http::Canceller &outer_p) : source(source_p), outer(outer_p) {
	}
	Result Fetch(const std::string &refresh_token, const http::Canceller &) override {
		const auto db = source.Database(); // its logger
		auto access = source.wire->Token();
		access.redactor = (**source.login).redactor.get();
		return oauth2::ClientCredentialsGrant(access, AtlassianProvider(source.wire->Hosts()), source.Client())
		    .Fetch(refresh_token, outer);
	}

private:
	const TokenSource &source;
	const http::Canceller &outer;
};

//! The header of an OAuth provider for one statement.
class TokenHeader : public http::Authenticator {
public:
	TokenHeader(TokenSource source_p, Origin origin_p) : source(std::move(source_p)), origin(std::move(origin_p)) {
	}
	const Origin &For() const override {
		return origin;
	}
	std::string Identity() const override {
		return (**source.login).identity;
	}
	std::string Authorization(const std::string &rejected, const http::Canceller &canceller) override {
		const string scheme = "Bearer ";
		const auto refused = rejected.compare(0, scheme.size(), scheme) == 0 ? rejected.substr(scheme.size()) : "";
		auto waiting = canceller; // the thread that fetches ends first
		waiting.deadline = std::min(waiting.deadline, std::chrono::steady_clock::now() + TOKEN_TIMEOUT);
		StoredGrant stored(source, refused, canceller);
		JobGrant job(source, canceller);
		auto &grant = source.stored ? static_cast<oauth2::Grant &>(stored) : job;
		try {
			return scheme + TokensOfProcess().AccessToken(Identity(), refused, waiting, grant);
		} catch (oauth2::LoginError &error) {
			if (error.problem == oauth2::LoginProblem::CANCELLED) {
				canceller.Stopped(); // throws the reason if it is another one than Ctrl-C
				throw InterruptException();
			}
			LoginTrouble trouble;
			if (!Unpack(error.what(), trouble)) { // also a wait for another thread, whose request may be out
				trouble = LoginFailed(source.Name(), error, error.problem == oauth2::LoginProblem::DEADLINE);
			}
			throw LoginStopped(std::move(trouble));
		}
	}

private:
	const TokenSource source;
	const Origin origin;
};

//! With tokens that end: a user who signed in with a browser, or client credentials.
class TokenSiteLogin : public SiteLogin {
public:
	TokenSiteLogin(ClientContext &context, const Credentials &secret_p, SiteBase base_p)
	    : secret(secret_p), base(std::move(base_p)), login(std::make_shared<LoginInUse>(TokenIdentityOf(secret))),
	      memory(MemoryOf(secret)) {
		if (LoginKindOf(secret.provider) == LoginKind::BROWSER) {
			stored = StoredLogin::Of(context, secret.secret_name);
		}
		(**login).redactor->Add(secret.client_secret);
	}

	const SiteBase &Base() const override {
		return base;
	}
	string TokenIdentity() const override {
		return (**login).identity;
	}
	string MemoryIdentity() const override {
		return memory;
	}
	std::shared_ptr<http::Authenticator> ForStatement(ClientContext &context) override {
		TokenSource source {login, secret, stored, LoginHttp::Open(context, secret), context.db};
		if (stored) {
			source.StoreIfFree();
		}
		return std::make_shared<TokenHeader>(std::move(source), base.origin);
	}
	//! There is no e-mail address, so both are the same.
	std::shared_ptr<http::Redactor> Texts() const override {
		return (**login).redactor;
	}
	std::shared_ptr<http::Redactor> Bodies() const override {
		return (**login).redactor;
	}

private:
	//! For a user: who it is and what he may see, not which login.
	static string MemoryOf(const Credentials &secret) {
		if (LoginKindOf(secret.provider) != LoginKind::BROWSER) {
			return TokenIdentityOf(secret);
		}
		oauth2::LoginParts parts;
		parts.provider = "account of " + secret.provider;
		parts.site = secret.origin.Base();
		parts.client_id = secret.client_id;
		parts.scope = secret.granted_scope;
		parts.login = secret.account_id;
		return oauth2::LoginIdentity(parts);
	}

	const Credentials secret;
	const SiteBase base;
	const std::shared_ptr<LoginInUse> login;
	const string memory;
	std::shared_ptr<StoredLogin> stored;
};

} // namespace

string TokenIdentityOf(const Credentials &login) {
	datazoo::oauth2::LoginParts parts;
	parts.provider = login.provider;
	parts.site = login.origin.Base();
	parts.client_id = login.client_id;
	switch (LoginKindOf(login.provider)) {
	case LoginKind::API_TOKEN:
		parts.login = std::to_string(login.email.size()) + ":" + login.email + login.token;
		break;
	case LoginKind::SERVICE_ACCOUNT:
		parts.login = login.token;
		break;
	case LoginKind::CLIENT_CREDENTIALS:
		parts.login = login.client_secret;
		break;
	case LoginKind::BROWSER:
		parts.login = login.login_id;
		break;
	}
	return datazoo::oauth2::LoginIdentity(parts);
}

datazoo::oauth2::TokenStore &TokensOfProcess() {
	static const auto store = new datazoo::oauth2::TokenStore(); // never destroyed, as the Wire
	return *store;
}

std::shared_ptr<LoginHttp> LoginHttp::Open(ClientContext &context, const Credentials &login) {
	return std::make_shared<AtlassianHttp>(context, login);
}

std::shared_ptr<SiteLogin> SiteLogin::Of(ClientContext &context, const Credentials &login) {
	switch (LoginKindOf(login.provider)) {
	case LoginKind::API_TOKEN:
		return std::make_shared<StaticSiteLogin>(login, SiteBase(login.origin),
		                                         "Basic " + http::Base64Encode(login.email + ":" + login.token));
	case LoginKind::SERVICE_ACCOUNT:
		return std::make_shared<StaticSiteLogin>(login, GatewayOf(HostsOf(login.origin), CloudIds::Of(context, login)),
		                                         "Bearer " + login.token);
	case LoginKind::CLIENT_CREDENTIALS:
		return std::make_shared<TokenSiteLogin>(context, login,
		                                        GatewayOf(HostsOf(login.origin), CloudIds::Of(context, login)));
	case LoginKind::BROWSER:
		break;
	}
	if (login.login_id.empty()) {
		throw IOException(NoLoginYet(login.secret_name));
	}
	return std::make_shared<TokenSiteLogin>(context, login, GatewayOf(HostsOf(login.origin), login.cloud_id));
}

} // namespace jira
} // namespace duckdb
