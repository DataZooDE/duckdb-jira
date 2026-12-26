// Two processes that renew one login at the same moment can end each other's new access token, so one waits for the
// other (docs/design/login.md, 6). The lock is on an empty file beside the secret's, never on the secret's own: DuckDB
// replaces that one with each write.
#pragma once

#include <chrono>
#include <functional>
#include <memory>

#include "duckdb.hpp"

namespace duckdb {
namespace jira {

//! The longest wait. A renewal takes 30 s at most, and whoever waited must still have 10 s for its own.
constexpr std::chrono::seconds RENEWAL_LOCK_WAIT {20};

//! Held from before the last look at the stored login until the new one is stored. It is only a help: without it all
//! goes on as it would with one process. Take it before any mutex. It is no use to the same thread twice: the second
//! one waits.
class RenewalLock {
public:
	//! Tries at least once, then until `until` or until `stopped`, which must not throw. `secret_file`:
	//! StoredLogin::File, empty for a secret in memory. Never throws for the lock's sake.
	RenewalLock(const string &secret_file, std::chrono::steady_clock::time_point until,
	            const std::function<bool()> &stopped);
	~RenewalLock();
	RenewalLock(const RenewalLock &) = delete;
	RenewalLock &operator=(const RenewalLock &) = delete;

	enum class State {
		HELD,
		BUSY,        //!< somebody else still has it
		NOT_POSSIBLE //!< no file, a file system without locks, or something else has its name
	};
	State Now() const {
		return state;
	}

private:
	struct File;
	std::unique_ptr<File> file;
	State state = State::NOT_POSSIBLE;
};

} // namespace jira
} // namespace duckdb
