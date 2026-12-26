// A DuckDB with a login of a user, as jira_login leaves it, for test_login_renewal.cpp and test_login_commit.cpp. The
// login comes from the mock without a browser. Each has a secret_directory and an address of its own.
#pragma once

#include "between.hpp"
#include "jira_catalog.hpp"
#include "jira_register.hpp"
#include "jira_site_login.hpp"
#include "jira_stored_login.hpp"
#include "site_db.hpp"

#include "core_functions_extension.hpp"
#include "datazoo/http/httplib_transport.hpp"
#include "duckdb_compat.hpp"
#include "jira_json.hpp"

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <thread>

namespace {

constexpr const char *TOKEN = "/oauth/token";
constexpr const char *ADMIN = "admin@example.com", *AGENT = "agent@example.com";

//! Something that one thread waits for and another one says.
class Moment {
public:
	void Set() {
		{
			std::lock_guard<std::mutex> guard(lock);
			set = true;
		}
		changed.notify_all();
	}
	//! False: not within a minute, so that a mistake ends the test instead of stopping it for good.
	bool Wait() {
		std::unique_lock<std::mutex> guard(lock);
		return changed.wait_for(guard, std::chrono::seconds(60), [this] { return set; });
	}

private:
	std::mutex lock;
	std::condition_variable changed;
	bool set = false;
};

struct SecretFolder {
	std::filesystem::path path;

	SecretFolder() {
		static std::atomic<int> next {0};
		const auto name = "jira_renewal_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
		path = std::filesystem::temp_directory_path() / (name + "_" + std::to_string(next++));
		std::filesystem::create_directories(path);
	}
	~SecretFolder() {
		MayWrite(true);
		std::error_code ignored;
		std::filesystem::remove_all(path, ignored);
	}
	void MayWrite(bool yes) const {
		using std::filesystem::perms;
		std::error_code ignored;
		std::filesystem::permissions(path, yes ? perms::owner_all : perms::owner_read | perms::owner_exec, ignored);
	}
	//! False for root and on Windows, where rights of a folder stop nobody.
	bool CanBeLocked() const {
		MayWrite(false);
		const auto probe = path / "probe";
		const bool wrote = static_cast<bool>(std::ofstream(probe.string()));
		MayWrite(true);
		std::error_code ignored;
		std::filesystem::remove(probe, ignored);
		return !wrote;
	}
	size_t Files() const {
		size_t n = 0;
		for (auto &entry : std::filesystem::directory_iterator(path)) {
			n += entry.path().extension() == ".duckdb_secret";
		}
		return n;
	}
};

string TextIn(const string &json, const char *member) {
	const auto doc = ReadJson(json);
	return JsonText(JsonRoot(doc), member);
}

LoginTokens TokensIn(const string &json) {
	const auto doc = ReadJson(json);
	const auto root = JsonRoot(doc);
	LoginTokens tokens;
	tokens.refresh_token = JsonText(root, "refresh_token");
	tokens.access_token = JsonText(root, "access_token");
	const auto ends = JsonMember(root, "expires_at");
	tokens.expires_at =
	    ends ? duckdb_yyjson::yyjson_get_sint(ends)
		     : http::Clock::System().UnixSeconds() + duckdb_yyjson::yyjson_get_sint(JsonMember(root, "expires_in"));
	return tokens;
}

//! What a renewal of another process sends: nothing of ours is asked, and it does not go through a Between.
LoginTokens RenewElsewhere(const string &refresh_token) {
	auto request = http::Request::Make("POST", http::ParseUrl(Env("JIRA_MOCK_URL") + TOKEN));
	request.content_type = "application/json";
	request.body = R"({"grant_type": "refresh_token", "client_id": "mock-app", "client_secret": "mock-app-secret", )"
	               R"("refresh_token": ")" +
	               refresh_token + "\"}";
	http::HttplibTransport transport({});
	const auto answer = transport.Open(request.origin)->Send(request, {}, http::Canceller());
	INFO(answer.response.body);
	REQUIRE(answer.response.status == 200);
	return TokensIn(answer.response.body);
}

struct LoginDb : Db {
	const std::shared_ptr<SecretFolder> folder;
	const std::shared_ptr<Between> between;
	std::shared_ptr<std::atomic<int>> token_requests = std::make_shared<std::atomic<int>>(0);

	//! With the folder of another one: another process on the same secrets.
	explicit LoginDb(std::shared_ptr<SecretFolder> folder_p = std::make_shared<SecretFolder>(),
	                 std::shared_ptr<Between> between_p = std::make_shared<Between>(Env("JIRA_MOCK_URL")))
	    : folder(std::move(folder_p)), between(std::move(between_p)) {
		ExtensionLoader loader(*db.instance, "jira");
		RegisterCatalog(loader);
		RegisterLastCommit(loader);
		ExtensionLoader core(*db.instance, "core_functions");
		CoreFunctionsExtension().Load(core);
		Do("SET secret_directory = '" + folder->path.string() + "'");
		Watch(nullptr);
	}

	//! Counts what goes to the token endpoint, and asks `breaker` before each request.
	void Watch(Between::Breaker breaker) {
		const auto count = token_requests;
		between->Break([count, breaker](const string &method, const string &path, Between::Fault &fault) {
			if (path == TOKEN) {
				(*count)++;
			}
			return breaker && breaker(method, path, fault);
		});
	}
	void Create(bool persistent = true, const string &name = "acme", const string &more = "") {
		Do(string("CREATE OR REPLACE ") + (persistent ? "PERSISTENT" : "TEMPORARY") + " SECRET " + name +
		   " (TYPE jira, PROVIDER oauth_authorization_code, SITE '" + between->Url() +
		   "', CLIENT_ID 'mock-app', CLIENT_SECRET 'mock-app-secret'" + more + ")");
	}
	//! As jira_login ends. `scope`: empty for all that the mock's app has.
	LoginRecord SignIn(const string &as = ADMIN, const string &scope = "") {
		static std::atomic<int> logins {0};
		const auto answer =
		    Mock("/__mock/oauth/login",
			     "{\"as\": \"" + as + "\"" + (scope.empty() ? "" : ", \"scope\": \"" + scope + "\"") + "}");
		LoginRecord login;
		login.login_id = "login-" + std::to_string(++logins) + "-" + folder->path.filename().string();
		login.account_id = TextIn(answer, "account_id");
		login.cloud_id = TextIn(answer, "cloud_id");
		login.granted_scope = scope.empty() ? "read:jira-user read:jira-work write:jira-work" : scope;
		login.tokens = TokensIn(answer);
		const auto stored = Stored();
		stored->SignIn(stored->Look(), login);
		return login;
	}
	std::shared_ptr<StoredLogin> Stored(const string &name = "acme") {
		std::shared_ptr<StoredLogin> stored;
		In(con, [&](ClientContext &context) { stored = StoredLogin::Of(context, name); });
		return stored;
	}
	string Mock(const string &path, const string &body) {
		return One("SELECT jira_mock('POST', '" + path + "', '" + body + "')");
	}
	//! The site's clock goes ahead: every access token has ended there, and here nobody knows it. From any thread.
	static void EndTokens(int hours) {
		Control("/__mock/config", R"({"clock_offset": )" + std::to_string(hours * 3700) + "}");
	}
	static void Control(const string &path, const string &body) {
		auto request = http::Request::Make("POST", http::ParseUrl(Env("JIRA_MOCK_URL") + path));
		request.content_type = "application/json";
		request.body = body;
		http::HttplibTransport transport({});
		transport.Open(request.origin)->Send(request, {}, http::Canceller());
	}
	string Error(const string &sql) {
		const auto result = con.Query(sql);
		return result->HasError() ? result->GetErrorObject().RawMessage() : "no error";
	}
};

Between::Fault Refusal(int status, const string &code, const string &words) {
	Between::Fault fault;
	fault.status = status;
	fault.body = "{\"error\": \"" + code + "\", \"error_description\": \"" + words + "\"}";
	return fault;
}

} // namespace
