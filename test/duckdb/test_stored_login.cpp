// The stored login (docs/design/login.md, 2): what jira_login and each renewal write into the secret while statements
// run, on several threads and in several processes. The one rule: no login is lost, and no newer one is overwritten.
// Every test has a secret_directory of its own; the user's is never touched. Needs no mock.
#include "jira_stored_login.hpp"
#include "site_db.hpp"

#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/main/secret/secret_storage.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/planner/extension_callback.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb_compat.hpp"

#include <catch2/generators/catch_generators.hpp>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <thread>

#ifndef _WIN32
#include <csignal>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::EndsWith;
using Catch::Matchers::StartsWith;
using std::chrono::milliseconds;
using Kept = StoredLogin::Kept;

namespace {

constexpr const char *FILE_END = ".duckdb_secret";
const auto ALL_SENT = [](const string &) {
	return true;
};
const auto NONE_SENT = [](const string &) {
	return false;
};

//! A secret_directory.
struct Folder {
	std::filesystem::path path;
	bool is_mine = true;

	Folder() {
		static std::atomic<int> next {0};
		const auto name = "jira_login_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
		path = std::filesystem::temp_directory_path() / (name + "_" + std::to_string(next++));
		std::filesystem::create_directories(path);
	}
	//! Of another process.
	explicit Folder(const string &there) : path(there), is_mine(false) {
	}
	~Folder() {
		if (!is_mine) {
			return;
		}
		std::error_code ignored;
		std::filesystem::permissions(path, std::filesystem::perms::owner_all, ignored);
		std::filesystem::remove_all(path, ignored);
	}
	string File(const string &name = string("acme") + FILE_END) const {
		return (path / name).string();
	}
	string Bytes(const string &name = string("acme") + FILE_END) const {
		std::ifstream in(File(name), std::ios::binary);
		return in ? string(std::istreambuf_iterator<char>(in), {}) : "no file";
	}
	//! As another process would: the whole file at once.
	void Put(const string &bytes) const {
		{
			std::ofstream out(File("other"), std::ios::binary);
			out << bytes;
		}
		std::filesystem::permissions(File("other"),
		                             std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
		std::filesystem::rename(File("other"), File());
	}
	std::set<string> Files() const {
		std::set<string> names;
		for (auto &entry : std::filesystem::directory_iterator(path)) {
			names.insert(entry.path().filename().string());
		}
		return names;
	}
};

const std::set<string> ONLY_THE_SECRET = {string("acme") + FILE_END};

LoginRecord Login(const string &id, const string &tokens) {
	LoginRecord login;
	login.login_id = id;
	login.account_id = "account-1";
	login.cloud_id = "11111111-2222-3333-4444-555555555555";
	login.granted_scope = "read:jira-work read:jira-user";
	login.tokens = {"refresh-" + tokens, "access-" + tokens, 1800000000};
	return login;
}

LoginTokens Tokens(const string &tokens) {
	return Login("", tokens).tokens;
}

string Text(const LoginTokens &tokens) {
	return tokens.refresh_token + "|" + tokens.access_token + "|" + std::to_string(tokens.expires_at);
}

string Text(const LoginRecord &login) {
	return login.login_id + "|" + login.account_id + "|" + login.cloud_id + "|" + login.granted_scope + "|" +
	       Text(login.tokens);
}

string Text(const StoredLogin::Content &content) {
	return content.there ? Text(content.login) : "not there";
}

string Text(const StoredLogin::KeepResult &result) {
	switch (result.kept) {
	case Kept::STORED:
		return "STORED";
	case Kept::NEWER:
		return "NEWER " + Text(result.tokens);
	case Kept::REPLACED:
		return "REPLACED";
	case Kept::DROPPED:
		return "DROPPED";
	default:
		return "FAILED " + result.why;
	}
}

//! What package 5S will make of a CREATE SECRET, with or without the login in it.
unique_ptr<KeyValueSecret> SecretOf(const LoginRecord &login, const string &client_secret = "app-secret") {
	auto secret =
	    make_uniq<KeyValueSecret>(vector<string> {"acme.example.com"}, "jira", "oauth_authorization_code", "acme");
	secret->secret_map["site"] = Value("https://acme.example.com");
	secret->secret_map["client_id"] = Value("app");
	secret->secret_map["client_secret"] = Value(client_secret);
	secret->redact_keys = {"client_secret", "refresh_token", "access_token"};
	if (!login.login_id.empty()) {
		secret->secret_map["login_id"] = Value(login.login_id);
		secret->secret_map["account_id"] = Value(login.account_id);
		secret->secret_map["cloud_id"] = Value(login.cloud_id);
		secret->secret_map["granted_scope"] = Value(login.granted_scope);
		secret->secret_map["refresh_token"] = Value(login.tokens.refresh_token);
		secret->secret_map["access_token"] = Value(login.tokens.access_token);
		secret->secret_map["expires_at"] = Value::BIGINT(login.tokens.expires_at);
	}
	return secret;
}

//! Calls something at each moment of a write where a user's statement can come in between: after our transaction has
//! read DuckDB's copy (its snapshot is taken then), after the secret's file was read, and between our write and our
//! COMMIT. DuckDB holds no lock at these.
struct Moments {
	std::function<void(int)> at;   //!< on the thread that writes; the moments count from 1
	std::function<void()> removed; //!< a secret's file has just been deleted
	std::function<void()> opening; //!< a secret's file is about to be opened
	std::function<void()> moving;  //!< another file is about to become a secret's file
	int count = 0;
	bool committing = false;         //!< the moment is the one before our COMMIT
	std::function<void()> read_copy; //!< our transaction has read DuckDB's copy
	void Now() {
		if (at && !inside) {
			inside = true;
			at(++count);
			inside = false;
		}
	}

private:
	bool inside = false; // what the user does reads as well
};

//! DuckDB clones a secret for whoever reads its copy.
struct WatchedSecret : public KeyValueSecret {
	WatchedSecret(const KeyValueSecret &secret, Moments &moments_p) : KeyValueSecret(secret), moments(moments_p) {
	}
	unique_ptr<const BaseSecret> Clone() const override {
		if (moments.read_copy) {
			moments.read_copy();
		}
		moments.Now();
		return make_uniq<WatchedSecret>(*this, moments);
	}
	Moments &moments;
};

//! The local files; the moment is when a secret's file is closed after it was read.
class WatchedFiles : public LocalFileSystem {
public:
	explicit WatchedFiles(Moments &moments_p) : moments(moments_p) {
	}
	unique_ptr<FileHandle> OpenFile(const string &path, FileOpenFlags flags, optional_ptr<FileOpener> opener) override {
		if (moments.opening && StringUtil::EndsWith(path, FILE_END)) {
			moments.opening();
		}
		auto file = LocalFileSystem::OpenFile(path, flags, opener);
		if (!file || flags.OpenForWriting() || !StringUtil::EndsWith(path, FILE_END)) {
			return file;
		}
		return make_uniq<Watched>(*this, std::move(file));
	}
	bool TryRemoveFile(const string &path, optional_ptr<FileOpener> opener) override {
		const bool was_there = LocalFileSystem::TryRemoveFile(path, opener);
		if (was_there && moments.removed && StringUtil::EndsWith(path, FILE_END)) {
			moments.removed();
		}
		return was_there;
	}
	void MoveFile(const string &source, const string &target, optional_ptr<FileOpener> opener) override {
		if (moments.moving && StringUtil::EndsWith(target, FILE_END)) {
			moments.moving();
		}
		LocalFileSystem::MoveFile(source, target, opener);
	}
	using LocalFileSystem::Read;
	int64_t Read(FileHandle &handle, void *buffer, int64_t size) override {
		return LocalFileSystem::Read(Inner(handle), buffer, size);
	}
	int64_t GetFileSize(FileHandle &handle) override {
		return LocalFileSystem::GetFileSize(Inner(handle));
	}
	FileType GetFileType(FileHandle &handle) override {
		return LocalFileSystem::GetFileType(Inner(handle));
	}

private:
	struct Watched : public FileHandle {
		Watched(WatchedFiles &files_p, unique_ptr<FileHandle> inner_p)
		    : FileHandle(files_p, inner_p->path, inner_p->flags), files(files_p), inner(std::move(inner_p)) {
		}
		~Watched() override {
			inner.reset();
			files.moments.Now();
		}
		void Close() override {
			inner->Close();
		}
		WatchedFiles &files;
		unique_ptr<FileHandle> inner;
	};
	static FileHandle &Inner(FileHandle &handle) {
		const auto watched = dynamic_cast<Watched *>(&handle);
		return watched ? *watched->inner : handle;
	}
	Moments &moments;
};

//! One DuckDB, as one process would have it, on this secret_directory.
struct Process {
	unique_ptr<DuckDB> db;
	unique_ptr<Connection> connection;
	Connection &con;

	static unique_ptr<DuckDB> Open(const Folder &folder, Moments *moments) {
		DBConfig config;
		if (moments) {
			config.file_system = make_uniq<VirtualFileSystem>(make_uniq<WatchedFiles>(*moments));
		}
		config.SetOptionByName("allocator_background_threads", Value(true));
		config.SetOptionByName("secret_directory", Value(folder.path.string()));
		return make_uniq<DuckDB>(nullptr, &config);
	}
	explicit Process(const Folder &folder, Moments *moments = nullptr)
	    : db(Open(folder, moments)), connection(make_uniq<Connection>(*db)), con(*connection) {
		ExtensionLoader loader(*db->instance, "jira");
		RegisterSettings(loader);
		RegisterSecrets(loader);
	}
	void Do(const string &sql) {
		const auto result = con.Query(sql);
		INFO(sql);
		if (result->HasError()) {
			FAIL(result->GetError());
		}
	}
	//! CREATE OR REPLACE, in the transaction of the connection if there is one.
	static void Create(Connection &con, bool in_file, unique_ptr<KeyValueSecret> secret) {
		In(con, [&](ClientContext &context) {
			SecretManager::Get(context).RegisterSecret(CatalogTransaction::GetSystemCatalogTransaction(context),
			                                           std::move(secret), OnCreateConflict::REPLACE_ON_CONFLICT,
			                                           in_file ? SecretPersistType::PERSISTENT
			                                                   : SecretPersistType::TEMPORARY);
		});
	}
	void Create(bool in_file, const LoginRecord &login, const string &client_secret = "app-secret") {
		Create(con, in_file, SecretOf(login, client_secret));
	}
	std::shared_ptr<StoredLogin> Stored(const string &name = "acme") {
		std::shared_ptr<StoredLogin> stored;
		In(con, [&](ClientContext &context) { stored = StoredLogin::Of(context, name); });
		return stored;
	}
	//! The tokens that a new connection sees in DuckDB's copy.
	string Copy(const char *member = "refresh_token") {
		Connection other(*db);
		string found = "no secret";
		In(other, [&](ClientContext &context) {
			const auto entry = SecretManager::Get(context).GetSecretByName(
			    CatalogTransaction::GetSystemCatalogTransaction(context), "acme");
			if (entry) {
				Value value;
				found = dynamic_cast<const KeyValueSecret &>(*entry->secret).TryGetValue(member, value)
				            ? value.ToString()
				            : "nothing";
			}
		});
		return found;
	}
};

//! What the next process reads.
string Next(const Folder &folder, const char *member = "refresh_token") {
	return Process(folder).Copy(member);
}

#ifndef _WIN32
//! No file of this process may grow beyond `bytes`: DuckDB can delete and create files, but not fill them. Nothing may
//! be printed meanwhile.
class FileLimit {
public:
	explicit FileLimit(size_t bytes) : handler(std::signal(SIGXFSZ, SIG_IGN)) {
		getrlimit(RLIMIT_FSIZE, &before);
		auto limit = before;
		limit.rlim_cur = static_cast<rlim_t>(bytes);
		setrlimit(RLIMIT_FSIZE, &limit);
	}
	~FileLimit() {
		Lift();
		std::signal(SIGXFSZ, handler);
	}
	void Lift() {
		setrlimit(RLIMIT_FSIZE, &before);
	}

private:
	rlimit before {};
	void (*handler)(int);
};
#endif

//! Calls something on the thread of a COMMIT, in the middle of it: where the Jira catalog sends the changes.
struct CommitHook : public StorageExtensionInfo {
	std::function<void()> in_commit;
	optional_ptr<AttachedDatabase> database;
};

class HookedTransactions : public DuckTransactionManager {
public:
	HookedTransactions(AttachedDatabase &db, CommitHook &hook_p) : DuckTransactionManager(db), hook(hook_p) {
		hook.database = &db;
	}
	ErrorData CommitTransaction(ClientContext &context, Transaction &transaction) override {
		if (hook.in_commit) {
			hook.in_commit();
		}
		return DuckTransactionManager::CommitTransaction(context, transaction);
	}

private:
	CommitHook &hook;
};

shared_ptr<CommitHook> AttachHooked(Process &process) {
	auto hook = make_shared_ptr<CommitHook>();
	auto extension = make_shared_ptr<StorageExtension>();
	extension->attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
	                       AttachInfo &info, duckdb::AttachOptions &) -> unique_ptr<Catalog> {
		info.path = ":memory:";
		return make_uniq<DuckCatalog>(db);
	};
	extension->create_transaction_manager = [](optional_ptr<StorageExtensionInfo> info, AttachedDatabase &db,
	                                           Catalog &) -> unique_ptr<TransactionManager> {
		return make_uniq<HookedTransactions>(db, static_cast<CommitHook &>(*info));
	};
	extension->storage_info = hook;
	duckdb_compat::RegisterStorageExtension(DBConfig::GetConfig(*process.db->instance), "hooked", extension);
	process.Do("ATTACH '' AS hooked (TYPE hooked)");
	return hook;
}

//! Adds the moment between our write and our COMMIT. The databases of a transaction are committed in the opposite order
//! of their first use: so ours also uses the hooked one, after it has read the secret.
void WatchCommits(Process &process, Moments &moments) {
	struct Opened : public ExtensionCallback {
		void OnConnectionOpened(ClientContext &context) override {
			last = context.shared_from_this();
		}
		weak_ptr<ClientContext> last;
	};
	const auto hook = AttachHooked(process);
	const auto opened = make_shared_ptr<Opened>();
	ExtensionCallback::Register(DBConfig::GetConfig(*process.db->instance), opened);
	moments.read_copy = [&moments, hook, opened] {
		const auto context = opened->last.lock();
		if (moments.at && context && context->transaction.HasActiveTransaction()) {
			context->transaction.ActiveTransaction().GetTransaction(*hook->database);
		}
	};
	hook->in_commit = [&moments] {
		moments.committing = true;
		moments.Now();
		moments.committing = false;
	};
}

//! A table function of 4 streams: each step keeps a login from a thread that DuckDB does not know.
struct KeepScanBind : public TableFunctionData {
	std::shared_ptr<StoredLogin> stored;
};
struct KeepScanState : public GlobalTableFunctionState {
	std::atomic<int> next {0};
	std::mutex one_renewal; // as TokenStore: one at a time for each login
	idx_t MaxThreads() const override {
		return 4;
	}
};
constexpr int STEPS = 200;

unique_ptr<FunctionData> BindKeepScan(ClientContext &context, TableFunctionBindInput &, vector<LogicalType> &types,
                                      duckdb_compat::BindNames &names) {
	auto bind = make_uniq<KeepScanBind>();
	bind->stored = StoredLogin::Of(context, "acme");
	types = {LogicalType::VARCHAR};
	duckdb_compat::AssignBindNames(names, {"kept"});
	return std::move(bind);
}
unique_ptr<GlobalTableFunctionState> StartKeepScan(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<KeepScanState>();
}
void KeepScan(ClientContext &, TableFunctionInput &input, DataChunk &out) {
	auto &stored = *input.bind_data->Cast<KeepScanBind>().stored;
	auto &state = input.global_state->Cast<KeepScanState>();
	const auto step = state.next++;
	if (step >= STEPS) {
		duckdb_compat::SetChildCardinality(out, 0);
		return;
	}
	string result;
	std::thread([&] {
		std::lock_guard<std::mutex> guard(state.one_renewal);
		const auto tokens = Tokens(std::to_string(step));
		result = Text(stored.Keep("login-1", tokens, ALL_SENT));
		const auto now = Text(stored.Look().login.tokens);
		if (now != Text(tokens)) {
			result += ", but then there is " + now;
		}
	}).join();
	out.data[0].SetValue(0, Value(result));
	duckdb_compat::SetChildCardinality(out, 1);
}

//! What a user's program can do to its own secret while a login is kept.
//!
//! The user's statement can fail with a conflict, and has to be repeated. Can it go on like that? Only between our
//! write and our COMMIT, see "a DROP SECRET fails while our write is not committed": then each try fails at once, so
//! counting tries says nothing, and this repeats for a time. A login is written about once an hour, within about a
//! millisecond. The pause between our writes is far shorter than that, but it is there.
void WhileKept(Process &process, const std::function<void(Connection &)> &user) {
	const auto stored = process.Stored();
	std::atomic<bool> started {false};
	std::vector<std::thread> threads;
	std::atomic<bool> ended {false};
	threads.emplace_back([&] {
		int after_the_user = 0; // it must notice what the user did, and stop by itself
		for (int i = 0;; i++) {
			const auto kept = stored->Keep("login-1", Tokens("renewed-" + std::to_string(i)), ALL_SENT).kept;
			started = true;
			if (kept != Kept::STORED && kept != Kept::FAILED) {
				break;
			}
			after_the_user += ended;
			if (after_the_user > 1000) {
				break;
			}
			std::this_thread::sleep_for(milliseconds(5));
		}
	});
	while (!started) {
		std::this_thread::yield();
	}
	Connection con(*process.db);
	bool done = false;
	std::map<string, int> errors;
	const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
	while (!done && std::chrono::steady_clock::now() < end) {
		try { // a conflict with our write is the user's to repeat
			user(con);
			done = true;
		} catch (std::exception &error) {
			errors[ErrorData(error).RawMessage()]++;
			std::this_thread::sleep_for(milliseconds(1));
		}
	}
	ended = true;
	threads[0].join();
	for (auto &error : errors) {
		UNSCOPED_INFO(error.second << " times: " << error.first);
	}
	REQUIRE(done);
}

} // namespace

TEST_CASE("a login is kept while a scan runs", "[stored]") {
	const bool in_file = GENERATE(false, true);
	CAPTURE(in_file);
	Folder folder;
	Process process(folder);
	process.Create(in_file, Login("login-1", "first"));
	CHECK(process.Stored()->Storage() == (in_file ? "local_file" : "memory"));
	ExtensionLoader loader(*process.db->instance, "jira");
	loader.RegisterFunction(TableFunction("keep_scan", {}, KeepScan, BindKeepScan, StartKeepScan));

	const auto rows = process.con.Query("SELECT kept, count(*) FROM keep_scan() GROUP BY ALL");
	if (rows->HasError()) {
		FAIL(rows->GetError());
	}
	const auto found = duckdb_compat::FetchRows(*rows);
	REQUIRE(found.size() == 1);
	CHECK(found[0][0].ToString() == "STORED");
	CHECK(found[0][1].ToString() == std::to_string(STEPS));

	const auto now = process.Stored()->Look();
	CHECK_THAT(now.login.tokens.refresh_token, StartsWith("refresh-"));
	CHECK(now.login.tokens.refresh_token != "refresh-first");
	CHECK(process.Copy() == now.login.tokens.refresh_token);
	CHECK(Next(folder) == (in_file ? now.login.tokens.refresh_token : "no secret"));
	CHECK(folder.Files() == (in_file ? ONLY_THE_SECRET : std::set<string> {}));
}

TEST_CASE("a login is kept inside the COMMIT of another transaction", "[stored]") {
	const bool in_file = GENERATE(false, true), foreign_thread = GENERATE(false, true);
	CAPTURE(in_file, foreign_thread);
	Folder folder;
	Process process(folder);
	process.Create(in_file, Login("login-1", "first"));
	const auto stored = process.Stored();
	const auto hook = AttachHooked(process);
	process.Do("CREATE TABLE hooked.t (i INTEGER)");
	string kept;
	hook->in_commit = [&] {
		const auto keep = [&] {
			kept = Text(stored->Keep("login-1", Tokens("second"), ALL_SENT));
		};
		foreign_thread ? std::thread(keep).join() : keep();
	};
	process.Do("BEGIN");
	process.Do("INSERT INTO hooked.t VALUES (1)");
	CHECK(kept.empty());
	process.Do("COMMIT");
	hook->in_commit = nullptr;
	CHECK(kept == "STORED");
	CHECK(Text(stored->Look()) == Text(Login("login-1", "second")));
	CHECK(process.Copy() == "refresh-second");
	CHECK(Next(folder) == (in_file ? "refresh-second" : "no secret"));
}

TEST_CASE("what is stored is all of the secret with the new tokens", "[stored]") {
	const bool in_file = GENERATE(false, true);
	CAPTURE(in_file);
	Folder folder;
	Process process(folder);
	process.Create(in_file, Login("login-1", "first"));
	const auto stored = process.Stored();
	const auto before = stored->Look();
	CHECK(Text(before) == Text(Login("login-1", "first")));
	CHECK(!before.options.empty());

	CHECK(Text(stored->Keep("login-1", Tokens("second"), ALL_SENT)) == "STORED");
	const auto after = stored->Look();
	CHECK(Text(after) == Text(Login("login-1", "second")));
	CHECK(after.options == before.options);
	CHECK(process.Copy("client_secret") == "app-secret");

	// an answer without a new refresh token does not take the old one away
	auto access_only = Tokens("third");
	access_only.refresh_token.clear();
	CHECK(Text(stored->Keep("login-1", access_only, ALL_SENT)) == "STORED");
	CHECK(stored->Look().login.tokens.refresh_token == "refresh-second");
	CHECK(stored->Look().login.tokens.access_token == "access-third");

	process.Create(in_file, Login("login-1", "third"), "another app-secret");
	CHECK(stored->Look().options != before.options);
}

TEST_CASE("another process's newer token is taken, an older one is replaced", "[stored]") {
	Folder folder;
	Process first(folder);
	first.Create(true, Login("login-1", "one"));
	Process second(folder);
	const auto mine = first.Stored(), other = second.Stored();
	const auto old = folder.Bytes();
	const std::set<string> sent = {"refresh-one"};
	const auto sent_here = [&](const string &token) {
		return sent.count(token) > 0;
	};
	REQUIRE(Text(other->Keep("login-1", Tokens("theirs"), sent_here)) == "STORED");
	CHECK(Text(mine->Look()) == Text(Login("login-1", "theirs")));
	CHECK(first.Copy() == "refresh-one"); // DuckDB does not read a file again

	const auto bytes = folder.Bytes();
	CHECK(Text(mine->Keep("login-1", Tokens("mine"), sent_here)) == "NEWER " + Text(Tokens("theirs")));
	CHECK(folder.Bytes() == bytes);

	// somebody wrote back what he had read before
	REQUIRE(Text(mine->Keep("login-1", Tokens("mine"), ALL_SENT)) == "STORED");
	folder.Put(old);
	CHECK(Text(mine->Keep("login-1", Tokens("mine"), sent_here)) == "STORED");
	CHECK(Next(folder) == "refresh-mine");
	// and what is stored already is not somebody else's
	CHECK(Text(mine->Keep("login-1", Tokens("mine"), NONE_SENT)) == "STORED");
	CHECK(folder.Files() == ONLY_THE_SECRET);
}

TEST_CASE("what another process writes right before we do stays", "[stored]") {
	const string change = GENERATE("renewed", "replaced", "dropped");
	CAPTURE(change);
	Folder folder, theirs;
	Process process(folder);
	process.Create(true, Login("login-1", "one"));
	Process(theirs).Create(true, change == "renewed" ? Login("login-1", "theirs") : LoginRecord());
	const auto bytes = theirs.Bytes();
	// asked after the file was read, and before it is written
	const auto result = process.Stored()->Keep("login-1", Tokens("mine"), [&](const string &token) {
		if (token != "refresh-one") {
			return false;
		}
		change == "dropped" ? (void)std::filesystem::remove(folder.File()) : folder.Put(bytes);
		return true;
	});
	CHECK(Text(result) == (change == "renewed"    ? "NEWER " + Text(Tokens("theirs"))
	                       : change == "replaced" ? "REPLACED"
	                                              : "DROPPED"));
	CHECK(folder.Bytes() == (change == "dropped" ? "no file" : bytes));
	CHECK(folder.Files() == (change == "dropped" ? std::set<string> {} : ONLY_THE_SECRET));
}

TEST_CASE("nothing is written into a secret with another login, or none", "[stored]") {
	const bool in_file = GENERATE(false, true);
	const string now = GENERATE("login-2", "");
	CAPTURE(in_file, now);
	Folder folder;
	Process process(folder);
	process.Create(in_file, Login("login-1", "first"));
	const auto stored = process.Stored();
	process.Create(in_file, Login(now, "users"), "users app");
	const auto bytes = folder.Bytes();
	CHECK(Text(stored->Keep("login-1", Tokens("second"), ALL_SENT)) == "REPLACED");
	CHECK(Text(stored->Keep("", Tokens("second"), ALL_SENT)) == "REPLACED");
	CHECK(folder.Bytes() == bytes);
	CHECK(process.Copy("client_secret") == "users app");
}

TEST_CASE("the user's replacement in an open transaction stays", "[stored]") {
	Folder folder;
	Process process(folder);
	process.Create(true, Login("login-1", "first"));
	const auto stored = process.Stored();
	process.Do("BEGIN");
	process.Create(true, LoginRecord(), "users app");
	const auto bytes = folder.Bytes();
	CHECK(Text(stored->Keep("login-1", Tokens("second"), ALL_SENT)) == "REPLACED");
	CHECK(folder.Bytes() == bytes);
	process.Do("COMMIT");
	CHECK(Text(stored->Keep("login-1", Tokens("second"), ALL_SENT)) == "REPLACED");
	CHECK(process.Copy("client_secret") == "users app");
	CHECK(Next(folder, "client_secret") == "users app");
}

TEST_CASE("in memory, an open transaction of the user only puts the login off", "[stored]") {
	Folder folder;
	Process process(folder);
	process.Create(false, Login("login-1", "first"));
	const auto stored = process.Stored();
	process.Do("BEGIN");
	process.Create(false, LoginRecord(), "users app");
	CHECK_THAT(Text(stored->Keep("login-1", Tokens("second"), ALL_SENT)),
	           StartsWith("FAILED ") && ContainsSubstring("conflict"));
	const bool commits = GENERATE(false, true);
	process.Do(commits ? "COMMIT" : "ROLLBACK");
	CHECK(Text(stored->Keep("login-1", Tokens("second"), ALL_SENT)) == (commits ? "REPLACED" : "STORED"));
	CHECK(process.Copy() == (commits ? "nothing" : "refresh-second"));
}

TEST_CASE("a dropped secret does not come back", "[stored]") {
	const bool in_file = GENERATE(false, true), by_another_process = GENERATE(false, true);
	if (by_another_process && !in_file) {
		return;
	}
	CAPTURE(in_file, by_another_process);
	Folder folder;
	Process process(folder);
	process.Create(in_file, Login("login-1", "first"));
	const auto stored = process.Stored();
	if (by_another_process) {
		Process(folder).Do("DROP SECRET acme");
	} else {
		process.Do("DROP SECRET acme");
	}
	CHECK(Text(stored->Look()) == "not there");
	CHECK(Text(stored->Keep("login-1", Tokens("second"), ALL_SENT)) == "DROPPED");
	CHECK(folder.Files().empty());
	CHECK(Next(folder) == "no secret");
}

TEST_CASE("an older version that covers the user's replacement is taken away again", "[stored]") {
	// The moment between our last look at the file and our write is too short to hit. Here somebody puts the file back.
	Folder folder;
	Process process(folder);
	process.Create(true, Login("login-1", "first"));
	const auto stored = process.Stored();
	const auto old = folder.Bytes();
	process.Do("BEGIN");
	process.Create(true, LoginRecord(), "users app");
	folder.Put(old);
	CHECK_THAT(Text(stored->Keep("login-1", Tokens("second"), ALL_SENT)),
	           StartsWith("FAILED ") && ContainsSubstring("conflict"));
	CHECK(folder.Bytes() == old); // 2.0.1 writes the file before it finds the conflict
	CHECK(folder.Files() == ONLY_THE_SECRET);
	process.Do("COMMIT");
	CHECK(Text(stored->Keep("login-1", Tokens("second"), ALL_SENT)) == "REPLACED");
	CHECK(Next(folder, "client_secret") == "users app");
	CHECK(Next(folder) == "nothing");
	CHECK(folder.Files() == ONLY_THE_SECRET);
}

// The user's transaction begins at one moment of our write and commits at another, or only after it: all pairs of
// moments, one after the other. Whatever we do then, what the user did stays, in memory and in the file. With the
// replacement that is rolled back our write fails first, and then the DROP comes in while we put the file back.
TEST_CASE("the user's change stays, whatever the order of its steps and ours", "[stored][order]") {
	const string ours = GENERATE("Keep", "SignIn", "TakeOver"),
	             users = GENERATE("drop", "replace", "replace, ROLLBACK, drop");
	const bool dropped = users != "replace";
	const bool in_file = GENERATE(false, true);
	if (ours == "TakeOver" && !in_file) {
		return; // does nothing
	}
	int orders = 0, conflicts = 0;
	// The first round is undisturbed and counts the moments of one try. There are more only after the user has come in
	// between, for our next tries: the user can commit there, but begins before.
	for (int begin = 0, of_one_try = 0; begin <= of_one_try; begin++) {
		for (int commit = begin, last = begin; commit <= last; commit++) { // the last one: only after our write
			Folder folder;
			Moments moments;
			Process process(folder, &moments);
			WatchCommits(process, moments);
			process.Create(in_file, Login("login-1", "first"));
			Process::Create(process.con, in_file,
			                make_uniq<WatchedSecret>(*SecretOf(Login("login-1", "first")), moments));
			if (ours == "TakeOver") { // there is something to take over
				Folder theirs;
				Process(theirs).Create(true, Login("login-2", "theirs"));
				folder.Put(theirs.Bytes());
			}
			const auto stored = process.Stored();
			const auto before = stored->Look();
			Connection user(*process.db);
			string error;
			const auto change = [&](bool drop) {
				try {
					if (drop) {
						const auto result = user.Query("DROP SECRET acme");
						if (result->HasError()) {
							result->ThrowError();
						}
					} else {
						Process::Create(user, in_file, SecretOf(LoginRecord(), "users app"));
					}
					return true;
				} catch (std::exception &failed) {
					error = ErrorData(failed).RawMessage();
					return false;
				}
			};
			bool done = false;
			const auto finish = [&] {
				if (!user.HasActiveTransaction()) {
					return;
				}
				if (users == "replace, ROLLBACK, drop") {
					user.Rollback();
					done = change(true);
				} else if (done) {
					user.Commit();
				} else {
					user.Rollback();
				}
			};
			moments.at = [&](int moment) {
				if (moment == begin) {
					user.BeginTransaction();
					done = change(users == "drop");
				}
				if (moment == commit) {
					finish();
				}
			};
			const auto write = [&](StoredLogin &to) -> string {
				try {
					if (ours == "Keep") {
						return Text(to.Keep("login-1", Tokens("second"), ALL_SENT));
					}
					ours == "SignIn" ? to.SignIn(before, Login("login-3", "second")) : to.TakeOver();
					return "written";
				} catch (std::exception &failed) {
					return ErrorData(failed).RawMessage();
				}
			};
			const auto result = write(*stored);
			moments.at = nullptr;
			if (begin == 0) {
				of_one_try = moments.count;
			} else {
				last = std::max(last, moments.count + 1);
			}
			CAPTURE(ours, users, in_file, begin, commit, moments.count, result, error);
			// The last moment is our last look, which does not see a commit from then on. The next call has to.
			if (commit >= moments.count && StringUtil::Contains(result, "conflict")) {
				finish();
				write(dropped ? *stored : *process.Stored());
			}
			finish();
			if (!done) { // a conflict with our write, or our write was over before: the user's to repeat
				INFO("the user repeats");
				REQUIRE(change(dropped));
			}
			orders++;
			conflicts += StringUtil::Contains(result, "conflict");
			CHECK(process.Copy("client_secret") == (dropped ? "no secret" : "users app"));
			CHECK(process.Copy() == (dropped ? "no secret" : "nothing"));
			if (in_file) {
				CHECK(folder.Files() == (dropped ? std::set<string> {} : ONLY_THE_SECRET));
				CHECK(Next(folder, "client_secret") == (dropped ? "no secret" : "users app"));
			}
		}
	}
	CAPTURE(ours, users, in_file, orders, conflicts);
	CHECK(orders > 3); // the moments were found
	// and in some orders both write; not on 1.5, if the user's statement has already changed or removed the file
#if !DATAZOO_HTTP_DUCKDB_2
	if (!in_file)
#endif
		CHECK(conflicts > 0);
}

TEST_CASE("a DROP SECRET fails while our write is not committed, and works right after", "[stored][order]") {
	const bool in_file = GENERATE(false, true);
	CAPTURE(in_file);
	Folder folder;
	Moments moments;
	Process process(folder, &moments);
	WatchCommits(process, moments);
	Process::Create(process.con, in_file, make_uniq<WatchedSecret>(*SecretOf(Login("login-1", "first")), moments));
	const auto stored = process.Stored();
	Connection user(*process.db);
	int refused = 0, tried = 0;
	// Nothing waits here: if this thread stands still at this moment, any number of tries fails.
	moments.at = [&](int) {
		if (!moments.committing) {
			return;
		}
		for (; tried < 1000; tried++) {
			const auto result = user.Query("DROP SECRET acme");
			refused += result->HasError() && StringUtil::Contains(result->GetError(), "write-write conflict");
		}
	};
	const auto kept = Text(stored->Keep("login-1", Tokens("second"), ALL_SENT));
	moments.at = nullptr;
	CHECK(kept == "STORED");
	CHECK(tried == 1000);
	CHECK(refused == 1000);
	CHECK(process.Copy() == "refresh-second");
	process.Do("DROP SECRET acme");
	CHECK(Text(stored->Keep("login-1", Tokens("third"), ALL_SENT)) == "DROPPED");
	CHECK(process.Copy() == "no secret");
	CHECK(folder.Files().empty());
}

TEST_CASE("after a ROLLBACK of the user, another process's login is still taken over", "[stored][order]") {
	const string users = GENERATE("drop", "replace");
	for (int begin = 1; begin <= 4; begin++) {
		CAPTURE(users, begin);
		Folder folder, theirs;
		Moments moments;
		Process process(folder, &moments);
		Process::Create(process.con, true, make_uniq<WatchedSecret>(*SecretOf(Login("login-1", "first")), moments));
		Process(theirs).Create(true, Login("login-2", "theirs"));
		folder.Put(theirs.Bytes());
		const auto stored = process.Stored();
		Connection user(*process.db);
		moments.at = [&](int moment) {
			if (moment == begin) {
				user.BeginTransaction();
				if (users == "drop") {
					user.Query("DROP SECRET acme");
				} else {
					Process::Create(user, true, SecretOf(LoginRecord(), "users app"));
				}
			}
		};
		try {
			stored->TakeOver();
		} catch (std::exception &) {
		}
		moments.at = nullptr;
		if (user.HasActiveTransaction()) {
			user.Rollback();
		}
		const auto file = Next(folder); // DuckDB leaves here what the user's statement did, or it is theirs
		stored->TakeOver();
		CHECK(Next(folder) == file);
		CHECK(file != "refresh-first");
		if (file == "refresh-theirs") {
			CHECK(process.Copy("login_id") == "login-2");
		}
	}
}

TEST_CASE("the user replaces the secret at any moment of a renewal", "[stored][race]") {
	for (int round = 0; round < 40; round++) {
		CAPTURE(round);
		Folder folder;
		Process process(folder);
		process.Create(true, Login("login-1", "first"));
		WhileKept(process, [](Connection &con) { Process::Create(con, true, SecretOf(LoginRecord(), "users app")); });
		REQUIRE(process.Copy("client_secret") == "users app");
		REQUIRE(Next(folder, "client_secret") == "users app");
		REQUIRE(folder.Files() == ONLY_THE_SECRET);
	}
}

TEST_CASE("the user drops the secret at any moment of a renewal", "[stored][race]") {
	for (int round = 0; round < 40; round++) {
		CAPTURE(round);
		Folder folder;
		Process process(folder);
		process.Create(true, Login("login-1", "first"));
		WhileKept(process, [](Connection &con) {
			const auto result = con.Query("DROP SECRET acme");
			if (result->HasError()) {
				result->ThrowError();
			}
		});
		REQUIRE(process.Copy() == "no secret");
		REQUIRE(folder.Files().empty());
	}
}

TEST_CASE("many threads, statements and instances of one process write in turn", "[stored][race]") {
	Folder folder;
	Process process(folder), other(folder);
	process.Create(true, Login("login-1", "first"));
	other.Create(true, Login("login-1", "first"));
	std::atomic<int> failed {0};
	std::vector<std::thread> threads;
	for (int t = 0; t < 6; t++) {
		threads.emplace_back([&failed, t, stored = (t % 2 ? process : other).Stored()] {
			for (int i = 0; i < 50; i++) {
				const auto tokens = Tokens(std::to_string(t) + "-" + std::to_string(i));
				failed += stored->Keep("login-1", tokens, ALL_SENT).kept != Kept::STORED;
				failed += !stored->Look().there;
			}
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	CHECK(failed == 0);
	const auto last = process.Stored()->Look().login.tokens.refresh_token;
	CHECK_THAT(last, EndsWith("-49"));
	CHECK((process.Copy() == last || other.Copy() == last));
	CHECK(Next(folder) == last);
	CHECK(folder.Files() == ONLY_THE_SECRET);
}

TEST_CASE("signing in stores the login in one step", "[stored]") {
	const bool in_file = GENERATE(false, true);
	CAPTURE(in_file);
	Folder folder;
	Process process(folder);
	process.Create(in_file, LoginRecord());
	const auto stored = process.Stored();
	const auto before = stored->Look();
	CHECK(before.there);
	CHECK(before.login.login_id.empty());

	stored->SignIn(before, Login("login-1", "first"));
	CHECK(Text(stored->Look()) == Text(Login("login-1", "first")));
	CHECK(stored->Look().options == before.options);
	CHECK(process.Copy("login_id") == "login-1");
	CHECK(process.Copy("client_secret") == "app-secret");
	CHECK(Next(folder, "login_id") == (in_file ? "login-1" : "no secret"));

	// again, while the first login is renewed
	const auto again = stored->Look();
	REQUIRE(Text(stored->Keep("login-1", Tokens("second"), ALL_SENT)) == "STORED");
	stored->SignIn(again, Login("login-2", "third"));
	CHECK(Text(stored->Look()) == Text(Login("login-2", "third")));
}

TEST_CASE("a secret that changed during the login is not overwritten", "[stored]") {
	const bool in_file = GENERATE(false, true);
	const int change = GENERATE(0, 1, 2);
	CAPTURE(in_file, change);
	Folder folder;
	Process process(folder);
	process.Create(in_file, LoginRecord());
	const auto stored = process.Stored();
	const auto before = stored->Look();
	if (change == 0) {
		process.Create(in_file, LoginRecord(), "users app");
	} else if (change == 1) {
		stored->SignIn(before, Login("login-2", "faster"));
	} else {
		process.Do("DROP SECRET acme");
	}
	const auto bytes = folder.Bytes(), copy = process.Copy("client_secret");
	CHECK_THAT(ErrorOf(process.con, [&](ClientContext &) { stored->SignIn(before, Login("login-1", "first")); }),
	           Is("jira_login: secret 'acme' was changed during the login. Run it again"));
	CHECK(folder.Bytes() == bytes);
	CHECK(process.Copy("client_secret") == copy);
}

TEST_CASE("signing in works although another process has renewed or replaced the login before", "[stored]") {
	const bool replaced = GENERATE(false, true);
	Folder folder;
	Process process(folder);
	process.Create(true, Login("login-1", "first"));
	const auto stored = process.Stored();
	Process other(folder);
	if (replaced) { // before our login starts: DuckDB's copy here is old, the file counts
		other.Create(true, LoginRecord(), "users app");
	}
	const auto before = stored->Look();
	if (!replaced) {
		REQUIRE(Text(other.Stored()->Keep("login-1", Tokens("theirs"), ALL_SENT)) == "STORED");
	}
	stored->SignIn(before, Login("login-2", "mine"));
	CHECK(process.Copy() == "refresh-mine");
	CHECK(Next(folder) == "refresh-mine");
	CHECK(Next(folder, "client_secret") == (replaced ? "users app" : "app-secret"));
}

TEST_CASE("another process's login is taken over for the next statement", "[stored]") {
	Folder folder;
	Process process(folder);
	process.Create(true, Login("login-1", "first"));
	const auto stored = process.Stored();
	stored->TakeOver(); // nothing to do
	Process other(folder);
	const bool signed_in = GENERATE(true, false);
	other.Create(true, signed_in ? Login("login-2", "theirs") : LoginRecord(), "their app");
	const auto theirs = other.Stored()->Look();
	CHECK(process.Copy("client_secret") == "app-secret");
	stored->TakeOver();
	CHECK(process.Copy("client_secret") == "their app");
	CHECK(process.Copy() == (signed_in ? "refresh-theirs" : "nothing"));
	CHECK(Text(stored->Look()) == Text(theirs));
	CHECK(stored->Look().options == theirs.options);
	CHECK(Next(folder, "client_secret") == "their app");

	other.Do("DROP SECRET acme");
	stored->TakeOver();
	CHECK(folder.Files().empty());
}

TEST_CASE("a file that others can read is not trusted, and a broken one is an error", "[stored]") {
	Folder folder;
	Process process(folder);
	process.Create(true, Login("login-1", "first"));
	const auto stored = process.Stored();
	string error;
	SECTION("broken") {
		folder.Put(folder.Bytes().substr(0, 40));
		error = "acme.duckdb_secret";
	}
	SECTION("empty") {
		folder.Put("");
		error = "acme.duckdb_secret";
	}
#ifndef _WIN32
	SECTION("rights") {
		std::filesystem::permissions(folder.File(), std::filesystem::perms::others_read,
		                             std::filesystem::perm_options::add);
		error = "has incorrect permissions";
	}
#endif
	if (error.empty()) {
		return;
	}
	const auto bytes = folder.Bytes();
	CHECK_THAT(ErrorOf(process.con, [&](ClientContext &) { stored->Look(); }), ContainsSubstring(error));
	CHECK_THAT(Text(stored->Keep("login-1", Tokens("second"), ALL_SENT)),
	           StartsWith("FAILED ") && ContainsSubstring(error));
	CHECK(folder.Bytes() == bytes);
}

TEST_CASE("the name of a secret in other letters is the same file", "[stored]") {
	Folder folder;
	const string login = " (TYPE jira, SITE 'acme.example.com', EMAIL 'a@example.com', API_TOKEN 'x')";
	{
		Process process(folder);
		process.Do("CREATE PERSISTENT SECRET acme" + login);
		process.Do("CREATE OR REPLACE PERSISTENT SECRET ACME" + login); // 2.0 keeps the file and the new letters
	}
	Process process(folder);
	const auto stored = process.Stored("acme");
	const auto before = stored->Look();
	REQUIRE(before.there);
	stored->SignIn(before, Login("login-1", "first"));
	CHECK(Text(stored->Keep("login-1", Tokens("second"), ALL_SENT)) == "STORED");
	CHECK(Next(folder) == "refresh-second");
	CHECK(folder.Files() == ONLY_THE_SECRET);
}

TEST_CASE("a secret with a name that is no file name", "[stored]") {
	Folder folder;
	Process process(folder);
	const string name = "50% of acme";
	process.Do("CREATE PERSISTENT SECRET \"" + name +
	           "\" (TYPE jira, SITE 'acme.example.com', EMAIL 'a@example.com', API_TOKEN 'x')");
	const auto stored = process.Stored(name);
	stored->CheckWritable();
	stored->SignIn(stored->Look(), Login("login-1", "first"));
	CHECK(Text(stored->Keep("login-1", Tokens("second"), ALL_SENT)) == "STORED");
	CHECK(Text(Process(folder).Stored(name)->Look()) == Text(Login("login-1", "second")));
	CHECK(folder.Files().size() == 1);
}

TEST_CASE("without external access DuckDB writes no secret, and nothing is lost", "[stored]") {
	Folder folder;
	Process process(folder);
	process.Create(true, Login("login-1", "first"));
	const auto stored = process.Stored();
	const auto bytes = folder.Bytes();
	process.Do("SET enable_external_access = false");
	const string why = "file system operations are disabled by configuration";
	process.Do("CALL enable_logging(level = 'warning')");
	CHECK_THAT(ErrorOf(process.con, [&](ClientContext &) { stored->CheckWritable(); }), ContainsSubstring(why));
	CHECK_THAT(Text(stored->Keep("login-1", Tokens("second"), ALL_SENT)),
	           StartsWith("FAILED ") && ContainsSubstring(why));
	CHECK(folder.Bytes() == bytes);
	CHECK(folder.Files() == ONLY_THE_SECRET);
	const auto logged = process.con.Query("SELECT message FROM duckdb_logs WHERE log_level = 'WARNING'");
	const auto messages = duckdb_compat::FetchRows(*logged);
	REQUIRE(messages.size() == 1);
	CHECK_THAT(messages[0][0].ToString(),
	           StartsWith("jira: the login of secret 'acme' is only in memory, it could not be stored: ") &&
	               ContainsSubstring(why));
}

TEST_CASE("which secrets can hold a login", "[stored]") {
	Folder folder;
	Process process(folder);
	CHECK_THAT(ErrorOf(process.con, [&](ClientContext &context) { StoredLogin::Of(context, "it's"); }),
	           Is("jira: no secret named 'it's' of TYPE jira"));
#if DATAZOO_HTTP_DUCKDB_2
	process.Do("CREATE SECRET \"it's\" IN connection (TYPE jira, SITE 'acme.example.com', EMAIL 'a@example.com', "
	           "API_TOKEN 'x')");
	CHECK_THAT(ErrorOf(process.con, [&](ClientContext &context) { StoredLogin::Of(context, "it's"); }),
	           Is("jira: secret 'it''s' exists only in this connection, so a login cannot be kept in it. Make it with "
	              "CREATE SECRET or CREATE PERSISTENT SECRET"));
#endif
	struct Vault : public CatalogSetSecretStorage { // as another extension can bring one
		explicit Vault(DatabaseInstance &db) : CatalogSetSecretStorage(db, "vault", 1234) {
			secrets = make_uniq<CatalogSet>(Catalog::GetSystemCatalog(db));
			persistent = true;
		}
	};
	SecretManager::Get(*process.db->instance).LoadSecretStorage(make_uniq<Vault>(*process.db->instance));
	process.Do("CREATE PERSISTENT SECRET kept IN vault (TYPE jira, SITE 'acme.example.com', EMAIL 'a@example.com', "
	           "API_TOKEN 'x')");
	CHECK_THAT(ErrorOf(process.con, [&](ClientContext &context) { StoredLogin::Of(context, "kept"); }),
	           Is("jira: secret 'kept' is in the secret storage 'vault', where a login cannot be kept. Make it with "
	              "CREATE SECRET or CREATE PERSISTENT SECRET"));
}

TEST_CASE("the database is closed", "[stored]") {
	const bool in_file = GENERATE(false, true);
	Folder folder;
	Process process(folder);
	process.Create(in_file, Login("login-1", "first"));
	const auto stored = process.Stored();
	const auto before = stored->Look();
	const auto bytes = folder.Bytes();
	process.connection.reset();
	process.db.reset();
	CHECK(Text(stored->Keep("login-1", Tokens("second"), ALL_SENT)) == "FAILED jira: the database is closed");
	CHECK_THROWS_WITH(stored->Look(), ContainsSubstring("jira: the database is closed"));
	CHECK_THROWS_WITH(stored->CheckWritable(), ContainsSubstring("jira: the database is closed"));
	CHECK_THROWS_WITH(stored->TakeOver(), ContainsSubstring("jira: the database is closed"));
	CHECK_THROWS_WITH(stored->SignIn(before, Login("login-2", "x")), ContainsSubstring("the database is closed"));
	CHECK(folder.Bytes() == bytes);
}

TEST_CASE("the database is closed while a login is kept", "[stored][race]") {
	for (int round = 0; round < 20; round++) {
		Folder folder;
		std::atomic<int> kept {0};
		std::thread keeper;
		{
			Process process(folder);
			process.Create(true, Login("login-1", "first"));
			keeper = std::thread([&kept, stored = process.Stored()] {
				while (stored->Keep("login-1", Tokens("n" + std::to_string(kept)), ALL_SENT).kept == Kept::STORED) {
					kept++;
				}
			});
			while (kept < 3) {
				std::this_thread::yield();
			}
		}
		keeper.join();
		CHECK(Next(folder) == "refresh-n" + std::to_string(kept - 1));
		CHECK(folder.Files() == ONLY_THE_SECRET);
	}
}

#ifndef _WIN32

TEST_CASE("a login that cannot be written costs nothing", "[stored][full]") {
	Folder folder;
	Process process(folder);
	process.Create(true, Login("login-1", "first"));
	const auto stored = process.Stored();
	const auto bytes = folder.Bytes();
	// 0: not one byte. The other: the old login fits, the new one does not; 1.5.6 has deleted the file by then
	const auto limit = GENERATE_REF(size_t(0), bytes.size());
	CAPTURE(limit);
	const auto files = [&] {
		auto names = folder.Files();
#if !DATAZOO_HTTP_DUCKDB_2
		// what 1.5.6 could not fill it leaves there. Nobody can tell whose it is: another process may be at it.
		for (auto it = names.begin(); limit > 0 && it != names.end();) {
			it = it->find(".tmp-") != string::npos ? names.erase(it) : std::next(it);
		}
#endif
		return names;
	};
	auto longer = Tokens("second");
	longer.access_token += string(5000, 'x');

	SECTION("it fails, and the file is as before") {
		StoredLogin::KeepResult result;
		{
			FileLimit full(limit);
			result = stored->Keep("login-1", longer, ALL_SENT);
		}
		CHECK_THAT(Text(result), StartsWith("FAILED ") && ContainsSubstring("File too large"));
		CHECK(folder.Bytes() == bytes);
		CHECK(files() == ONLY_THE_SECRET);
		CHECK(Next(folder) == "refresh-first");
		CHECK(Text(stored->Keep("login-1", longer, ALL_SENT)) == "STORED");
	}
	SECTION("there is room again between two tries") {
		int asked = 0;
		StoredLogin::KeepResult result;
		{
			FileLimit full(limit);
			result = stored->Keep("login-1", longer, [&](const string &) {
				if (++asked == 3) { // once for each try
					full.Lift();
				}
				return true;
			});
		}
		CHECK(Text(result) == "STORED");
		CHECK(asked == 3);
	}
	SECTION("signing in fails") {
		const auto before = stored->Look();
		auto login = Login("login-2", "x");
		login.tokens = longer;
		string error;
		{
			FileLimit full(limit);
			error = ErrorOf(process.con, [&](ClientContext &) { stored->SignIn(before, login); });
		}
		CHECK_THAT(error, StartsWith("jira_login: the login worked, but secret 'acme' could not be stored: ") &&
		                      ContainsSubstring("File too large") &&
		                      EndsWith(". Nothing was kept; correct it and run jira_login again"));
		CHECK(folder.Bytes() == bytes);
		CHECK(files() == ONLY_THE_SECRET);
		CHECK(process.Copy("login_id") == "login-1");
		return;
	}
	CHECK(Text(stored->Look().login.tokens) == Text(longer));
	CHECK(process.Copy() == "refresh-second");
	CHECK(Next(folder) == "refresh-second");
	CHECK(files() == ONLY_THE_SECRET);
}

#if !DATAZOO_HTTP_DUCKDB_2
// 1.5 deletes the secret's file and then opens the new one. What if from then on nothing can be opened any more?
TEST_CASE("an error that begins when DuckDB has deleted the file costs nothing", "[stored][full]") {
	const string error = GENERATE("no descriptors", "no folder"), ours = GENERATE("Keep", "SignIn", "TakeOver");
	const bool passes = GENERATE(false, true); // while we still try, or only later
	CAPTURE(error, ours, passes);
	Folder folder;
	Moments moments;
	Process process(folder, &moments);
	process.Create(true, Login("login-1", "first"));
	if (ours == "TakeOver") {
		Folder theirs;
		Process(theirs).Create(true, Login("login-2", "theirs"));
		folder.Put(theirs.Bytes());
	}
	const auto stored = process.Stored();
	const auto before = stored->Look();
	const auto bytes = folder.Bytes();

	rlimit files {};
	getrlimit(RLIMIT_NOFILE, &files);
	bool failing = false;
	const auto fail = [&](bool now) {
		failing = now;
		if (error == "no folder") {
			std::filesystem::permissions(folder.path,
			                             now ? std::filesystem::perms::none : std::filesystem::perms::owner_all);
		} else {
			auto limit = files;
			limit.rlim_cur = now ? 0 : files.rlim_cur;
			setrlimit(RLIMIT_NOFILE, &limit);
		}
	};
	std::chrono::steady_clock::time_point since;
	int deleted = 0;
	moments.removed = [&] {
		if (deleted++ == 0) {
			since = std::chrono::steady_clock::now();
			fail(true);
		}
	};
	// the error passes when a later try wants to put the file back, or reads it
	const auto may_pass = [&] {
		if (passes && failing && std::chrono::steady_clock::now() - since > milliseconds(130)) {
			fail(false);
		}
	};
	moments.opening = may_pass;
	moments.moving = may_pass;
	string result = "written";
	try {
		if (ours == "Keep") {
			result = Text(stored->Keep("login-1", Tokens("second"), ALL_SENT));
		} else {
			ours == "SignIn" ? stored->SignIn(before, Login("login-3", "second")) : stored->TakeOver();
		}
	} catch (std::exception &failed) {
		result = ErrorData(failed).RawMessage();
	}
	moments.removed = moments.opening = moments.moving = nullptr;
	const bool was_failing = failing;
	fail(false);
	CAPTURE(result, was_failing);
	REQUIRE(deleted > 0);
	CHECK(was_failing != passes);
	CHECK(result != "DROPPED");
	const string second = ours == "TakeOver" ? "refresh-theirs" : "refresh-second";
	if (passes) {
		CHECK(result == (ours == "Keep" ? "STORED" : "written"));
		CHECK(Next(folder) == second);
	} else {
		if (ours == "Keep") {
			CHECK_THAT(result, StartsWith("FAILED "));
		}
		// the old bytes, in their place or beside it
		bool there = false;
		for (auto &file : folder.Files()) {
			there = there || folder.Bytes(file) == bytes;
		}
		CHECK(there);
		// the next call finds them
		if (ours == "Keep") {
			CHECK(Text(stored->Keep("login-1", Tokens("second"), ALL_SENT)) == "STORED");
		} else {
			ours == "SignIn" ? stored->SignIn(before, Login("login-3", "second")) : stored->TakeOver();
		}
		CHECK(Next(folder) == second);
	}
	CHECK(folder.Files() == ONLY_THE_SECRET);
}
#endif

TEST_CASE("whether a login can be written is known before a token is sent", "[stored][full]") {
	Folder folder;
	Process process(folder);
	process.Create(true, Login("login-1", "first"));
	const auto stored = process.Stored();
	const auto bytes = folder.Bytes();
	stored->CheckWritable();
	CHECK(folder.Bytes() == bytes);
	CHECK(folder.Files() == ONLY_THE_SECRET);

	string error;
	{
		const auto limit = GENERATE_REF(size_t(0), bytes.size() - 1);
		FileLimit full(limit);
		error = ErrorOf(process.con, [&](ClientContext &) { stored->CheckWritable(); });
	}
	CHECK_THAT(error, ContainsSubstring("File too large"));
	CHECK(folder.Bytes() == bytes);
	CHECK(folder.Files() == ONLY_THE_SECRET);

	if (geteuid() != 0) { // root may write everywhere
		std::filesystem::permissions(folder.path,
		                             std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
		error = ErrorOf(process.con, [&](ClientContext &) { stored->CheckWritable(); });
		const auto kept = Text(stored->Keep("login-1", Tokens("second"), ALL_SENT));
		std::filesystem::permissions(folder.path, std::filesystem::perms::owner_all);
		CHECK_THAT(error, ContainsSubstring("Permission denied"));
		CHECK_THAT(kept, StartsWith("FAILED ") && ContainsSubstring("Permission denied"));
		CHECK(folder.Bytes() == bytes);
		CHECK(folder.Files() == ONLY_THE_SECRET);
	}

	process.Create(false, Login("login-1", "memory"));
	process.Do("DROP PERSISTENT SECRET acme");
	const auto in_memory = process.Stored();
	FileLimit full(0);
	in_memory->CheckWritable();
}

namespace {

constexpr const char *RENEWER = "one of several processes that renew all the time";
constexpr const char *JOB = "JIRA_TEST_RENEWER";

//! Starts this program again with only that test: a fork alone would have a DuckDB without its threads. It writes a
//! byte to `ready` when it could begin, and waits until nobody has the other end of `go` open.
pid_t StartRenewer(const Folder &folder, const string &who, int times, int ready, int go) {
	const auto job = who + " " + std::to_string(times) + " " + std::to_string(ready) + " " + std::to_string(go) + " " +
	                 folder.path.string();
	setenv(JOB, job.c_str(), 1);
#ifdef __APPLE__
	char program[4096];
	uint32_t size = sizeof(program);
	REQUIRE(_NSGetExecutablePath(program, &size) == 0);
#else
	const char *program = "/proc/self/exe";
#endif
	const auto child = fork();
	if (child == 0) {
		execl(program, program, RENEWER, static_cast<char *>(nullptr));
		_exit(127);
	}
	unsetenv(JOB);
	REQUIRE(child > 0);
	return child;
}

struct Pipe {
	int ends[2] = {-1, -1};

	Pipe() {
		REQUIRE(pipe(ends) == 0);
	}
	~Pipe() {
		Close(0);
		Close(1);
	}
	void Close(int end) {
		if (ends[end] >= 0) {
			close(ends[end]);
			ends[end] = -1;
		}
	}
	//! For this process only, not for the ones it starts.
	void Own(int end) {
		fcntl(ends[end], F_SETFD, FD_CLOEXEC);
	}
};

} // namespace

TEST_CASE(RENEWER, "[.renewer]") {
	const auto job = std::getenv(JOB);
	REQUIRE(job);
	alarm(300); // it must not wait for ever
	string who, path;
	int times = 0, ready = -1, go = -1;
	std::istringstream words(job);
	words >> who >> times >> ready >> go;
	std::getline(words >> std::ws, path);
	const Folder folder(path);
	int wrong = 0;
	try {
		Process process(folder);
		const auto stored = process.Stored();
		// A DuckDB 1.5.6 that starts in the moment in which another process has deleted the file does not find the
		// secret, and we cannot help that: so all are there before the first one writes.
		char byte = 0;
		if (write(ready, "r", 1) != 1 || read(go, &byte, 1) != 0) {
			throw IOException("the parent is gone");
		}
		std::set<string> sent;
		for (int i = 0; i < times; i++) {
			const auto now = stored->Look();
			wrong |= !now.there ? 1 : now.login.login_id != "login-1" ? 2 : 0;
			sent.insert(now.login.tokens.refresh_token);
			const auto kept = stored->Keep("login-1", Tokens(who + std::to_string(i)),
			                               [&](const string &token) { return sent.count(token) > 0; });
			if (kept.kept != Kept::STORED && kept.kept != Kept::NEWER) {
				fprintf(stderr, "%s: %s\n", who.c_str(), Text(kept).c_str());
				wrong |= 4;
			}
		}
	} catch (std::exception &error) {
		fprintf(stderr, "%s: %s\n", who.c_str(), error.what());
		wrong |= 8;
	}
	_exit(wrong);
}

TEST_CASE("two processes that renew all the time lose nothing", "[stored][processes]") {
	Folder folder;
	{
		Process process(folder);
		process.Create(true, Login("login-1", "first"));
	}
	Pipe ready, go;
	ready.Own(0);
	go.Own(1);
	std::vector<pid_t> children;
	for (const string who : {"a", "b"}) {
		children.push_back(StartRenewer(folder, who, 1000, ready.ends[1], go.ends[0]));
	}
	ready.Close(1);
	char byte = 0;
	for (size_t i = 0; i < children.size(); i++) {
		CHECK(read(ready.ends[0], &byte, 1) == 1);
	}
	go.Close(1);
	for (const auto child : children) {
		int status = 0;
		REQUIRE(waitpid(child, &status, 0) == child);
		CHECK(status == 0);
	}
	CHECK_THAT(Next(folder), Is("refresh-a999") || Is("refresh-b999"));
	CHECK(Next(folder, "client_secret") == "app-secret");
	CHECK(folder.Files() == ONLY_THE_SECRET);
}

TEST_CASE("killed at any moment, the login is still on the disk", "[stored][processes]") {
	Folder folder;
	int gone = 0;
	for (int round = 0; round < 25; round++) {
		CAPTURE(round);
		{
			Process process(folder);
			process.Create(true, Login("login-1", "first"));
		}
		Pipe ready, go;
		go.Close(1);
		const auto child = StartRenewer(folder, "a", 1000000, ready.ends[1], go.ends[0]);
		int status = 0;
		while (folder.Bytes().find("refresh-a") == string::npos) {
			REQUIRE(waitpid(child, &status, WNOHANG) == 0); // it has given up
			std::this_thread::sleep_for(milliseconds(1));
		}
		std::this_thread::sleep_for(std::chrono::microseconds(100 + 370 * round));
		kill(child, SIGKILL);
		REQUIRE(waitpid(child, &status, 0) == child);
		REQUIRE(WIFSIGNALED(status));

		auto files = folder.Files();
		if (files.count(string("acme") + FILE_END) == 0) { // DuckDB 1.5.6 deletes it before it moves the new one there
			gone++;
			bool whole = false;
			for (auto &name : files) {
				whole |= folder.Bytes(name).find("refresh-a") != string::npos;
			}
			CHECK(whole);
		} else {
			CHECK_THAT(Next(folder), StartsWith("refresh-a"));
		}
		for (auto &name : files) {
			std::filesystem::remove(folder.File(name));
		}
	}
#if DATAZOO_HTTP_DUCKDB_2
	CHECK(gone == 0);
#endif
}

#endif
