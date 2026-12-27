// jira_attachment_content when something goes wrong on the way, and what it holds of many large files. Against the
// mock: test/duckdb/run.sh. What the files are and what is refused: test/sql/mock/attachment_content.test.
#include "jira_attachments.hpp"
#include "jira_json.hpp"
#include "site_db.hpp"

#include "core_functions_extension.hpp"
#include "duckdb_compat.hpp"

#include <catch2/generators/catch_generators.hpp>

#include <chrono>
#include <thread>

using Catch::Matchers::ContainsSubstring;

namespace {

constexpr const char *FILE_PATH = "/rest/api/3/attachment/content/10001";

struct Files : public Db {
	Files() {
		ExtensionLoader core(*db.instance, "core_functions");
		CoreFunctionsExtension().Load(core); // the lists of PROJECTS and ids
		ExtensionLoader loader(*db.instance, "jira");
		RegisterCatalog(loader);
		RegisterConversionFailures(loader);
		RegisterAttachmentContent(loader);
		Secret("j");
		Do("ATTACH '' AS j (TYPE jira, SECRET j)");
		Do("ATTACH '' AS sup (TYPE jira, SECRET j, PROJECTS ['SUP'])");
		Do("SET threads = 4");
	}
	//! The first file of SUP-2, 51 bytes of text.
	string Read(const string &catalog = "j") {
		return "SELECT octet_length(content) FROM jira_attachment_content('" + catalog +
		       "', 'SUP-2', ids := ['10001'])";
	}
	string ErrorOf(const string &sql) {
		const auto result = con.Query(sql);
		return result->HasError() ? result->GetErrorObject().RawMessage() : "no error";
	}
	void Fault(const string &path, const string &what) {
		Faults("[{\"path\": \"" + path + "\", " + what + "}]");
		Do("SELECT jira_mock('DELETE', '/__mock/requests')");
	}
};

double SecondsSince(std::chrono::steady_clock::time_point start) {
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

} // namespace

TEST_CASE("a download that fails once is repeated, and the file is whole", "[attachments][faults]") {
	const string fault = GENERATE(as<string> {}, R"("drop": "before")", R"("drop": "after", "cut": 5)",
	                              R"("status": 429, "headers": {"Retry-After": "0"})",
	                              R"("status": 503, "headers": {"Retry-After": "0"})");
	const string catalog = GENERATE(as<string> {}, "j", "sup");
	Files db;
	INFO(fault);
	db.Fault(FILE_PATH, fault);
	CHECK(db.One(db.Read(catalog)) == "51");
	CHECK(db.Asked(FILE_PATH) == 2);
}

TEST_CASE("a download that keeps failing is an error, never part of a file", "[attachments][faults]") {
	Files db;
	db.Do("SET jira_max_retries = 1");
	const string where = string("GET ") + FILE_PATH; // errors leave the query out

	db.Fault(FILE_PATH, R"("drop": "after", "cut": 5, "times": 100)");
	CHECK_THAT(db.ErrorOf(db.Read()), ContainsSubstring("Jira did not answer " + where + " after 2 attempts: "));
	CHECK(db.Asked(FILE_PATH) == 2);

	db.Fault(FILE_PATH, R"("status": 429, "headers": {"Retry-After": "0"}, "times": 100)");
	CHECK_THAT(db.ErrorOf(db.Read()), ContainsSubstring("Jira 429 on " + where + ": Mock fault. The site limits"));

	db.Fault(FILE_PATH, R"("cut": 50)");
	CHECK_THAT(db.ErrorOf(db.Read()), Is("jira_attachment_content: 'pressures.csv' (attachment 10001 of SUP-2) came "
	                                     "with 50 bytes, but its list says 51. Run the statement again"));
	CHECK(db.Asked(FILE_PATH) == 1);
}

TEST_CASE("a redirect is not followed and not repeated", "[attachments][faults]") {
	Files db;
	db.Fault(FILE_PATH, R"("status": 303, "headers": {"Location": "https://media.example.invalid/x"}, "times": 100)");
	CHECK_THAT(db.ErrorOf(db.Read()), ContainsSubstring("a redirect to another address. It is not followed"));
	CHECK(db.Asked(FILE_PATH) == 1);
}

TEST_CASE("a file that is answered to another user is not believed", "[attachments][login]") {
	const string path = GENERATE(as<string> {}, "/rest/api/3/issue/bulkfetch", FILE_PATH);
	Files db;
	db.Fault(path, R"("headers": {"X-AACCOUNTID": "5b10a2844c20165700ede21g"})");
	CHECK_THAT(db.ErrorOf(db.Read()),
	           Is("Jira answered as another user than the one of secret 'j'. Run the statement again, and check that "
	              "no proxy keeps answers for others"));
}

TEST_CASE("a refusal of a file without bytes is told as such", "[attachments][faults]") {
	Files db;
	db.Do(R"(SELECT jira_mock('POST', '/__mock/change', '[{"add_attachment": "DEV-4", "filename": "empty.bin"}]'))");
	db.Faults(R"([{"path": "/rest/api/3/attachment/content/", "status": 404}])");
	CHECK_THAT(db.ErrorOf("SELECT content FROM jira_attachment_content('j', 'DEV-4')"),
	           ContainsSubstring("is not there any more"));
}

TEST_CASE("an interrupt ends a download", "[attachments]") {
	const string path = GENERATE(as<string> {}, "/rest/api/3/issue/bulkfetch", FILE_PATH);
	Files db;
	db.Fault(path, R"("delay_ms": 6000, "times": 100)");
	std::thread interrupt([&] {
		std::this_thread::sleep_for(std::chrono::milliseconds(700));
		db.con.Interrupt();
	});
	const auto start = std::chrono::steady_clock::now();
	const auto result = db.con.Query(db.Read());
	const auto took = SecondsSince(start);
	interrupt.join();
	CHECK(result->GetErrorType() == ExceptionType::INTERRUPT);
	CHECK(took < 3);
}

TEST_CASE("of many large files no more are asked for than are used", "[attachments][memory]") {
	Files db;
	const string content(5000000, 'x');
	for (int i = 0; i < 100; i++) {
		db.Do("SELECT jira_mock('POST', '/__mock/change', '[{\"add_attachment\": \"DEV-4\", \"content\": \"" + content +
		      "\"}]')");
	}
	db.Do("SET streaming_buffer_size = '1KB'");
	db.Do("SET jira_max_streams = 4");
	db.Do("SELECT jira_mock('DELETE', '/__mock/requests')");
	Connection other(db.db);
	const auto asked = [&] {
		const auto result = other.Query("SELECT jira_mock('GET', '/__mock/requests')");
		string log;
		for (auto &row : *result) {
			log = row.template GetValue<string>(0);
		}
		int n = 0;
		const string prefix = "\"/rest/api/3/attachment/content/";
		for (auto at = log.find(prefix); at != string::npos; at = log.find(prefix, at + 1)) {
			n++;
		}
		return n;
	};
	const auto sql = "SELECT content FROM jira_attachment_content('j', 'DEV-4')";
#if DATAZOO_HTTP_DUCKDB_2
	QueryResultStream<ChunkFormat> stream(db.con.Submit(sql));
#else
	auto result = db.con.SendQuery(sql);
	auto &stream = *result;
#endif
	const auto first = stream.Fetch();
	REQUIRE(first);
	std::this_thread::sleep_for(std::chrono::seconds(3));
	const auto held = asked();
	WARN("files asked for while one row was taken: " << held);
	CHECK(held >= 1);
#if DATAZOO_HTTP_DUCKDB_2 // 1.5 runs a small result to its end before it hands out the first row
	// four streams, the row that was taken and what waits in the result
	CHECK(held <= 8);
#endif
	idx_t rows = first->size();
	while (auto chunk = stream.Fetch()) {
		rows += chunk->size();
	}
	CHECK(rows == 100);
	CHECK(asked() == 100);
}

TEST_CASE("an issue without the field attachment is named, and not taken for one without files", "[attachments]") {
	Files db;
	db.Faults(R"([{"path": "/rest/api/3/issue/bulkfetch", "set": {"issues": [{"id": "10001", "key": "DEV-1", )"
	          R"("fields": {"project": {"id": "10000", "key": "DEV"}}}]}}])");
	CHECK_THAT(db.ErrorOf("SELECT id FROM jira_attachment_content('j', 'DEV-1')"),
	           Is("Jira's issue DEV-1 came without its list of attachments (the field may be hidden in project DEV)"));
}

TEST_CASE("a block of issues that is too heavy is halved for jira_attachment_content too", "[attachments][faults]") {
	const string sql = "SELECT count(*) FROM jira_attachment_content('j', ['SUP-2', 'SUP-4', 'SUP-5', 'DEV-4'])";
	Files db;
	const auto files = db.One(sql);
	// more than a request may bring, and a gateway's time-out: both are asked again in halves, at once
	const string fault =
	    GENERATE(string(R"("set": {"padding": ")") + string(size_t(65) << 20, 'x') + "\"}", string(R"("status": 504)"));
	db.Fault("/rest/api/3/issue/bulkfetch", fault);
	CHECK(db.One(sql) == files);
	CHECK(db.Asked("/rest/api/3/issue/bulkfetch") == 3); // four, two, two
}

TEST_CASE("a small memory_limit has fewer files under way at a time", "[attachments][memory]") {
	Files db;
	// its own address: the 429s of other tests leave the first one with fewer requests at a time
	db.Secret("j", "admin@example.com", "mock-token", Env("JIRA_MOCK_URL2"));
	db.Do("DETACH j");
	db.Do("DETACH sup");
	db.Do("ATTACH '' AS j (TYPE jira, SECRET j)");
	const string content(5000000, 'x');
	for (int i = 0; i < 6; i++) {
		db.Do("SELECT jira_mock('POST', '/__mock/change', '[{\"add_attachment\": \"DEV-4\", \"content\": \"" + content +
		      "\"}]')");
	}
	db.Do("SET jira_max_streams = 4");
	const string sql =
	    "SELECT count(*) || ' ' || sum(octet_length(content)) FROM jira_attachment_content('j', 'DEV-4')";
	//! The most downloads that began within the delay of one, so were under way together.
	const auto peak = [&] {
		db.Fault("/rest/api/3/attachment/content/", R"("delay_ms": 500, "times": 100)");
		CHECK(db.One(sql) == "6 30000000");
		const auto log = db.One("SELECT jira_mock('GET', '/__mock/requests')");
		auto doc = ReadJson(log);
		std::vector<double> began;
		size_t i, n;
		duckdb_yyjson::yyjson_val *entry;
		yyjson_arr_foreach(JsonRoot(doc), i, n, entry) {
			if (JsonText(entry, "path").find("/attachment/content/") != string::npos) {
				began.push_back(duckdb_yyjson::yyjson_get_num(JsonMember(entry, "ts")));
			}
		}
		REQUIRE(began.size() == 6);
		int most = 0;
		for (auto from : began) {
			int together = 0;
			for (auto other : began) {
				together += other >= from && other < from + 0.4;
			}
			most = std::max(most, together);
		}
		return most;
	};
	CHECK(peak() > 2);
	// each file of 5 MB can take four times as much
	db.Do("SET memory_limit = '50MB'");
	CHECK(peak() == 2);
	db.Do("SET memory_limit = '25MB'");
	CHECK(peak() == 1);
}
