// Only one process renews a login at a time (docs/design/login.md, 6): the lock itself, and what a statement does while
// another process has it. Two real processes that meet: mock/e2e/test_login.py.
#include "jira_renewal_lock.hpp"
#include "login_db.hpp"

#include <catch2/generators/catch_generators.hpp>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

using Catch::Matchers::StartsWith;
using std::chrono::milliseconds;
using std::chrono::seconds;
using std::chrono::steady_clock;
using State = RenewalLock::State;

namespace {

constexpr const char *COUNT = "SELECT count(*) > 50 FROM j.issues";
const auto NOBODY_STOPS = [] {
	return false;
};

//! One try.
State Try(const string &secret_file) {
	return RenewalLock(secret_file, steady_clock::now(), NOBODY_STOPS).Now();
}

struct LockFolder : SecretFolder {
	const string secret = (path / "me.duckdb_secret").string();
	const std::filesystem::path lock = secret + ".lock";
};

//! A login whose access token has ended at the site, and a catalog of it.
struct Ended : LoginDb {
	LoginRecord login;
	const string file = (folder->path / "acme.duckdb_secret").string();

	Ended() {
		Create();
		login = SignIn();
		Do("ATTACH '' AS j (TYPE jira, SECRET acme)");
		EndTokens(1);
		*token_requests = 0;
	}
	LoginTokens InFile() {
		return Stored()->Look().login.tokens;
	}
};

} // namespace

TEST_CASE("one has the lock, the others do not", "[renewallock]") {
	LockFolder folder;
#ifndef _WIN32
	const auto mask = umask(0);
#endif
	{
		const RenewalLock lock(folder.secret, steady_clock::now(), NOBODY_STOPS);
		CHECK(lock.Now() == State::HELD);
		CHECK(Try(folder.secret) == State::BUSY);
		CHECK(Try(folder.secret) == State::BUSY); // the one before has not let go of ours
		CHECK(Try((folder.path / "other.duckdb_secret").string()) == State::HELD);
	}
#ifndef _WIN32
	umask(mask);
	CHECK((std::filesystem::status(folder.lock).permissions() & std::filesystem::perms::all) ==
	      (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));
#endif
	CHECK(Try(folder.secret) == State::HELD);
	REQUIRE(std::filesystem::exists(folder.lock)); // it stays: who removes it could let two in
	CHECK(std::filesystem::file_size(folder.lock) == 0);
	CHECK(folder.Files() == 0); // DuckDB takes it for no secret
}

TEST_CASE("the wait for the lock", "[renewallock]") {
	LockFolder folder;
	auto lock = make_uniq<RenewalLock>(folder.secret, steady_clock::now(), NOBODY_STOPS);
	REQUIRE(lock->Now() == State::HELD);
	SECTION("until it is free") {
		std::atomic<int> asked {0};
		std::thread other([&] {
			while (asked < 3) { // it waits by now
				std::this_thread::yield();
			}
			lock.reset();
		});
		const RenewalLock ours(folder.secret, steady_clock::now() + seconds(60), [&] {
			asked++;
			return false;
		});
		other.join();
		CHECK(ours.Now() == State::HELD);
	}
	SECTION("until the time is up") {
		const auto until = steady_clock::now() + milliseconds(50);
		CHECK(RenewalLock(folder.secret, until, NOBODY_STOPS).Now() == State::BUSY);
		CHECK(steady_clock::now() >= until);
	}
	SECTION("until the statement is stopped") {
		int asked = 0;
		CHECK(RenewalLock(folder.secret, steady_clock::time_point::max(), [&] { return ++asked == 3; }).Now() ==
		      State::BUSY);
		CHECK(asked == 3);
	}
}

TEST_CASE("where no lock can be had", "[renewallock]") {
	LockFolder folder;
	SECTION("a secret in memory") {
		CHECK(Try("") == State::NOT_POSSIBLE);
	}
	SECTION("no folder") {
		CHECK(Try((folder.path / "gone" / "me.duckdb_secret").string()) == State::NOT_POSSIBLE);
	}
	SECTION("a folder has its name") {
		std::filesystem::create_directory(folder.lock);
		CHECK(Try(folder.secret) == State::NOT_POSSIBLE);
		CHECK(std::filesystem::is_directory(folder.lock));
	}
#ifndef _WIN32
	SECTION("a folder that cannot be written") {
		if (!folder.CanBeLocked()) {
			SKIP("the rights of a folder stop nobody here");
		}
		folder.MayWrite(false);
		CHECK(Try(folder.secret) == State::NOT_POSSIBLE);
	}
	SECTION("a symbolic link is not followed") {
		const auto target = folder.path / "target";
		std::filesystem::create_symlink(target, folder.lock);
		CHECK(Try(folder.secret) == State::NOT_POSSIBLE);
		CHECK_FALSE(std::filesystem::exists(target)); // nor is anything made there
		std::ofstream(target.string()) << "a database";
		CHECK(Try(folder.secret) == State::NOT_POSSIBLE);
		CHECK(std::filesystem::file_size(target) == 10);
	}
	SECTION("a pipe does not stop us") {
		REQUIRE(mkfifo(folder.lock.c_str(), 0600) == 0);
		CHECK(Try(folder.secret) == State::NOT_POSSIBLE);
	}
#endif
}

#ifndef _WIN32
namespace {
constexpr const char *HOLDER = "a process that holds the lock until it is killed";
constexpr const char *LOCKED_FILE = "JIRA_TEST_LOCKED_FILE";
} // namespace

TEST_CASE(HOLDER, "[.holder]") {
	const auto file = std::getenv(LOCKED_FILE);
	REQUIRE(file);
	alarm(300);
	const RenewalLock lock(file, steady_clock::now(), NOBODY_STOPS);
	// a program that it starts, as jira_login starts a browser: it reads our input until that ends
	int started[2]; // closed by its exec: until then it has a copy of the lock
	REQUIRE(pipe(started) == 0);
	for (const int fd : started) {
		REQUIRE(fcntl(fd, F_SETFD, FD_CLOEXEC) == 0);
	}
	const auto child = fork();
	if (child == 0) {
		execlp("cat", "cat", static_cast<char *>(nullptr));
		_exit(127);
	}
	close(started[1]);
	char nothing;
	CHECK(read(started[0], &nothing, 1) == 0);
	const char byte = lock.Now() == State::HELD && child > 0 ? 'y' : 'n';
	if (write(3, &byte, 1) == 1) {
		pause();
	}
	_exit(1);
}

TEST_CASE("a killed process leaves no lock, though a program that it started lives on", "[renewallock][processes]") {
	LockFolder folder;
	int input[2], ready[2];
	REQUIRE(pipe(input) == 0);
	REQUIRE(pipe(ready) == 0);
	setenv(LOCKED_FILE, folder.secret.c_str(), 1);
#ifdef __APPLE__
	char program[4096];
	uint32_t size = sizeof(program);
	REQUIRE(_NSGetExecutablePath(program, &size) == 0);
#else
	const char *program = "/proc/self/exe";
#endif
	const auto child = fork();
	if (child == 0) {
		const int out = fcntl(ready[1], F_DUPFD, 10), in = fcntl(input[0], F_DUPFD, 10);
		dup2(in, 0);
		dup2(out, 3);
		for (int fd = 4; fd < 100; fd++) {
			close(fd);
		}
		execl(program, program, HOLDER, static_cast<char *>(nullptr));
		_exit(127);
	}
	unsetenv(LOCKED_FILE);
	REQUIRE(child > 0);
	close(input[0]);
	close(ready[1]);
	char byte = 0;
	CHECK(read(ready[0], &byte, 1) == 1);
	CHECK(byte == 'y');
	CHECK(Try(folder.secret) == State::BUSY);
	kill(child, SIGKILL);
	int status = 0;
	REQUIRE(waitpid(child, &status, 0) == child);
	CHECK(WIFSIGNALED(status));
	CHECK(Try(folder.secret) == State::HELD);
	close(input[1]); // only now the program that it started ends
	close(ready[0]);
}
#endif

TEST_CASE("a statement waits while another process renews, and uses what that one got", "[renewallock][statement]") {
	Ended db;
	db.Control("/__mock/config", R"({"oauth": {"refresh_ends_access": true}})");
	const auto stored = db.Stored(); // the other process's
	auto lock = make_uniq<RenewalLock>(db.file, steady_clock::now(), NOBODY_STOPS);
	REQUIRE(lock->Now() == State::HELD);
	std::thread other;
	db.Watch([&](const string &, const string &path, Between::Fault &) {
		if (!other.joinable() && StringUtil::EndsWith(path, "/search/jql")) {
			other = std::thread([&] { // it is refused, and has to wait
				std::this_thread::sleep_for(milliseconds(300));
				const auto now = stored->Look().login;
				stored->Keep(now.login_id, RenewElsewhere(now.tokens.refresh_token),
				             [](const string &) { return true; });
				lock.reset();
			});
		}
		return false;
	});
	CHECK(db.One(COUNT) == "true");
	REQUIRE(other.joinable());
	other.join();
	CHECK(*db.token_requests == 0);
}

TEST_CASE("Ctrl-C while another process renews", "[renewallock][statement]") {
	Ended db;
	const RenewalLock lock(db.file, steady_clock::now(), NOBODY_STOPS);
	REQUIRE(lock.Now() == State::HELD);
	std::thread other;
	db.Watch([&](const string &, const string &path, Between::Fault &) {
		if (!other.joinable() && StringUtil::EndsWith(path, "/search/jql")) {
			other = std::thread([&] {
				std::this_thread::sleep_for(milliseconds(300));
				db.con.Interrupt();
			});
		}
		return false;
	});
	const auto result = db.con.Query("FROM j.issues");
	REQUIRE(other.joinable());
	other.join();
	CHECK(result->GetErrorType() == ExceptionType::INTERRUPT);
	CHECK(*db.token_requests == 0);
	CHECK(db.InFile().refresh_token == db.login.tokens.refresh_token);
}

TEST_CASE("another process holds the lock for too long: the statement goes on without", "[renewallock][statement]") {
	Ended db;
	const RenewalLock lock(db.file, steady_clock::now(), NOBODY_STOPS);
	REQUIRE(lock.Now() == State::HELD);
	const auto start = steady_clock::now();
	CHECK(db.One(COUNT) == "true");
	CHECK(steady_clock::now() - start >= RENEWAL_LOCK_WAIT);
	CHECK(*db.token_requests == 1);
	CHECK(db.InFile().refresh_token != db.login.tokens.refresh_token);
}

TEST_CASE("without a lock a login is renewed all the same", "[renewallock][statement]") {
	Ended db;
	std::filesystem::create_directory(db.file + ".lock");
	CHECK(db.One(COUNT) == "true");
	CHECK(*db.token_requests == 1);
	CHECK(db.InFile().refresh_token != db.login.tokens.refresh_token);
}

TEST_CASE("a token that is good needs no lock", "[renewallock][statement]") {
	LoginDb db;
	db.Create();
	db.SignIn();
	const RenewalLock lock((db.folder->path / "acme.duckdb_secret").string(), steady_clock::now(), NOBODY_STOPS);
	REQUIRE(lock.Now() == State::HELD);
	const auto start = steady_clock::now();
	db.Do("ATTACH '' AS j (TYPE jira, SECRET acme)");
	CHECK(db.One(COUNT) == "true");
	CHECK(steady_clock::now() - start < RENEWAL_LOCK_WAIT);
}

TEST_CASE("a login that is only in memory is not stored while another process renews", "[renewallock][statement]") {
	Ended db;
	if (!db.folder->CanBeLocked()) {
		SKIP("the rights of a folder stop nobody here");
	}
	db.Watch([&](const string &, const string &path, Between::Fault &) {
		if (path == TOKEN) {
			db.folder->MayWrite(false);
		}
		return false;
	});
	CHECK(db.One(COUNT) == "true");
	db.Watch(nullptr);
	db.folder->MayWrite(true);
	REQUIRE(db.InFile().refresh_token == db.login.tokens.refresh_token);
	{
		const RenewalLock lock(db.file, steady_clock::now(), NOBODY_STOPS);
		REQUIRE(lock.Now() == State::HELD);
		CHECK(db.One(COUNT) == "true"); // it has a good token
		CHECK(db.InFile().refresh_token == db.login.tokens.refresh_token);
	}
	CHECK(db.One(COUNT) == "true");
	CHECK(db.InFile().refresh_token != db.login.tokens.refresh_token);
	CHECK(*db.token_requests == 1);
}
