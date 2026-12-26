// The login that jira_login and every renewal keep in the secret (docs/design/login.md, 2). A persistent secret is a
// file that other processes use too, and DuckDB reads it only once: what counts is the file.
#pragma once

#include <functional>
#include <memory>

#include "duckdb.hpp"

namespace duckdb {
namespace jira {

struct LoginTokens {
	string refresh_token, access_token;
	int64_t expires_at = 0; //!< of the access token, in seconds since 1970; 0: not known
};

struct LoginRecord {
	string login_id; //!< random, made by jira_login; empty: nobody has signed in yet
	string account_id, cloud_id, granted_scope;
	LoginTokens tokens;
};

//! One secret, wherever it is stored. Any thread; no context is needed after Of, so also in a COMMIT and in a scan.
//! Holds the DatabaseInstance weakly: every member throws or reports FAILED once it is closed.
class StoredLogin {
public:
	//! Throws L30 for a secret that only this connection or transaction can see.
	static std::shared_ptr<StoredLogin> Of(ClientContext &context, const string &secret_name);
	virtual ~StoredLogin() = default;

	//! "local_file" or "memory"
	virtual string Storage() const = 0;
	//! The secret's file, for RenewalLock; empty: in memory, or there is none now. Never throws.
	virtual string File() = 0;

	//! What is stored now: of a file its content, else what a new connection sees. `there` false: no such secret, also
	//! after looking again for 100 ms (DuckDB 1.5 has no file for a moment while it writes). Throws if it cannot be
	//! read.
	struct Content {
		bool there = false;
		LoginRecord login;
		string options; //!< a hash of what the user wrote, for jira_login: did somebody replace the secret?
	};
	virtual Content Look() = 0;
	//! What Look would give if this were what is stored.
	static Content ContentOf(const BaseSecret &secret);

	//! Before a refresh token is sent: a file as large as this one can be written beside it. Does not touch the file
	//! itself. Throws DuckDB's error. A secret in memory: nothing to do.
	virtual void CheckWritable() = 0;

	//! After a renewal.
	enum class Kept {
		STORED,
		NEWER,    //!< another process was faster: `tokens` are its own now, use them and drop ours
		REPLACED, //!< the secret holds another login, or none: nothing was written
		DROPPED,  //!< there was no secret before we wrote: nothing was written
		FAILED //!< `why`; what was there before is there again. Ours stay in memory; try again with the next statement
	};
	struct KeepResult {
		Kept kept = Kept::FAILED;
		LoginTokens tokens;
		string why;
	};
	//! `sent_here`: whether this process has already sent a refresh token. If the stored one was, it is older than ours
	//! and is replaced; if not, it is another process's newer one. Never throws.
	virtual KeepResult Keep(const string &login_id, const LoginTokens &tokens,
	                        const std::function<bool(const string &refresh_token)> &sent_here) = 0;

	//! For jira_login: all of it in one step. `before`: Look at its start; throws L16 if options or login_id are others
	//! now, L15 if it cannot be written.
	virtual void SignIn(const Content &before, const LoginRecord &login) = 0;

	//! The file holds another login than DuckDB's copy: takes it into the copy, for the next statement. Nothing to do
	//! for a secret in memory. Throws DuckDB's error.
	virtual void TakeOver() = 0;
};

} // namespace jira
} // namespace duckdb
