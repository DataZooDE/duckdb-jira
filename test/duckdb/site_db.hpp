// A DuckDB with the settings and secrets of the extension, for the tests of jira_site.hpp and jira_site_write.hpp.
#pragma once

#include "jira_register.hpp"
#include "jira_site.hpp"

#include "datazoo/http/exchange.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdlib>
#include <functional>

using namespace duckdb;
using namespace duckdb::jira;
namespace http = datazoo::http;

namespace {

//! DuckDB has an Equals too.
auto Is(const string &text) {
	return Catch::Matchers::Equals(text);
}

string Env(const char *name) {
	const auto value = std::getenv(name);
	return value ? value : "";
}

struct Db {
	DuckDB db;
	Connection con;

	static DBConfig *Config() {
		static DBConfig config;
		config.SetOptionByName("allocator_background_threads", Value(true));
		return &config;
	}
	Db() : db(nullptr, Config()), con(db) {
		ExtensionLoader loader(*db.instance, "jira");
		RegisterSettings(loader);
		RegisterSecrets(loader);
		RegisterPing(loader);
		RegisterLogin(loader);
		Do("SET GLOBAL jira_allow_insecure_loopback = true");
		Do("SELECT jira_mock('POST', '/__mock/reset')");
	}
	void Do(const string &sql) {
		const auto result = con.Query(sql);
		INFO(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
	}
	string One(const string &sql) {
		const auto result = con.Query(sql);
		INFO(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
		for (auto &row : *result) {
			return row.template GetValue<string>(0);
		}
		return "no row";
	}
	void Secret(const string &name, const string &email = "admin@example.com", const string &token = "mock-token",
	            const string &site = Env("JIRA_MOCK_URL")) {
		Do("CREATE OR REPLACE SECRET " + name + " (TYPE jira, SITE '" + site + "', EMAIL '" + email + "', API_TOKEN '" +
		   token + "')");
	}
	void Faults(const string &json) {
		Do("SELECT jira_mock('POST', '/__mock/faults', '" + json + "')");
	}
	//! How many requests the mock got for this path.
	int Asked(const string &path) {
		const auto log = One("SELECT jira_mock('GET', '/__mock/requests')");
		int n = 0;
		for (auto at = log.find("\"" + path + "\""); at != string::npos; at = log.find("\"" + path + "\"", at + 1)) {
			n++;
		}
		return n;
	}
};

//! As a table function would: inside a transaction of this connection.
void In(Connection &con, const std::function<void(ClientContext &)> &what) {
	con.context->RunFunctionInTransaction([&] { what(*con.context); });
}

string ErrorOf(Connection &con, const std::function<void(ClientContext &)> &what) {
	try {
		In(con, what);
	} catch (std::exception &e) {
		return ErrorData(e).RawMessage();
	}
	return "no error";
}

shared_ptr<Site> Get(Connection &con, const string &secret) {
	shared_ptr<Site> site;
	In(con, [&](ClientContext &context) { site = SiteOf(context, secret); });
	return site;
}

constexpr const char *MYSELF = "/rest/api/3/myself";

} // namespace
