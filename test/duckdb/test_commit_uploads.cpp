// Files on their way to Jira at COMMIT: a lost answer, a refused one, one that Jira puts off, Ctrl-C, and how much
// memory they need. Against the mock: test/duckdb/run.sh.
#include "between.hpp"
#include "core_functions_extension.hpp"
#include "site_db.hpp"

#include <catch2/generators/catch_generators.hpp>

#include <atomic>
#include <fstream>
#include <thread>

using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::StartsWith;

namespace {

using Fault = Between::Fault;

constexpr const char *FILES = "/rest/api/3/issue/10004/attachments"; // of DEV-4
const string DOWNLOADS = "/rest/api/3/attachment/content/";

bool IsUpload(const string &method, const string &path) {
	return method == "POST" && StringUtil::EndsWith(path, "/attachments");
}

struct UploadDb : Db {
	Between between {Env("JIRA_MOCK_URL")};

	explicit UploadDb(bool direct = false) {
		ExtensionLoader loader(*db.instance, "jira");
		RegisterCatalog(loader);
		RegisterLastCommit(loader);
		ExtensionLoader core(*db.instance, "core_functions");
		CoreFunctionsExtension().Load(core);
		Secret("j", "admin@example.com", "mock-token", direct ? Env("JIRA_MOCK_URL") : between.Url());
		Do("ATTACH '' AS jw (TYPE jira, SECRET j, READ_ONLY false)");
		Do("CREATE TABLE there AS " + Files());
	}
	//! Of the mock: 'issue filename size sha256'.
	static string Files() {
		return "SELECT concat_ws(' ', f.issue, f.filename, f.size, f.sha256) AS file FROM (SELECT "
		       "unnest(regexp_extract_all(jira_mock('GET', '/__mock/attachments'), '\\{[^}]*\\}')) AS t), LATERAL "
		       "(SELECT regexp_extract(t, '\"issue\": *\"([^\"]*)\"', 1) AS issue, regexp_extract(t, '\"filename\": "
		       "*\"([^\"]*)\"', 1) AS filename, regexp_extract(t, '\"size\": *([0-9]+)', 1) AS size, regexp_extract(t, "
		       "'\"sha256\": *\"([^\"]*)\"', 1) AS sha256) f";
	}
	//! What came since the start, "DEV-4 a.txt 1 <sha256>", by name.
	string Made(const string &what = "regexp_replace(file, ' [0-9a-f]{64}$', '')") {
		return One("SELECT coalesce(string_agg(" + what + ", ', ' ORDER BY file), '') FROM (" + Files() +
		           ") WHERE file NOT IN (FROM there)");
	}
	static string Hash(const string &bytes) {
		return "sha256(" + bytes + "::BLOB)";
	}
	void Stage(const string &name, const string &content, const string &issue = "DEV-4") {
		Do("INSERT INTO jw.uploads (issue_key, filename, content) SELECT '" + issue + "', '" + name + "', " + content);
	}
	//! What COMMIT says; empty if it succeeds.
	string Commit() {
		const auto result = con.Query("COMMIT");
		return result->HasError() ? result->GetErrorObject().RawMessage() : "";
	}
	string Log(const string &columns = "status") {
		return One("SELECT coalesce(string_agg(concat_ws(' ', " + columns +
		           "), ', ' ORDER BY seq), '') FROM jira_last_commit()");
	}
};

int Uploads(const std::vector<std::pair<string, string>> &requests) {
	return static_cast<int>(std::count_if(requests.begin(), requests.end(), [](const std::pair<string, string> &r) {
		return IsUpload(r.first, r.second);
	}));
}

//! What went through the proxy, and a fault for the uploads.
class Uploading {
public:
	Uploading(UploadDb &db, const Fault &fault_p, int times) : between(db.between), fault(fault_p), left(times) {
		between.Break([this](const string &method, const string &path, Fault &out) {
			std::lock_guard<std::mutex> guard(lock);
			requests.emplace_back(method, path);
			if (!IsUpload(method, path) || left <= 0) {
				return false;
			}
			left--;
			out = fault;
			return true;
		});
	}
	~Uploading() {
		between.Break(nullptr);
	}
	int Sent() {
		std::lock_guard<std::mutex> guard(lock);
		return Uploads(requests);
	}
	int Downloads() {
		std::lock_guard<std::mutex> guard(lock);
		return static_cast<int>(std::count_if(requests.begin(), requests.end(), [](const std::pair<string, string> &r) {
			return StringUtil::StartsWith(r.second, DOWNLOADS);
		}));
	}

private:
	Between &between;
	const Fault fault;
	int left;
	std::mutex lock;
	std::vector<std::pair<string, string>> requests;
};

//! The most that this process has held since Reset, in MB.
struct Peak {
	static void Reset() {
		std::ofstream("/proc/self/clear_refs") << "5";
	}
	static int Now() {
		std::ifstream status("/proc/self/status");
		string line;
		while (std::getline(status, line) && !StringUtil::StartsWith(line, "VmHWM")) {
		}
		return line.size() > 6 ? std::stoi(line.substr(6)) / 1024 : 0;
	}
};

//! A sanitizer keeps freed memory for a while: with it only the rest of a test counts.
#ifdef JIRA_SANITIZED
constexpr bool MEMORY_COUNTS = false;
#else
constexpr bool MEMORY_COUNTS = true;
#endif

} // namespace

TEST_CASE("an upload whose answer is lost is found by its bytes, and sent once", "[commit][uploads][lost]") {
	UploadDb db;
	// text that a reply is cleaned of elsewhere: the token, half a surrogate; packed on its way, as it is text
	const string content =
	    GENERATE("'plain'", "'{\"token\": \"mock-token\", \"half\": \"\\ud800\"}'", "''",
		         "(SELECT unhex(string_agg(printf('%02x', i), '' ORDER BY i)) FROM range(256) t(i))");
	INFO(content);
	const auto name = string(content[1] == '{' ? "a.json" : "a.txt");
	db.Do("BEGIN");
	db.Stage(name, content);
	Uploading way(db, {true, true}, 1);
	CHECK(db.Commit() == "");
	CHECK(db.Log("status, verification") == "applied matched");
	CHECK(way.Sent() == 1);
	CHECK(way.Downloads() == 1);
	CHECK(db.One("SELECT count(*) FROM (" + UploadDb::Files() +
	             ") WHERE file NOT IN (FROM there) AND file LIKE '% ' || " + "sha256(" + content + ")") == "1");
}

TEST_CASE("an upload that is lost before Jira had it is unknown, and not sent again", "[commit][uploads][lost]") {
	UploadDb db;
	db.Do("BEGIN");
	db.Stage("a.txt", "'x'");
	Uploading way(db, {false, true}, 1);
	CHECK_THAT(db.Commit(), ContainsSubstring("The outcome of 1 change is unknown"));
	CHECK(db.Log("status") == "unknown");
	CHECK(way.Sent() == 1);
	CHECK(db.Made() == "");
}

TEST_CASE("a file of a colleague is not taken for the lost one, whatever it holds", "[commit][uploads][lost]") {
	UploadDb db;
	db.Do("BEGIN");
	db.Stage("a.txt", "'mine'");
	Connection other(db.db);
	std::atomic<bool> done {false};
	db.between.Break([&](const string &method, const string &path, Fault &fault) {
		if (!IsUpload(method, path) || done.exchange(true)) {
			return false;
		}
		const auto result =
		    other.Query("SELECT jira_mock('POST', '/__mock/change', '[{\"add_attachment\": \"DEV-4\", \"filename\": "
			            "\"a.txt\", \"content\": \"mine\", \"author\": \"712020:a0000002\"}]')");
		CHECK_FALSE(result->HasError());
		fault = {false, true};
		return true;
	});
	CHECK_THAT(db.Commit(), ContainsSubstring("The outcome of 1 change is unknown"));
	db.between.Break(nullptr);
	CHECK(done);
	CHECK(db.Log("status") == "unknown");
	CHECK(db.Made() == "DEV-4 a.txt 4");
}

TEST_CASE("an empty file is found although its first download fails", "[commit][uploads][lost]") {
	UploadDb db;
	db.Do("BEGIN");
	db.Stage("empty.txt", "''");
	std::atomic<int> downloads {0};
	db.between.Break([&](const string &method, const string &path, Fault &fault) {
		if (IsUpload(method, path)) {
			fault = {true, true};
			return true;
		}
		if (StringUtil::StartsWith(path, DOWNLOADS) && downloads++ == 0) {
			fault = {false, false, 503, R"({"errorMessages":["The service is being restarted"]})"};
			return true;
		}
		return false;
	});
	CHECK(db.Commit() == "");
	db.between.Break(nullptr);
	CHECK(downloads == 2);
	CHECK(db.Log("status, verification") == "applied matched");
	CHECK(db.Made() == "DEV-4 empty.txt 0");
}

TEST_CASE("why an empty file could not be compared", "[commit][uploads][lost]") {
	UploadDb db;
	db.Do("BEGIN");
	db.Stage("empty.txt", "''");
	db.between.Break([&](const string &method, const string &path, Fault &fault) {
		if (IsUpload(method, path)) {
			fault = {true, true};
			return true;
		}
		fault = {false, false, 404, R"({"errorMessages":["The attachment with id 7 does not exist"]})"};
		return StringUtil::StartsWith(path, DOWNLOADS);
	});
	CHECK_THAT(db.Commit(), ContainsSubstring("The outcome of 1 change is unknown"));
	db.between.Break(nullptr);
	// longer than the file, but it is the reason
	CHECK_THAT(db.Log("error_message"), ContainsSubstring("could not be compared (Jira answered 404: The "
	                                                      "attachment with id 7 does not exist)"));
}

TEST_CASE("a file of the same login with other bytes is not taken for the lost one", "[commit][uploads][lost]") {
	UploadDb db;
	db.Do("BEGIN");
	db.Stage("a.txt", "'mine'");
	Connection other(db.db);
	std::atomic<bool> done {false};
	db.between.Break([&](const string &method, const string &path, Fault &fault) {
		if (!IsUpload(method, path) || done.exchange(true)) {
			return false;
		}
		// the same login from elsewhere, with a name and size like ours, right after our look at the issue
		const auto result = other.Query("INSERT INTO jw.uploads (issue_key, filename, content) VALUES ('DEV-4', "
		                                "'a.txt', 'THEM')");
		CHECK_FALSE(result->HasError());
		fault = {false, true};
		return true;
	});
	CHECK_THAT(db.Commit(), ContainsSubstring("The outcome of 1 change is unknown"));
	db.between.Break(nullptr);
	CHECK(db.Log("status") == "unknown");
	CHECK(db.Made() == "DEV-4 a.txt 4");
}

TEST_CASE("a download goes to no other host", "[commit][uploads][lost]") {
	UploadDb db;
	Between elsewhere(Env("JIRA_MOCK_URL"));
	std::atomic<int> asked {0};
	elsewhere.Break([&](const string &, const string &, Fault &) {
		asked++;
		return false;
	});
	db.between.Change([&](const string &path, int, Between::Response &response) {
		if (StringUtil::StartsWith(path, DOWNLOADS)) {
			response.status = 303;
			response.set_header("Location", elsewhere.Url() + "/file");
		}
	});
	db.Do("BEGIN");
	db.Stage("a.txt", "'x'");
	{
		Uploading way(db, {true, true}, 1);
		CHECK_THAT(db.Commit(), ContainsSubstring("The outcome of 1 change is unknown"));
		CHECK(way.Downloads() >= 1);
	}
	db.between.Change(nullptr);
	elsewhere.Break(nullptr);
	CHECK(asked == 0);
	CHECK(db.Log("status") == "unknown");
}

TEST_CASE("a 413, as Jira's own and as a page of a proxy", "[commit][uploads]") {
	UploadDb db;
	db.Do("BEGIN");
	db.Stage("a.txt", "'x'");
	db.Stage("b.txt", "'y'");
	db.Stage("c.txt", "'z'", "DEV-6");
	SECTION("Jira's: the file is refused, no other is sent to its issue, and other issues get theirs") {
		db.Do("SELECT jira_mock('POST', '/__mock/faults', '[{\"path\": \"/rest/api/3/issue/DEV-4/attachments\", "
		      "\"method\": \"POST\", \"status\": 413, \"message\": \"Maximum upload size exceeded\"}]')");
		CHECK_THAT(db.Commit(), ContainsSubstring("Maximum upload size exceeded"));
		CHECK(db.Log("status, http_status") == "rejected 413, skipped, applied 200");
		CHECK(db.Made() == "DEV-6 c.txt 1");
	}
	SECTION("a page does not say what Jira saw: it is looked for, and the COMMIT stops") {
		Uploading way(db, {false, false, 413, "<html><h1>413 Request Entity Too Large</h1></html>", "text/html"}, 1);
		CHECK_THAT(db.Commit(), ContainsSubstring("The outcome of 1 change is unknown"));
		CHECK(way.Sent() == 1);
		CHECK(db.Log("status, http_status") == "unknown 413, skipped, skipped");
		CHECK(db.Made() == "");
	}
}

TEST_CASE("an upload that Jira puts off is sent again from its start", "[commit][uploads][pause]") {
	UploadDb db;
	const string content = "repeat('0123456789abcdef', 100000)";
	db.Do("BEGIN");
	db.Stage("large.txt", content);
	Uploading way(db, {false, false, 429, R"({"errorMessages":["Slow down"]})", "application/json", "1"}, 1);
	CHECK(db.Commit() == "");
	CHECK(db.Log("status, verification") == "applied matched");
	CHECK(way.Sent() == 2);
	CHECK(db.Made("regexp_extract(file, '[0-9a-f]+$')") == db.One("SELECT sha256(" + content + ")"));
}

TEST_CASE("Ctrl-C between two files", "[commit][uploads][cancel]") {
	UploadDb db;
	db.Do("BEGIN");
	db.Stage("a.txt", "'x'");
	db.Stage("b.txt", "'y'");
	std::atomic<int> uploads {0};
	db.between.Break([&](const string &method, const string &path, Fault &) {
		if (IsUpload(method, path) && uploads++ == 0) {
			db.con.Interrupt(); // the one that is out is waited for
			std::this_thread::sleep_for(std::chrono::milliseconds(300));
		}
		return false;
	});
	const auto text = db.Commit();
	db.between.Break(nullptr);
	INFO(text);
	CHECK((text == "Interrupted!" || StringUtil::Contains(text, "COMMIT was cancelled")));
	CHECK(db.Log("status") == "applied, skipped");
	CHECK(uploads == 1);
	CHECK(db.Made() == "DEV-4 a.txt 1");
}

TEST_CASE("the content of a file is in no log", "[commit][uploads][secret]") {
	UploadDb db;
	db.Do("CALL enable_logging('HTTP')");
	db.Do("BEGIN");
	db.Stage("a.txt", "'only for the ' || 'issue'");
	Uploading way(db, {true, true}, 1); // so that it is downloaded, too
	CHECK(db.Commit() == "");
	CHECK(way.Downloads() == 1);
	CHECK(db.One("SELECT count(*) > 0 FROM duckdb_logs WHERE message LIKE '%/attachments%'") == "true");
	CHECK(db.One("SELECT count(*) FROM duckdb_logs WHERE type = 'HTTP' AND message LIKE '%only for the issue%'") ==
	      "0");
}

TEST_CASE("the size of a transaction to the byte", "[commit][uploads][limits]") {
	UploadDb db(true);
	const string too_many =
	    "INSERT uploads: this transaction would hold more than 256 MB: upload fewer files in one statement, or COMMIT "
	    "in between";
	const auto error = [&](const string &rows) {
		const auto result =
		    db.con.Query("INSERT INTO jw.uploads (issue_key, filename, content) SELECT 'DEV-4', " + rows);
		return result->HasError() ? result->GetErrorObject().RawMessage() : string();
	};
	SECTION("one file may have all of it, but no other with it") {
		db.Do("BEGIN");
		db.Stage("fits.bin", "repeat('x', 268435456)");
		CHECK(error("'empty.bin', ''") == too_many);
		db.con.Query("ROLLBACK");
	}
	SECTION("in one statement, too") {
		CHECK(error("'f' || i, CASE i WHEN 0 THEN repeat('x', 268435456) ELSE '' END FROM range(2) t(i)") == too_many);
	}
	SECTION("of many, what each needs besides its bytes counts") {
		db.Do("BEGIN");
		db.Stage("fits.bin", "repeat('x', 268435456 - 8192)");
		db.Stage("empty.bin", "''");
		CHECK(error("'more.bin', repeat('x', 8192)") == too_many);
		db.con.Query("ROLLBACK");
	}
	const auto alone = db.con.Query("INSERT INTO jw.uploads (issue_key, filename, content) SELECT 'DEV-4', 'more.bin', "
	                                "repeat('x', 268435456 + 1)");
	REQUIRE(alone->HasError());
	CHECK(alone->GetErrorObject().RawMessage() ==
	      "INSERT uploads: 'more.bin' has 268435457 bytes; a transaction holds at most 256 MB, so this file cannot be "
	      "uploaded from here");
	CHECK(db.Made() == "");
}

TEST_CASE("forty files of 5 MB are held once", "[commit][uploads][memory]") {
	UploadDb db(true); // the proxy is a part of this process
	const auto insert = [&](const string &from) {
		db.Do(
		    "INSERT INTO jw.uploads (issue_key, filename, content) SELECT 'DEV-4', 'f' || i || '.bin', repeat(chr(65 + "
		    "i::INTEGER % 26), 5000000) FROM " +
		    from);
	};
	insert("range(100, 101) t(i)"); // what is there anyway, once
	Peak::Reset();
	const auto before = Peak::Now();
	REQUIRE(before > 0); // else nothing is measured
	db.Do("BEGIN");
	SECTION("a statement for each") {
		for (int i = 0; i < 40; i++) {
			insert("range(" + std::to_string(i) + ", " + std::to_string(i + 1) + ") t(i)");
		}
		CHECK(Peak::Now() - before > 150);
		CHECK((Peak::Now() - before < 280 || !MEMORY_COUNTS)); // 200 MB of them
	}
	SECTION("in one statement: once more while DuckDB hands them over") {
		insert("range(40) t(i)");
		CHECK(Peak::Now() - before > 150);
		CHECK((Peak::Now() - before < 480 || !MEMORY_COUNTS));
	}
	Peak::Reset();
	const auto staged = Peak::Now();
	CHECK(db.Commit() == "");
	CHECK((Peak::Now() - staged < 40 || !MEMORY_COUNTS)); // nothing is copied to be sent
	CHECK(db.Made("file") != "");
	CHECK(db.One("SELECT count(*) FROM (" + UploadDb::Files() + ") WHERE file LIKE 'DEV-4 f%.bin 5000000 %'") == "41");
}
