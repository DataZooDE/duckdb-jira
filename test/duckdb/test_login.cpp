// jira_login (docs/design/login.md, 1) where one DuckDB is not enough: a persistent secret that another process has
// changed, of which this one still holds its old copy. Every test has a secret_directory of its own.
#include "jira_renewal_lock.hpp"
#include "jira_stored_login.hpp"
#include "site_db.hpp"

#include "datazoo/http/httplib_transport.hpp"
#include "duckdb/planner/extension_callback.hpp"

#include <catch2/generators/catch_generators.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>

using Catch::Matchers::ContainsSubstring;

namespace {

//! One DuckDB, as one process would have it, on this secret_directory.
struct Instance {
	unique_ptr<DuckDB> db;
	unique_ptr<Connection> con;

	explicit Instance(const std::filesystem::path &folder) {
		DBConfig config;
		config.SetOptionByName("allocator_background_threads", Value(true));
		config.SetOptionByName("secret_directory", Value(folder.string()));
		db = make_uniq<DuckDB>(nullptr, &config);
		con = make_uniq<Connection>(*db);
		ExtensionLoader loader(*db->instance, "jira");
		RegisterSettings(loader);
		RegisterSecrets(loader);
		RegisterPing(loader);
		RegisterLogin(loader);
		// for this session only: jira_login must not need more
		Do("SET jira_allow_insecure_loopback = true");
	}
	void Do(const string &sql) {
		const auto result = con->Query(sql);
		INFO(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
	}
	//! The first value of the first row, or the error.
	string Answer(const string &sql) {
		const auto result = con->Query(sql);
		if (result->HasError()) {
			return result->GetError();
		}
		for (auto &row : *result) {
			return row.template GetValue<string>(0);
		}
		return "no row";
	}
	void App(const string &client_id) {
		Do("CREATE OR REPLACE PERSISTENT SECRET me (TYPE jira, PROVIDER oauth_authorization_code, SITE '" +
		   Env("JIRA_MOCK_URL") + "', CLIENT_ID '" + client_id + "', CLIENT_SECRET 'mock-app-secret', REDIRECT_URI '" +
		   Env("JIRA_MOCK_CALLBACK") + "')");
	}
};

struct Folder {
	std::filesystem::path path;

	Folder() {
		static std::atomic<int> next {0};
		const auto name = "jira_app_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
		path = std::filesystem::temp_directory_path() / (name + "_" + std::to_string(next++));
		std::filesystem::create_directories(path);
	}
	~Folder() {
		std::error_code ignored;
		std::filesystem::permissions(path, std::filesystem::perms::owner_all, ignored);
		std::filesystem::remove_all(path, ignored);
	}
};

//! Where the mock's authorization page sends a browser.
string RedirectOf(const string &url) {
	const auto request = http::Request::Make("GET", http::ParseUrl(url));
	http::HttplibTransport transport({});
	const auto attempt = transport.Open(request.origin)->Send(request, {}, http::Canceller());
	REQUIRE(attempt.Answered());
	return attempt.response.Header("location");
}

//! This process knows an app that Atlassian does not have; another one has since put the right one into the file.
struct Replaced {
	Folder folder;
	Instance mine {folder.path};

	Replaced() {
		mine.Do("SELECT jira_mock('POST', '/__mock/reset')");
		mine.Do("SET GLOBAL jira_login_browser_command = '" + Env("JIRA_MOCK_BROWSER") + "'");
		mine.Do("SET jira_login_timeout = 5");
		mine.App("old-app");
	}
};

//! Does something when this DuckDB opens its n-th connection: jira_login opens its own between the reads of the
//! secret, so n = 1, 2, ... puts it between any two of them.
struct AtConnection : public ExtensionCallback {
	std::function<void()> what;
	int left = 0;

	void OnConnectionOpened(ClientContext &) override {
		if (left > 0 && --left == 0) {
			what();
		}
	}
};

//! The persistent secret "me" for one of the mock's two sites; the scopes are written differently, to tell them apart.
string SecretOfSite(bool second) {
	return "CREATE OR REPLACE PERSISTENT SECRET me (TYPE jira, PROVIDER oauth_authorization_code, SITE '" +
	       Env(second ? "JIRA_MOCK_URL2" : "JIRA_MOCK_URL") +
	       "', CLIENT_ID 'mock-app', CLIENT_SECRET 'mock-app-secret', REDIRECT_URI '" + Env("JIRA_MOCK_CALLBACK") +
	       "', OAUTH_SCOPE '" + (second ? "read:jira-user read:jira-work" : "read:jira-work read:jira-user") + "')";
}

} // namespace

TEST_CASE("jira_login never puts the login of one site into the secret of another", "[login]") {
	const bool browser = GENERATE(true, false);
	const auto callback = make_shared_ptr<AtConnection>();
	bool replaced_once = false;
	for (int n = 1;; n++) {
		Folder folder;
		Instance mine(folder.path);
		ExtensionCallback::Register(DBConfig::GetConfig(*mine.db->instance), callback);
		mine.Do("SELECT jira_mock('POST', '/__mock/reset')");
		mine.Do("SET GLOBAL jira_login_browser_command = '" + Env("JIRA_MOCK_BROWSER") + "'");
		mine.Do("SET jira_login_timeout = 5");
		mine.Do(SecretOfSite(false));
		mine.Do(R"(SELECT jira_mock('POST', '/__mock/config', '{"consent": {"sites": ["one", "two"]}}'))");
		Instance other(folder.path); // another process; its connection is open already
		bool replaced = false;
		callback->what = [&] {
			other.Do(SecretOfSite(true));
			replaced = true;
		};
		callback->left = n;
		string said;
		if (browser) {
			said = mine.Answer("SELECT user_name FROM jira_login('me')");
		} else {
			const auto url = mine.Answer("SELECT url FROM jira_login('me', open_browser := false)");
			said =
			    url.find("://") == string::npos || url.find("Error") != string::npos
			        ? url
			        : mine.Answer("SELECT user_name FROM jira_login('me', redirect_url := '" + RedirectOf(url) + "')");
		}
		callback->left = 0;
		INFO("replaced at connection " << n << ": " << said);
		// what the next process finds in the file
		Instance next(folder.path);
		const auto kept = next.Answer("SELECT secret_string FROM duckdb_secrets() WHERE name = 'me'");
		const bool second = kept.find("site=" + Env("JIRA_MOCK_URL2")) != string::npos;
		if (kept.find("login_id=") != string::npos) {
			CHECK_THAT(kept, ContainsSubstring(second ? "cloud_id=22222222" : "cloud_id=11111111"));
		}
		if (said != "Mara Lindqvist") {
			CHECK_THAT(said, ContainsSubstring("jira_login: secret 'me' was changed during the login. Run it again"));
		}
		if (!replaced) {
			CHECK(said == "Mara Lindqvist");
			break;
		}
		replaced_once = true;
		REQUIRE(n < 100);
	}
	CHECK(replaced_once);
}

TEST_CASE("jira_login signs in with the app that another process has put into the secret", "[login]") {
	const bool browser = GENERATE(true, false);
	Replaced replaced;
	Instance other(replaced.folder.path);
	other.App("mock-app");
	auto &mine = replaced.mine;
	if (browser) {
		CHECK(mine.Answer("SELECT user_name FROM jira_login('me')") == "Mara Lindqvist");
	} else {
		const auto url = mine.Answer("SELECT url FROM jira_login('me', open_browser := false)");
		REQUIRE_THAT(url, ContainsSubstring("client_id=mock-app&"));
		CHECK(mine.Answer("SELECT user_name FROM jira_login('me', redirect_url := '" + RedirectOf(url) + "')") ==
		      "Mara Lindqvist");
	}
	CHECK_THAT(mine.Answer("SELECT jira_mock('GET', '/__mock/requests')"), ContainsSubstring("\"mock-app\""));
}

TEST_CASE("another process has made another kind of secret of it", "[login]") {
	Replaced replaced;
	Instance other(replaced.folder.path);
	other.Do("CREATE OR REPLACE PERSISTENT SECRET me (TYPE jira, SITE '" + Env("JIRA_MOCK_URL") +
	         "', EMAIL 'admin@example.com', API_TOKEN 'mock-token')");
	CHECK_THAT(replaced.mine.Answer("CALL jira_login('me')"),
	           ContainsSubstring("jira_login: secret 'me' uses PROVIDER api_token"));
}

TEST_CASE("another process has dropped the secret: no browser is started", "[login]") {
	Replaced replaced;
	Instance other(replaced.folder.path);
	other.Do("DROP PERSISTENT SECRET me");
	CHECK_THAT(replaced.mine.Answer("CALL jira_login('me')"),
	           ContainsSubstring("jira_login: secret 'me' cannot be written: its file is gone, another process has "
	                             "dropped it. Correct it first: a login that is not stored would be lost"));
	CHECK_THAT(replaced.mine.Answer("SELECT jira_mock('GET', '/__mock/requests')"), !ContainsSubstring("/authorize"));
}

TEST_CASE("jira_login writes nothing while another process renews", "[login][renewallock]") {
	Replaced replaced;
	auto &mine = replaced.mine;
	const bool taken_over = GENERATE(true, false);
	CAPTURE(taken_over);
	if (taken_over) { // the first of its two writes
		Instance other(replaced.folder.path);
		other.App("mock-app");
	} else {
		mine.App("mock-app");
	}
	const auto never = [] {
		return false;
	};
	auto lock = make_uniq<RenewalLock>((replaced.folder.path / "me.duckdb_secret").string(),
	                                   std::chrono::steady_clock::now(), never);
	REQUIRE(lock->Now() == RenewalLock::State::HELD);
	std::atomic<bool> released {false};
	std::thread other([&] {
		std::this_thread::sleep_for(std::chrono::seconds(1));
		released = true;
		lock.reset();
	});
	const auto user = mine.Answer("SELECT user_name FROM jira_login('me')");
	const bool waited = released;
	other.join();
	CHECK(user == "Mara Lindqvist");
	CHECK(waited);
}

#ifndef _WIN32
TEST_CASE("another process's secret cannot be taken over: no browser is started", "[login]") {
	Replaced replaced;
	Instance other(replaced.folder.path);
	other.App("mock-app");
	std::filesystem::permissions(replaced.folder.path, std::filesystem::perms::owner_write,
	                             std::filesystem::perm_options::remove);
	CHECK_THAT(replaced.mine.Answer("CALL jira_login('me')"),
	           ContainsSubstring("jira_login: secret 'me' cannot be written: ") &&
	               ContainsSubstring(". Correct it first: a login that is not stored would be lost"));
	CHECK_THAT(replaced.mine.Answer("SELECT jira_mock('GET', '/__mock/requests')"), !ContainsSubstring("/authorize"));
}
#endif
