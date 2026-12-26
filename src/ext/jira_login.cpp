// jira_login(secret): the user signs in in a browser, and the secret keeps the login (docs/design/login.md, 1).
#include "jira_register.hpp"

#include "jira_error.hpp"
#include "jira_internal.hpp"
#include "jira_json.hpp"
#include "jira_login_text.hpp"
#include "jira_renewal_lock.hpp"
#include "jira_site.hpp"
#include "jira_site_api.hpp"
#include "jira_site_login.hpp"
#include "jira_stored_login.hpp"

#include "datazoo/http_duckdb/query.hpp"
#include "datazoo/oauth2/grants.hpp"
#include "datazoo/oauth2/loopback.hpp"
#include "datazoo/oauth2/oauth2_browser.hpp"
#include "duckdb/common/printer.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/transaction/transaction_context.hpp"
#include "duckdb_compat.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <stdexcept>
#include <system_error>

#ifndef _WIN32
#include <cerrno>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace duckdb {
namespace jira {

namespace http = datazoo::http;
namespace oauth2 = datazoo::oauth2;

namespace {

constexpr const char *LOGIN = "jira_login";
constexpr const char *OFFLINE_ACCESS = "offline_access"; //!< without it Atlassian gives no refresh token
constexpr int64_t LONGEST_WAIT = 366 * 24 * 3600;        //!< seconds; more would not fit into the clock

[[noreturn]] void Fail(const string &text) {
	throw IOException(string(LOGIN) + ": " + text);
}

//! Words of somebody else, in the middle of a text of ours.
string Trimmed(string words) {
	while (!words.empty() && (words.back() == '.' || words.back() == ' ' || words.back() == '\n')) {
		words.pop_back();
	}
	return words;
}

//! "access_denied: <words>"
string Reason(const oauth2::OAuthError &error) {
	const auto words = Trimmed(error.description);
	return words.empty() ? error.code : error.code + ": " + words;
}

struct LoginBind : public TableFunctionData {
	string secret;
	bool open_browser = true;
	bool has_address = false;
	string address; //!< redirect_url: where the browser of another computer ended
};

struct LoginState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> Bind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                              duckdb_compat::BindNames &names) {
	if (input.inputs[0].IsNull()) {
		throw BinderException("jira_login needs the name of a secret");
	}
	auto bind = make_uniq<LoginBind>();
	bind->secret = input.inputs[0].ToString();
	for (auto &parameter : input.named_parameters) {
		if (parameter.second.IsNull()) {
			continue;
		}
		const auto name = StringUtil::Lower(duckdb_compat::Str(parameter.first));
		if (name == "open_browser") {
			bind->open_browser = BooleanValue::Get(parameter.second);
		} else if (name == "redirect_url") {
			bind->has_address = true;
			bind->address = parameter.second.ToString();
		}
	}
	types = vector<LogicalType>(7, LogicalType::VARCHAR);
	duckdb_compat::AssignBindNames(names,
	                               {"secret", "site", "user_id", "user_name", "granted_scope", "stored_in", "url"});
	return std::move(bind);
}

unique_ptr<GlobalTableFunctionState> Init(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<LoginState>();
}

Value Setting(ClientContext &context, const char *name) {
	Value value;
	duckdb_compat::TryGetContextSetting(context, name, value);
	return value;
}

int64_t TimeoutSeconds(ClientContext &context) {
	return MinValue(Setting(context, "jira_login_timeout").GetValue<int64_t>(), LONGEST_WAIT);
}

//! What jira_login(secret, open_browser := false) leaves for the call that brings the address.
struct Waiting {
	oauth2::PendingLogin pending;
	StoredLogin::Content before; //!< the secret as it was when the login began
	std::chrono::steady_clock::time_point since;
};

//! The logins of this DuckDB instance that wait for an address, one per secret.
class WaitingLogins : public ObjectCacheEntry {
public:
	static string ObjectType() {
		return "jira_waiting_logins";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx(); // never evicted
	}

	static shared_ptr<WaitingLogins> Of(ClientContext &context) {
		return ObjectCache::GetObjectCache(context).GetOrCreate<WaitingLogins>(ObjectType());
	}

	//! A login that was waiting for this secret is forgotten.
	void Put(const string &secret, Waiting waiting) {
		std::lock_guard<std::mutex> guard(lock);
		by_secret[StringUtil::Lower(secret)] = std::move(waiting);
	}

	//! Once, whatever becomes of it. False: none.
	bool Take(const string &secret, Waiting &waiting) {
		std::lock_guard<std::mutex> guard(lock);
		const auto found = by_secret.find(StringUtil::Lower(secret));
		if (found == by_secret.end()) {
			return false;
		}
		waiting = std::move(found->second);
		by_secret.erase(found);
		return true;
	}

private:
	std::mutex lock;
	std::map<string, Waiting> by_secret;
};

//! What the secret asks for, and offline_access.
string AskedScope(const string &wanted) {
	const auto words = StringUtil::Split(wanted, ' ');
	const bool there = std::find(words.begin(), words.end(), OFFLINE_ACCESS) != words.end();
	return there ? wanted : wanted + " " + OFFLINE_ACCESS;
}

#ifndef _WIN32
[[noreturn]] void CannotRun(const string &command, int error) {
	Fail("cannot run jira_login_browser_command '" + command +
	     "': " + std::error_code(error, std::generic_category()).message());
}

//! Both ends are closed by exec.
int PipeClosedByExec(int (&ends)[2]) {
#ifdef __linux__
	return pipe2(ends, O_CLOEXEC);
#else
	if (pipe(ends) != 0) {
		return -1;
	}
	fcntl(ends[0], F_SETFD, FD_CLOEXEC);
	fcntl(ends[1], F_SETFD, FD_CLOEXEC);
	return 0;
#endif
}
#endif

//! The program of jira_login_browser_command, with the address as its only argument and never through a shell.
void Start(const string &command, const string &url) {
#ifndef _WIN32
	char *arguments[] = {const_cast<char *>(command.c_str()), const_cast<char *>(url.c_str()), nullptr};
	// What arrives here is why the program did not start; nothing arrives once it runs.
	int report[2];
	if (PipeClosedByExec(report) != 0) {
		CannotRun(command, errno);
	}
	// Twice fork, so that nobody has to wait for the browser. Not posix_spawn: macOS's spawn.h does not compile under
	// DuckDB's flags. The children only call fork, execv, write and _exit, which is safe in a process with threads.
	const pid_t child = fork();
	if (child == 0) {
		const pid_t program = fork();
		if (program == 0) {
			execv(arguments[0], arguments);
		}
		if (program <= 0) { // the second fork or execv failed
			const int why = errno;
			const auto written = write(report[1], &why, sizeof(why));
			_exit(written < 0 ? 126 : 127);
		}
		_exit(0);
	}
	const int fork_error = errno;
	close(report[1]);
	int why = 0;
	ssize_t arrived = 0;
	if (child > 0) {
		while ((arrived = read(report[0], &why, sizeof(why))) < 0 && errno == EINTR) {
		}
	}
	close(report[0]);
	if (child < 0) {
		CannotRun(command, fork_error);
	}
	int status = 0;
	while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
	}
	if (arrived == static_cast<ssize_t>(sizeof(why))) {
		CannotRun(command, why);
	}
#else
	Fail("jira_login_browser_command is not supported on Windows");
#endif
}

//! True: the address was printed. `secret` as SQL writes it.
bool OpenBrowser(ClientContext &context, const string &url, const string &secret) {
	const auto setting = Setting(context, "jira_login_browser_command");
	const auto command = setting.IsNull() ? string() : setting.ToString();
	// whoever named a program of their own gets the address too, if somebody can read it
	const bool print = command.empty() || Printer::IsTerminal(OutputStream::STREAM_STDERR);
	if (print) {
		Printer::Print("jira_login: if no browser opens, open this address in a browser on this computer and sign in. "
		               "Is your browser on another computer? Press Ctrl-C, then use jira_login(" +
		               secret + ", open_browser := false):\n  " + url);
	}
	if (!command.empty()) {
		Start(command, url);
	} else if (erpl_web::OAuth2Browser::CanOpenBrowser()) {
		try {
			erpl_web::OAuth2Browser::OpenUrl(url);
		} catch (std::exception &) { // the address is printed
		}
	}
	return print;
}

//! L10: the redirect says why there is no code.
[[noreturn]] void RefusedByTheUser(const oauth2::LoginError &e) {
	string next;
	if (e.error.code == "access_denied") {
		next = ". Run it again and accept";
	} else if (e.error.code == "invalid_scope") {
		next = ". Add the scopes of OAUTH_SCOPE to your app under Permissions";
	}
	Fail("Atlassian refused the login (" + (e.error.Known() ? Reason(e.error) : string("an OAuth error")) + ")" + next);
}

//! Listens on the callback URL, opens the browser and waits for the redirect of this login.
string CodeFromBrowser(ClientContext &context, const Credentials &login, const oauth2::PendingLogin &pending,
                       oauth2::LoopbackListener &listener) {
	const bool printed = OpenBrowser(context, pending.url, Literal(login.secret_name));

	const auto seconds = TimeoutSeconds(context);
	const http::QueryCanceller query(context);
	auto canceller = query.Get();
	canceller.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
	try {
		return listener.Wait(pending, "Atlassian", canceller);
	} catch (oauth2::LoginError &e) {
		if (e.problem == oauth2::LoginProblem::CANCELLED) {
			query.Check(); // knows why
			throw InterruptException();
		}
		if (e.problem == oauth2::LoginProblem::DEADLINE) {
			const auto by_hand = "jira_login(" + Literal(login.secret_name) + ", open_browser := false)";
			Fail("no answer from the browser at " + login.redirect_uri + " within " + std::to_string(seconds) +
			     " seconds. " +
			     (printed ? "Open the address printed above in a browser on this computer, or use " + by_hand
			              : "Use " + by_hand + ", which shows the address to open") +
			     ". If Atlassian showed an error page, compare the callback URL and the client id of your app with "
			     "REDIRECT_URI and CLIENT_ID");
		}
		RefusedByTheUser(e);
	}
}

//! The second step without a browser here: the code in the address that the user has copied.
string CodeFromPasted(const string &address, const oauth2::PendingLogin &pending, const string &secret) {
	try {
		return oauth2::CodeFromAddress(pending, "Atlassian", address);
	} catch (std::invalid_argument &) {
		Fail("this address does not belong to the login that was started. Start again with jira_login(" +
		     Literal(secret) + ", open_browser := false)");
	} catch (oauth2::LoginError &e) {
		RefusedByTheUser(e);
	}
}

oauth2::TokenAnswer Exchange(ClientContext &context, LoginHttp &atlassian, const oauth2::Provider &provider,
                             const oauth2::Client &client, const oauth2::PendingLogin &pending, const string &code,
                             const string &secret) {
	atlassian.Redactor()->Add(code);
	const http::QueryCanceller query(context);
	try {
		return oauth2::ExchangeCode(atlassian.Token(), provider, client, pending, code, query.Get());
	} catch (oauth2::LoginError &e) {
		switch (e.problem) {
		case oauth2::LoginProblem::CANCELLED:
			query.Check();
			throw InterruptException();
		case oauth2::LoginProblem::LOST:
			Fail("the answer to the login was lost. Run it again");
		case oauth2::LoginProblem::REFUSED:
		case oauth2::LoginProblem::NEEDS_LOGIN:
			Fail("Atlassian refused the login (" +
			     (e.error.Known() ? Reason(e.error) : "HTTP " + std::to_string(e.status)) +
			     "). Check CLIENT_ID, CLIENT_SECRET and REDIRECT_URI of secret " + Literal(secret));
		default: // the code surely did not arrive
			Fail(atlassian.Redactor()->Redact(e.what()));
		}
	}
}

//! One read with the new access token. False: no usable answer, and `why`.
bool Read(ClientContext &context, LoginHttp &atlassian, const Request &request, const string &token, Response &answer,
          string &why) {
	const http::QueryCanceller query(context);
	try {
		answer = atlassian.Get(request, token, query.Get());
		return true;
	} catch (InterruptException &) {
		query.Check();
		throw;
	} catch (IOException &e) {
		why = ErrorData(e).RawMessage();
		return false;
	}
}

//! The sites that this login is for.
vector<GrantedSite> SitesOf(ClientContext &context, LoginHttp &atlassian, const string &token) {
	const auto request = GrantedSitesRequest(atlassian.Hosts());
	Response answer;
	string why;
	if (Read(context, atlassian, request, token, answer, why)) {
		why = "HTTP " + std::to_string(answer.status) + " on " + request.method + " " + request.target;
		if (answer.status == 200) {
			try {
				const auto sites = ParseGrantedSites(answer.body);
				return vector<GrantedSite>(sites.begin(), sites.end());
			} catch (std::invalid_argument &) {
				why = "the answer is no list of sites";
			}
		}
	}
	Fail("cannot read which sites the login is for: " + Trimmed(why) + ". Nothing was stored; run it again");
}

//! The entry of the secret's site. L12 if there is none.
GrantedSite SiteOfSecret(const vector<GrantedSite> &sites, const Credentials &login) {
	const std::vector<GrantedSite> all(sites.begin(), sites.end());
	if (const auto found = FindSite(all, login.origin)) {
		return *found;
	}
	vector<string> hosts;
	for (auto &site : sites) {
		try {
			hosts.push_back(HostOf(http::ParseUrl(site.url).origin)); // only what is an address is shown
		} catch (std::invalid_argument &) {
		}
	}
	const auto wanted = HostOf(login.origin);
	Fail("this login is not for " + wanted + ", but for " +
	     (hosts.empty() ? string("no Jira site") : StringUtil::Join(hosts, ", ")) + ". Run it again and choose " +
	     wanted + " on Atlassian's page");
}

struct User {
	string account_id, name;
};

//! /myself through the gateway: who signed in, and that the login can read it.
User UserOf(ClientContext &context, LoginHttp &atlassian, const GrantedSite &site, const string &token,
            const LoginName &name) {
	SiteBase base;
	try {
		base = GatewayOf(atlassian.Hosts(), site.cloud_id);
	} catch (std::invalid_argument &) {
		Fail("Atlassian's list of sites has a broken entry for this site. Nothing was stored");
	}
	const auto request = CloudApi(base)->Myself();
	const string refused = "the login cannot read its own user, so it was not stored: ";
	Response answer;
	string why;
	if (!Read(context, atlassian, request, token, answer, why)) {
		Fail(refused + why);
	}
	const auto redactor = atlassian.Redactor();
	const auto path = base.Shown(request.target);
	if (answer.status != 200) {
		auto error = ParseError(answer.status, redactor->Redact(answer.body));
		for (auto &message : error.messages) {
			message = redactor->Redact(message); // JSON has more ways to write a character
		}
		auto text = FormatError(error, request.method, path);
		if (KindOf401(answer) == Unauthorized::SCOPE) {
			text = Trimmed(text) + ". " + MissingScopeAdvice(name);
		}
		Fail(refused + text);
	}
	const auto doc = ReadJson(answer.body);
	const auto root = JsonRoot(doc);
	User user {JsonText(root, "accountId"), JsonText(root, "displayName")};
	if (user.account_id.empty()) {
		Fail(refused + "the answer to " + request.method + " " + path + " has no accountId");
	}
	return user;
}

//! The secret as a new transaction sees it: this statement goes on seeing the copy it had before TakeOver. `copy`
//! describes the secret that was read, as Look describes the stored one.
Credentials ReadSecretAnew(ClientContext &context, const string &secret, StoredLogin::Content &copy) {
	Connection fresh(*context.db);
	// ReadSecret asks the session whether a test site is allowed
	Value allowed;
	if (duckdb_compat::TryGetContextSetting(context, "jira_allow_insecure_loopback", allowed) && !allowed.IsNull()) {
		fresh.Query("SET SESSION jira_allow_insecure_loopback = " + allowed.ToSQLString());
	}
	Credentials login;
	fresh.context->RunFunctionInTransaction([&] {
		login = ReadSecret(*fresh.context, secret);
		auto transaction = CatalogTransaction::GetSystemCatalogTransaction(*fresh.context);
		const auto entry = SecretManager::Get(*fresh.context).GetSecretByName(transaction, secret);
		copy = StoredLogin::ContentOf(*entry->secret);
	});
	return login;
}

//! L15, before the browser: nobody should consent for nothing.
[[noreturn]] void CannotBeWritten(const string &secret, const string &why) {
	Fail("secret " + Literal(secret) + " cannot be written: " + Trimmed(why) +
	     ". Correct it first: a login that is not stored would be lost");
}

//! For a write into the secret: another process that renews could cover it with the old login, or we its new token.
//! Whoever is stopped or waits too long writes all the same, as a login that worked must not be lost.
RenewalLock WhileNobodyRenews(ClientContext &context, StoredLogin &stored) {
	return RenewalLock(stored.File(), std::chrono::steady_clock::now() + RENEWAL_LOCK_WAIT, [&] {
		try {
			return http::QueryCanceller(context).Stopped();
		} catch (...) { // its reason is no reason to lose a login that worked
			return true;
		}
	});
}

//! The one row of the answer.
void Report(DataChunk &output, const vector<Value> &row) {
	for (idx_t i = 0; i < row.size(); i++) {
		output.data[i].SetValue(0, row[i]);
	}
	duckdb_compat::SetChildCardinality(output, 1);
}

void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<LoginState>();
	if (state.done) {
		duckdb_compat::SetChildCardinality(output, 0);
		return;
	}
	state.done = true;
	const auto &bind = input.bind_data->Cast<LoginBind>();
	const auto &secret = bind.secret;
	const auto external = Setting(context, "enable_external_access");
	if (!external.IsNull() && !BooleanValue::Get(external)) {
		throw PermissionException("jira_login: enable_external_access is false in this session: no browser is started "
		                          "and nothing is sent");
	}
	if (!context.transaction.IsAutoCommit()) {
		throw BinderException("jira_login cannot run inside a transaction: COMMIT or ROLLBACK first");
	}
	// Another process can have changed a persistent secret since this one read it, and DuckDB reads a file only once:
	// first the file is taken into the copy. The first read is for the errors about the name.
	const auto stored = StoredLogin::Of(context, ReadSecret(context, secret).secret_name);
	try {
		const auto lock = WhileNobodyRenews(context, *stored);
		stored->TakeOver();
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &error) {
		CannotBeWritten(secret, ErrorData(error).RawMessage());
	}
	// Look comes first: whatever changes the secret after it makes SignIn refuse.
	StoredLogin::Content before;
	try {
		before = stored->Look();
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &error) {
		CannotBeWritten(secret, ErrorData(error).RawMessage());
	}
	StoredLogin::Content used;
	const auto login = ReadSecretAnew(context, secret, used);
	if (LoginKindOf(login.provider) != LoginKind::BROWSER) {
		throw InvalidInputException("jira_login: secret " + Literal(secret) + " uses PROVIDER " + login.provider +
		                            "; only PROVIDER oauth_authorization_code signs in with a browser");
	}
	try {
		stored->CheckWritable();
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &error) {
		CannotBeWritten(secret, ErrorData(error).RawMessage());
	}
	if (!before.there) {
		CannotBeWritten(secret, "its file is gone, another process has dropped it");
	}
	// DuckDB's copy, which this login would use, and the file can differ: the secret was replaced between the two reads
	if (used.options != before.options || used.login.login_id != before.login.login_id) {
		Fail("secret " + Literal(secret) + " was changed during the login. Run it again");
	}

	const auto atlassian = LoginHttp::Open(context, login);
	const auto provider = AtlassianProvider(atlassian->Hosts());
	oauth2::Client client;
	client.id = login.client_id;
	client.secret = login.client_secret;
	client.scope = AskedScope(login.oauth_scope);

	oauth2::PendingLogin pending;
	string code;
	if (bind.has_address) {
		Waiting waiting;
		if (!WaitingLogins::Of(context)->Take(secret, waiting) ||
		    std::chrono::steady_clock::now() - waiting.since > std::chrono::seconds(TimeoutSeconds(context))) {
			Fail("no login of secret " + Literal(secret) + " is waiting for an address. Start with jira_login(" +
			     Literal(secret) + ", open_browser := false)");
		}
		// before the new secret's client secret meets the old one's code
		if (before.options != waiting.before.options || before.login.login_id != waiting.before.login.login_id) {
			Fail("secret " + Literal(secret) + " was changed during the login. Run it again");
		}
		before = waiting.before;
		pending = waiting.pending;
		code = CodeFromPasted(bind.address, pending, secret);
	} else if (!bind.open_browser) {
		pending = oauth2::StartLogin(provider, client, login.redirect_uri);
		WaitingLogins::Of(context)->Put(secret, {pending, before, std::chrono::steady_clock::now()});
		if (Printer::IsTerminal(OutputStream::STREAM_STDERR)) { // in one piece: the CLI cuts a long value of a table
			Printer::Print("jira_login: open this address in a browser and sign in, then give the address that the "
			               "browser ends on to jira_login(" +
			               Literal(secret) + ", redirect_url := '...'):\n  " + pending.url);
		}
		const Value none(LogicalType::VARCHAR);
		Report(output, {Value(secret), Value(login.origin.Base()), none, none, none, none, Value(pending.url)});
		return;
	} else {
		// the port is ours before anybody is sent to it, and free again after this block, however it ends
		unique_ptr<oauth2::LoopbackListener> listener;
		try {
			listener = make_uniq<oauth2::LoopbackListener>(login.redirect_uri);
		} catch (std::invalid_argument &) {
			Fail("REDIRECT_URI of secret " + Literal(secret) + " is no http:// address on this computer with a port");
		} catch (std::runtime_error &error) {
			const string why = error.what();
			const bool taken = why.find("the port is in use") != string::npos;
			Fail(why + (taken ? ". End the program that uses it, or give your app another callback URL and set it as "
			                    "REDIRECT_URI"
			                  : ""));
		}
		pending = oauth2::StartLogin(provider, client, listener->RedirectUri());
		code = CodeFromBrowser(context, login, pending, *listener);
	}

	const auto tokens = Exchange(context, *atlassian, provider, client, pending, code, secret);
	if (tokens.refresh_token.empty()) {
		Fail("Atlassian gave no refresh token, so the login would end within the hour. Nothing was stored");
	}
	const auto site = SiteOfSecret(SitesOf(context, *atlassian, tokens.access_token), login);
	LoginRecord record;
	record.granted_scope = StringUtil::Join(vector<string>(site.scopes.begin(), site.scopes.end()), " ");
	LoginName name;
	name.kind = LoginKind::BROWSER;
	name.secret = secret;
	name.granted_scope = record.granted_scope;
	const auto user = UserOf(context, *atlassian, site, tokens.access_token, name);

	record.login_id = UUID::ToString(UUID::GenerateRandomUUID());
	record.account_id = user.account_id;
	record.cloud_id = site.cloud_id;
	record.tokens.refresh_token = tokens.refresh_token;
	record.tokens.access_token = tokens.access_token;
	record.tokens.expires_at = http::Clock::System().UnixSeconds() + tokens.expires_in;
	{
		const auto lock = WhileNobodyRenews(context, *stored);
		stored->SignIn(before, record);
	}

	Report(output, {Value(secret), Value(login.origin.Base()), Value(user.account_id), Value(user.name),
	                Value(record.granted_scope), Value(stored->Storage()), Value(LogicalType::VARCHAR)});
}

} // namespace

void RegisterLogin(ExtensionLoader &loader) {
	TableFunction function(LOGIN, {LogicalType::VARCHAR}, Scan, Bind, Init);
	duckdb_compat::NameParameters(function, {"secret"});
	duckdb_compat::AddNamedParameter(function, "open_browser", LogicalType::BOOLEAN);
	duckdb_compat::AddNamedParameter(function, "redirect_url", LogicalType::VARCHAR);
	CreateTableFunctionInfo info(function);
	FunctionDescription description;
	description.parameter_names = {"secret"};
	description.description =
	    "jira_login(secret, open_browser := true, redirect_url := NULL): signs in for a secret of PROVIDER "
	    "oauth_authorization_code in a browser and keeps the login in the secret. Without a browser on this computer, "
	    "open_browser := false returns the address to open, and redirect_url := <where the browser ended> finishes.";
	description.examples = {"CALL jira_login('j')"};
	description.categories = {"jira"};
	info.descriptions.push_back(std::move(description));
	loader.RegisterFunction(std::move(info));
}

} // namespace jira
} // namespace duckdb
