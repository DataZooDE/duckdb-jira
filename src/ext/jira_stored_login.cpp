// jira_stored_login.hpp: how a login gets into a secret that others use at the same time (docs/design/login.md, 2).
#include "jira_stored_login.hpp"

#include "jira_internal.hpp"

#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/buffered_file_writer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/main/secret/secret_storage.hpp"
#include "duckdb_compat.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <thread>

namespace duckdb {
namespace jira {

namespace {

using std::chrono::milliseconds;

constexpr int TRIES = 5;
constexpr milliseconds BETWEEN_TRIES {20};
constexpr milliseconds GONE_FOR_A_MOMENT {100}, LOOK_AGAIN {5};
constexpr const char *FILE_END = ".duckdb_secret";
//! What a login can grow by: a first one has no tokens in the file yet.
constexpr idx_t ROOM_FOR_TOKENS = 16384;

constexpr const char *LOGIN_ID = "login_id", *ACCOUNT_ID = "account_id", *CLOUD_ID = "cloud_id",
                     *GRANTED_SCOPE = "granted_scope", *REFRESH_TOKEN = "refresh_token", *ACCESS_TOKEN = "access_token",
                     *EXPIRES_AT = "expires_at";
const char *const WRITTEN[] = {LOGIN_ID, ACCOUNT_ID, CLOUD_ID, GRANTED_SCOPE, REFRESH_TOKEN, ACCESS_TOKEN, EXPIRES_AT};

//! One write at a time in this process: two would only be conflicts for DuckDB. Another process is not held up.
std::mutex &OneWrite() {
	static std::mutex lock;
	return lock;
}

string Words(const std::exception &error) {
	return ErrorData(error).RawMessage();
}

string Member(const KeyValueSecret &secret, const char *key) {
	Value value;
	return secret.TryGetValue(key, value) && !value.IsNull() ? value.ToString() : string();
}

LoginRecord LoginIn(const KeyValueSecret &secret) {
	LoginRecord login;
	login.login_id = Member(secret, LOGIN_ID);
	login.account_id = Member(secret, ACCOUNT_ID);
	login.cloud_id = Member(secret, CLOUD_ID);
	login.granted_scope = Member(secret, GRANTED_SCOPE);
	login.tokens.refresh_token = Member(secret, REFRESH_TOKEN);
	login.tokens.access_token = Member(secret, ACCESS_TOKEN);
	Value expires;
	if (secret.TryGetValue(EXPIRES_AT, expires) && expires.DefaultTryCastAs(LogicalType::BIGINT) && !expires.IsNull()) {
		login.tokens.expires_at = expires.GetValue<int64_t>();
	}
	return login;
}

bool Same(const LoginTokens &a, const LoginTokens &b) {
	return a.refresh_token == b.refresh_token && a.access_token == b.access_token && a.expires_at == b.expires_at;
}

//! All but what jira_login and a renewal write.
string OptionsOf(const KeyValueSecret &secret) {
	string text;
	const auto add = [&](const string &part) {
		text += std::to_string(part.size()) + ":" + part;
	};
	add(StringUtil::Lower(duckdb_compat::Str(secret.GetType())));
	add(StringUtil::Lower(duckdb_compat::Str(secret.GetProvider())));
	add(std::to_string(secret.GetScope().size()));
	for (auto &scope : secret.GetScope()) {
		add(scope);
	}
	for (auto &entry : secret.secret_map) {
		const auto key = StringUtil::Lower(duckdb_compat::Str(entry.first));
		if (std::find(std::begin(WRITTEN), std::end(WRITTEN), key) == std::end(WRITTEN)) {
			add(key);
			add(entry.second.ToString());
		}
	}
	unsigned char digest[EVP_MAX_MD_SIZE];
	unsigned int size = 0;
	if (EVP_Digest(text.data(), text.size(), digest, &size, EVP_sha256(), nullptr) != 1) {
		throw IOException("jira: SHA-256 is not available");
	}
	return string(reinterpret_cast<const char *>(digest), size);
}

//! Which login for which options: the same before and after a renewal.
string NameOf(const KeyValueSecret &secret) {
	return OptionsOf(secret) + Member(secret, LOGIN_ID);
}

unique_ptr<KeyValueSecret> With(const KeyValueSecret &secret, const LoginTokens &tokens) {
	auto next = make_uniq<KeyValueSecret>(secret);
	if (!tokens.refresh_token.empty()) { // an answer without one: the old one goes on
		next->secret_map[REFRESH_TOKEN] = Value(tokens.refresh_token);
	}
	next->secret_map[ACCESS_TOKEN] = Value(tokens.access_token);
	next->secret_map[EXPIRES_AT] = Value::BIGINT(tokens.expires_at);
	next->redact_keys.insert(REFRESH_TOKEN);
	next->redact_keys.insert(ACCESS_TOKEN);
	return next;
}

unique_ptr<KeyValueSecret> With(const KeyValueSecret &secret, const LoginRecord &login) {
	auto next = With(secret, login.tokens);
	next->secret_map[REFRESH_TOKEN] = Value(login.tokens.refresh_token); // also if empty: the old one is another's
	next->secret_map[LOGIN_ID] = Value(login.login_id);
	next->secret_map[ACCOUNT_ID] = Value(login.account_id);
	next->secret_map[CLOUD_ID] = Value(login.cloud_id);
	next->secret_map[GRANTED_SCOPE] = Value(login.granted_scope);
	return next;
}

unique_ptr<KeyValueSecret> KeyValues(const BaseSecret &secret) {
	const auto values = dynamic_cast<const KeyValueSecret *>(&secret);
	if (!values) {
		throw InvalidInputException("jira: secret " + Literal(duckdb_compat::Str(secret.GetName())) +
		                            " is not of TYPE jira");
	}
	return make_uniq<KeyValueSecret>(*values);
}

//! A connection and a transaction of our own; without Commit it is rolled back.
class OwnTransaction {
public:
	explicit OwnTransaction(DatabaseInstance &db) : con(db) {
		con.BeginTransaction();
	}
	//! DuckDB's copy; null: there is none.
	unique_ptr<KeyValueSecret> Read(const string &name, const string &storage) {
		const auto entry = Manager().GetSecretByName(Transaction(), name, storage);
		return entry ? KeyValues(*entry->secret) : nullptr;
	}
	void Write(const KeyValueSecret &secret, const string &storage) {
		const bool in_file = storage == SecretManager::LOCAL_FILE_STORAGE_NAME;
		Manager().RegisterSecret(Transaction(), make_uniq<KeyValueSecret>(secret),
		                         OnCreateConflict::REPLACE_ON_CONFLICT,
		                         in_file ? SecretPersistType::PERSISTENT : SecretPersistType::TEMPORARY, storage);
	}
	void Commit() {
		con.Commit();
	}

private:
	SecretManager &Manager() {
		return SecretManager::Get(*con.context);
	}
	CatalogTransaction Transaction() {
		return CatalogTransaction::GetSystemCatalogTransaction(*con.context);
	}
	Connection con;
};

//! What Look and the writers share; where the secret is differs.
class Stored : public StoredLogin {
public:
	Stored(ClientContext &context, string name_p) : name(std::move(name_p)), database(context.db) {
	}

	Content Look() override {
		const auto db = Db();
		const auto now = Read(*db);
		if (!now.secret) {
			NotLost(*db);
			return Content();
		}
		return ContentOf(*now.secret);
	}

	KeepResult Keep(const string &login_id, const LoginTokens &tokens,
	                const std::function<bool(const string &refresh_token)> &sent_here) override {
		KeepResult result;
		try {
			const auto db = Db();
			std::lock_guard<std::mutex> guard(OneWrite());
			Settle(*db);
			for (int i = 0; i < TRIES; i++) {
				if (i > 0) {
					std::this_thread::sleep_for(BETWEEN_TRIES);
				}
				try {
					Restore(*db);
					result = TryKeep(*db, login_id, tokens, sent_here);
					if (result.kept != Kept::STORED) {
						Settle(*db);
					}
					return result;
				} catch (std::exception &error) {
					result.why = Words(error);
				}
			}
			Settle(*db);
			DUCKDB_LOG_WARNING(*db, "jira: the login of secret " + Literal(name) +
			                            " is only in memory, it could not be stored: " + result.why);
		} catch (std::exception &error) {
			result.why = Words(error);
		} catch (...) {
			result.why = "unknown error";
		}
		return result;
	}

	void SignIn(const Content &before, const LoginRecord &login) override {
		string why;
		try {
			const auto db = Db();
			std::lock_guard<std::mutex> guard(OneWrite());
			Settle(*db);
			string copy_before;
			for (int i = 0; i < TRIES; i++) {
				if (i > 0) {
					std::this_thread::sleep_for(BETWEEN_TRIES);
				}
				try {
					Restore(*db);
					if (TrySignIn(*db, before, login, copy_before)) {
						return;
					}
					why.clear();
					break;
				} catch (std::exception &error) {
					why = Words(error);
				}
			}
			Settle(*db);
		} catch (std::exception &error) {
			why = Words(error);
		}
		if (why.empty()) {
			throw IOException("jira_login: secret " + Literal(name) + " was changed during the login. Run it again");
		}
		throw IOException("jira_login: the login worked, but secret " + Literal(name) + " could not be stored: " + why +
		                  ". Nothing was kept; correct it and run jira_login again");
	}

protected:
	struct Version {
		unique_ptr<KeyValueSecret> secret; //!< null: there is none
		string path, bytes;                //!< of its file
	};
	//! What a new connection has, or DuckDB's copy where a file counts; null: there is none.
	using Agrees = std::function<bool(const KeyValueSecret *copy)>;

	virtual Version Read(DatabaseInstance &db) = 0;
	//! Whether other processes write it too.
	virtual bool Shared() const = 0;
	//! Puts `next` in the place of `seen`; false: `agrees` said no, and nothing was written. Throws if `seen` is no
	//! longer there, or if it cannot be written: then `seen` is there again, as far as this can be.
	virtual bool Replace(DatabaseInstance &db, const Version &seen, const KeyValueSecret &next,
	                     const Agrees &agrees) = 0;
	//! DuckDB's copy is newer than `seen`, which is in the file: puts that right.
	virtual void CopyCounts(DatabaseInstance &, const Version &) {
	}
	//! If the user has committed a change after a file was put back over it: puts that right. Under OneWrite.
	virtual void Settle(DatabaseInstance &) noexcept {
	}
	//! If a failed write has deleted the file, and it could not be put back then: puts it back, or throws. So it is
	//! never taken for a dropped secret. Under OneWrite.
	virtual void Restore(DatabaseInstance &) {
	}
	//! Throws if the file is missing for that reason.
	virtual void NotLost(DatabaseInstance &) {
	}

	shared_ptr<DatabaseInstance> Db() const {
		auto db = database.lock();
		if (!db) {
			throw IOException("jira: the database is closed");
		}
		return db;
	}

	const string name;

private:
	KeepResult TryKeep(DatabaseInstance &db, const string &login_id, const LoginTokens &tokens,
	                   const std::function<bool(const string &)> &sent_here) {
		KeepResult result;
		const auto now = Read(db);
		if (!now.secret) {
			result.kept = Kept::DROPPED;
			return result;
		}
		const auto there = LoginIn(*now.secret);
		if (login_id.empty() || there.login_id != login_id) {
			result.kept = Kept::REPLACED;
			return result;
		}
		const auto &token = there.tokens.refresh_token;
		if (Shared() && !token.empty() && !tokens.refresh_token.empty() && token != tokens.refresh_token &&
		    !sent_here(token)) {
			result.kept = Kept::NEWER;
			result.tokens = there.tokens;
			return result;
		}
		result.kept = Kept::STORED;
		const bool written = Replace(db, now, *With(*now.secret, tokens), [&](const KeyValueSecret *copy) {
			result.kept = !copy ? Kept::DROPPED : Member(*copy, LOGIN_ID) != login_id ? Kept::REPLACED : Kept::STORED;
			return result.kept == Kept::STORED;
		});
		// The file has our login, but the user of this process has made another secret since: no id comes twice, so the
		// copy is newer, and somebody's late write has covered it.
		if (!written) {
			CopyCounts(db, now);
		}
		return result;
	}

	//! False: somebody changed the secret.
	bool TrySignIn(DatabaseInstance &db, const Content &before, const LoginRecord &login, string &copy_before) {
		const auto now = Read(db);
		if (!before.there || !now.secret || OptionsOf(*now.secret) != before.options ||
		    Member(*now.secret, LOGIN_ID) != before.login.login_id) {
			return false;
		}
		// the copy may be older than the file, so it only counts if it changes between two tries
		return Replace(db, now, *With(*now.secret, login), [&](const KeyValueSecret *copy) {
			const auto present = copy ? NameOf(*copy) : string();
			if (copy_before.empty()) {
				copy_before = present;
			}
			return copy && present == copy_before;
		});
	}

	const weak_ptr<DatabaseInstance> database;
};

class InMemory : public Stored {
public:
	using Stored::Stored;

	string Storage() const override {
		return SecretManager::TEMPORARY_STORAGE_NAME;
	}
	string File() override {
		return string();
	}
	void CheckWritable() override {
		Db();
	}
	void TakeOver() override {
		Db();
	}

protected:
	Version Read(DatabaseInstance &db) override {
		Version now;
		now.secret = OwnTransaction(db).Read(name, Storage());
		return now;
	}
	bool Shared() const override {
		return false;
	}
	bool Replace(DatabaseInstance &db, const Version &seen, const KeyValueSecret &next, const Agrees &agrees) override {
		OwnTransaction own(db);
		const auto copy = own.Read(name, Storage());
		if (!agrees(copy.get())) {
			return false;
		}
		if (NameOf(*copy) != NameOf(*seen.secret)) {
			throw IOException("the secret was changed at the same moment");
		}
		own.Write(next, Storage());
		own.Commit();
		return true;
	}
};

//! The names a secret's file can have. 2.0 escapes some characters, but keeps the file of a secret from before.
template <class STORAGE = LocalFileSecretStorage>
auto FileNames(const string &name, int) -> decltype(vector<string> {STORAGE::SecretFileName(name)}) {
	vector<string> names {STORAGE::SecretFileName(name)};
	if (name.find_first_of("/\\") == string::npos && names[0] != name + FILE_END) {
		names.push_back(name + FILE_END);
	}
	return names;
}
template <class STORAGE = LocalFileSecretStorage>
vector<string> FileNames(const string &name, long) {
	return {name + FILE_END};
}

class InFile : public Stored {
public:
	using Stored::Stored;

	string Storage() const override {
		return SecretManager::LOCAL_FILE_STORAGE_NAME;
	}
	string File() override {
		try {
			const auto now = Read(*Db());
			return now.secret ? now.path : string();
		} catch (std::exception &) { // whoever reads it next says why
			return string();
		}
	}

	void CheckWritable() override {
		const auto db = Db();
		auto &fs = FileSystem::GetLocal(*db);
		const auto now = Read(*db);
		// Keep needs a second file beside the secret's as well, and the tokens are longer or shorter each time
		Beside(fs, now.path, string(now.bytes.size() + ROOM_FOR_TOKENS, '\0'));
	}

	void TakeOver() override {
		const auto db = Db();
		std::lock_guard<std::mutex> guard(OneWrite());
		Settle(*db);
		string copy_before;
		for (int i = 1;; i++) {
			try {
				Restore(*db);
				const auto now = Read(*db);
				if (!now.secret) {
					return;
				}
				Replace(*db, now, *now.secret, [&](const KeyValueSecret *copy) {
					const auto present = copy ? NameOf(*copy) : string();
					if (copy_before.empty()) {
						copy_before = present;
					}
					return copy && present == copy_before && present != NameOf(*now.secret);
				});
				Settle(*db);
				return;
			} catch (std::exception &) {
				if (i == TRIES) {
					Settle(*db);
					throw;
				}
			}
			std::this_thread::sleep_for(BETWEEN_TRIES);
		}
	}

protected:
	//! 1.5 has no file for a moment while it writes: it is missing, or it goes while it is read.
	Version Read(DatabaseInstance &db) override {
		const auto end = std::chrono::steady_clock::now() + GONE_FOR_A_MOMENT;
		for (;;) {
			const bool last = std::chrono::steady_clock::now() >= end;
			try {
				auto now = ReadNow(db);
				if (now.secret || last) {
					return now;
				}
			} catch (std::exception &) {
				if (last) {
					throw;
				}
			}
			std::this_thread::sleep_for(LOOK_AGAIN);
		}
	}
	bool Shared() const override {
		return true;
	}

	bool Replace(DatabaseInstance &db, const Version &seen, const KeyValueSecret &next, const Agrees &agrees) override {
		auto &fs = FileSystem::GetLocal(db);
		unique_ptr<Beside> spare;
		string copy_then;
		try {
			OwnTransaction own(db);
			const auto copy = own.Read(name, Storage());
			if (!agrees(copy.get())) {
				return false;
			}
			copy_then = NameOf(*copy);
			// DuckDB 1.5 deletes the file before it has written the new one. If there is no room for this one, nothing
			// has happened yet.
			auto old = make_uniq<Beside>(fs, seen.path, seen.bytes);
			// the last look, as late as possible: DuckDB writes the file of a replacement before that is committed
			if (ReadNow(db).bytes != seen.bytes) {
				throw IOException("the file of the secret was changed at the same moment");
			}
			spare = std::move(old);
			own.Write(next, Storage());
			own.Commit();
		} catch (std::exception &error) {
			if (spare) {
				PutBack(db, *spare, seen, next, copy_then, ErrorData(error).Type() == ExceptionType::TRANSACTION);
			}
			throw;
		}
		return true;
	}

	void CopyCounts(DatabaseInstance &db, const Version &seen) override {
		const auto copy = OwnTransaction(db).Read(name, Storage());
		if (copy) {
			Replace(db, seen, *copy, [&](const KeyValueSecret *now) { return now && NameOf(*now) == NameOf(*copy); });
		}
	}
	void Settle(DatabaseInstance &db) noexcept override {
		try {
			auto &all = AllPutBack();
			for (auto it = all.begin(); it != all.end();) {
				it = it->second.database.expired() ? all.erase(it) : std::next(it);
			}
			if (all.empty()) {
				return;
			}
			const auto now = ReadNow(db);
			const auto found = all.find(now.path);
			if (found == all.end() || found->second.database.lock().get() != &db) {
				return;
			}
			const auto ours = found->second;
			if (!now.secret || now.bytes != ours.bytes) { // somebody has written or dropped it since
				all.erase(found);
				return;
			}
			const auto copy = OwnTransaction(db).Read(name, Storage());
			if (copy && NameOf(*copy) == ours.copy) {
				return; // not committed yet, or rolled back
			}
			if (copy) {
				CopyCounts(db, now);
			} else {
				FileSystem::GetLocal(db).TryRemoveFile(now.path);
			}
			all.erase(now.path);
		} catch (...) { // the next call tries again
		}
	}

	void Restore(DatabaseInstance &db) override {
		Lost lost;
		if (!FindLost(db, lost)) {
			return;
		}
		auto &fs = FileSystem::GetLocal(db);
		if (Read(db).secret) { // somebody has made it again
			fs.TryRemoveFile(lost.spare);
		} else {
			fs.MoveFile(lost.spare, lost.path);
		}
		std::lock_guard<std::mutex> guard(LostLock());
		AllLost().erase(Key(db));
	}
	void NotLost(DatabaseInstance &db) override {
		Lost lost;
		if (FindLost(db, lost)) {
			throw IOException("jira: the file of secret " + Literal(name) +
			                  " could not be written. Its content is in '" + lost.spare + "'");
		}
	}

private:
	//! A secret's file that DuckDB has deleted for a write of ours that failed, and that could not be put back at once.
	struct Lost {
		string path, spare; //!< where it was, and the file that has its content
	};
	static std::map<string, Lost> &AllLost() {
		static std::map<string, Lost> all;
		return all;
	}
	//! Look comes without OneWrite.
	static std::mutex &LostLock() {
		static std::mutex lock;
		return lock;
	}
	string Key(DatabaseInstance &db) const {
		return FileSystem::GetLocal(db).JoinPath(Folder(db), StringUtil::Lower(name));
	}
	bool FindLost(DatabaseInstance &db, Lost &lost) const {
		std::lock_guard<std::mutex> guard(LostLock());
		if (AllLost().empty()) {
			return false;
		}
		const auto found = AllLost().find(Key(db));
		if (found == AllLost().end()) {
			return false;
		}
		lost = found->second;
		return true;
	}

	//! A file as it was put back after a write of ours had met a change of the user in an open transaction. Nobody can
	//! know then whether that will be committed. If it is, DuckDB's copy is no longer the one of that time, and this
	//! file is not to stay: another process would find the secret that was dropped or replaced.
	struct PutBackFile {
		weak_ptr<DatabaseInstance> database;
		string bytes, copy; //!< of the file, and what DuckDB's copy was
	};
	//! By path, of this process: the object that wrote may be gone. Under OneWrite.
	static std::map<string, PutBackFile> &AllPutBack() {
		static std::map<string, PutBackFile> all;
		return all;
	}

	//! A file beside the secret's own, for its owner only and on the disk when it is made; DuckDB does not take it for
	//! a secret. It goes with this object, unless it was moved.
	class Beside {
	public:
		Beside(FileSystem &fs_p, const string &file, const string &bytes)
		    : fs(fs_p), path(file + ".tmp-" + UUID::ToString(UUID::GenerateRandomUUID())) {
			try {
				BufferedFileWriter out(fs, path,
				                       FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_PRIVATE |
				                           FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
				out.WriteData(const_data_ptr_cast(bytes.data()), bytes.size());
				out.Sync();
				out.Close();
			} catch (...) {
				Remove();
				throw;
			}
		}
		~Beside() {
			if (!keep) {
				Remove();
			}
		}
		Beside(const Beside &) = delete;
		Beside &operator=(const Beside &) = delete;
		//! If this fails, it stays: it may be the only one left.
		void MoveTo(const string &file) {
			keep = true;
			fs.MoveFile(path, file);
		}
		void NotNeeded() {
			keep = false;
		}
		const string &Path() const {
			return path;
		}

	private:
		void Remove() noexcept {
			try {
				fs.TryRemoveFile(path);
			} catch (...) {
			}
		}
		FileSystem &fs;
		const string path;
		bool keep = false;
	};

	//! After a write that failed.
	void PutBack(DatabaseInstance &db, Beside &spare, const Version &seen, const KeyValueSecret &next,
	             const string &copy, bool conflict) {
		Version now;
		bool there;
		try {
			now = Read(db);
			there = now.secret != nullptr;
		} catch (std::exception &) {
			// The write can have failed for the same reason: no file can be opened. This asks without opening it. What
			// is there is whole, and it can be another process's.
			if (FileSystem::GetLocal(db).FileExists(seen.path)) {
				return;
			}
			there = false;
		}
		if (there) {
			// 2.0 writes the file before it finds that the user is changing the secret too
			if (now.bytes == seen.bytes || NameOf(*now.secret) != NameOf(next) ||
			    !Same(LoginIn(*now.secret).tokens, LoginIn(next).tokens)) {
				return;
			}
		} else if (conflict) {
			return; // nothing was deleted by us: the user is dropping it
		}
		try {
			spare.MoveTo(seen.path);
		} catch (std::exception &) { // it stays where it is; the error of the write is the one to report
			if (there) {
				spare.NotNeeded();
				return;
			}
			std::lock_guard<std::mutex> guard(LostLock());
			AllLost()[Key(db)] = {seen.path, spare.Path()};
			return;
		}
		if (conflict) {
			AllPutBack()[seen.path] = {db.shared_from_this(), seen.bytes, copy};
		}
	}

	string Folder(DatabaseInstance &db) const {
		return FileSystem::ExpandPath(SecretManager::Get(db).PersistentSecretPath(), nullptr);
	}

	Version ReadNow(DatabaseInstance &db) const {
		auto &fs = FileSystem::GetLocal(db);
		const auto folder = Folder(db);
		const auto names = FileNames(name, 0);
		Version now;
		for (auto &file : names) {
			if (ReadFile(db, fs.JoinPath(folder, file), now)) {
				return now;
			}
		}
		// the same name in other letters is the same secret, but its file can have those of its first version
		string other;
		fs.ListFiles(folder, [&](const string &file, bool) {
			for (auto &wanted : names) {
				if (file != wanted && StringUtil::CIEquals(file, wanted)) {
					other = file;
				}
			}
		});
		if (other.empty() || !ReadFile(db, fs.JoinPath(folder, other), now)) {
			now.path = fs.JoinPath(folder, names[0]);
		}
		return now;
	}

	//! False: no such file, or it is another secret's.
	bool ReadFile(DatabaseInstance &db, const string &path, Version &now) const {
		auto &fs = FileSystem::GetLocal(db);
		const auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_NULL_IF_NOT_EXISTS);
		if (!file) {
			return false;
		}
		string bytes(file->GetFileSize(), '\0');
		idx_t got = 0;
		while (got < bytes.size()) {
			const auto n = file->Read(&bytes[got], bytes.size() - got);
			if (n <= 0) {
				break;
			}
			got += static_cast<idx_t>(n);
		}
		bytes.resize(got);
		if (!LocalFileSystem::IsPrivateFile(path, nullptr)) {
			throw IOException("The secret file '" + path +
			                  "' has incorrect permissions! Please set correct permissions or remove file");
		}
		unique_ptr<KeyValueSecret> secret;
		try {
			MemoryStream stream(data_ptr_cast(&bytes[0]), bytes.size());
			BinaryDeserializer deserializer(stream);
			deserializer.Begin();
			secret = KeyValues(*SecretManager::Get(db).DeserializeSecret(deserializer, path));
			deserializer.End();
		} catch (std::exception &error) {
			throw IOException("Failed to read the persistent secret file '" + path + "': " + Words(error));
		}
		if (!StringUtil::CIEquals(duckdb_compat::Str(secret->GetName()), name)) {
			return false;
		}
		now.secret = std::move(secret);
		now.path = path;
		now.bytes = std::move(bytes);
		return true;
	}
};

} // namespace

StoredLogin::Content StoredLogin::ContentOf(const BaseSecret &secret) {
	const auto values = KeyValues(secret);
	Content content;
	content.there = true;
	content.login = LoginIn(*values);
	content.options = OptionsOf(*values);
	return content;
}

std::shared_ptr<StoredLogin> StoredLogin::Of(ClientContext &context, const string &secret_name) {
	const auto entry = SecretManager::Get(context).GetSecretByName(
	    CatalogTransaction::GetSystemCatalogTransaction(context), secret_name);
	if (!entry || !entry->secret || !StringUtil::CIEquals(duckdb_compat::Str(entry->secret->GetType()), "jira")) {
		throw InvalidInputException("jira: no secret named '" + secret_name + "' of TYPE jira");
	}
	const auto name = duckdb_compat::Str(entry->secret->GetName());
	const auto storage = duckdb_compat::Str(entry->storage_mode);
	if (storage == SecretManager::LOCAL_FILE_STORAGE_NAME) {
		return std::make_shared<InFile>(context, name);
	}
	if (storage == SecretManager::TEMPORARY_STORAGE_NAME) {
		return std::make_shared<InMemory>(context, name);
	}
	if (storage == "connection" || storage == "transaction") { // DuckDB 2.0
		throw IOException("jira: secret " + Literal(name) +
		                  " exists only in this connection, so a login cannot be kept in it. Make it with CREATE "
		                  "SECRET or CREATE PERSISTENT SECRET");
	}
	throw IOException("jira: secret " + Literal(name) + " is in the secret storage " + Literal(storage) +
	                  ", where a login cannot be kept. Make it with CREATE SECRET or CREATE PERSISTENT SECRET");
}

} // namespace jira
} // namespace duckdb
