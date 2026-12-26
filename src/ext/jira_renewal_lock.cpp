// jira_renewal_lock.hpp. The system's own calls and not DuckDB's FileSystem with WRITE_LOCK: on POSIX that is fcntl,
// whose locks belong to the process, so a second DuckDB instance in it would get the lock too, and closing any
// descriptor of the file would drop it for both. It would also follow a symbolic link, and closing what that names can
// drop DuckDB's lock on a database. flock and LockFileEx belong to what was opened, and end with the process.
#include "jira_renewal_lock.hpp"

#include <algorithm>
#include <thread>

#ifdef _WIN32
#include "duckdb/common/windows.hpp"
#include "duckdb/common/windows_util.hpp"
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace duckdb {
namespace jira {

namespace {

constexpr const char *LOCK_END = ".lock"; // DuckDB reads each file that ends in .duckdb_secret as a secret
constexpr std::chrono::milliseconds LOOK_AGAIN {10};

} // namespace

#ifdef _WIN32

struct RenewalLock::File {
	explicit File(const string &path) {
		// no security attributes: programs that are started do not inherit it. A link is opened itself, not followed.
		handle = CreateFileW(WindowsUtil::UTF8ToUnicode(path.c_str()).c_str(), GENERIC_READ | GENERIC_WRITE,
		                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
		                     FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	}
	~File() {
		if (handle != INVALID_HANDLE_VALUE) {
			OVERLAPPED start = {};
			UnlockFileEx(handle, 0, 1, 0, &start); // Windows says of CloseHandle alone that it can take a while
			CloseHandle(handle);
		}
	}
	bool IsOurs() const {
		BY_HANDLE_FILE_INFORMATION info;
		return handle != INVALID_HANDLE_VALUE && GetFileInformationByHandle(handle, &info) &&
		       !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY));
	}
	State Try() {
		OVERLAPPED start = {};
		if (LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &start)) {
			return State::HELD;
		}
		const auto error = GetLastError();
		return error == ERROR_LOCK_VIOLATION || error == ERROR_IO_PENDING ? State::BUSY : State::NOT_POSSIBLE;
	}

private:
	HANDLE handle;
};

#else

struct RenewalLock::File {
	explicit File(const string &path)
	    // O_NONBLOCK: a pipe with this name does not stop us
	    : fd(open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600)) {
	}
	~File() {
		if (fd >= 0) {
			flock(fd, LOCK_UN); // close alone would leave it to a child that was forked meanwhile
			close(fd);
		}
	}
	//! Another user could hold the lock of his own file for as long as he likes.
	bool IsOurs() const {
		struct stat info;
		return fd >= 0 && fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == geteuid();
	}
	State Try() {
		if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
			return State::HELD;
		}
		return errno == EWOULDBLOCK || errno == EINTR ? State::BUSY : State::NOT_POSSIBLE;
	}

private:
	const int fd;
};

#endif

RenewalLock::RenewalLock(const string &secret_file, std::chrono::steady_clock::time_point until,
                         const std::function<bool()> &stopped) {
	if (secret_file.empty()) {
		return;
	}
	file.reset(new File(secret_file + LOCK_END));
	if (!file->IsOurs()) {
		return;
	}
	while ((state = file->Try()) == State::BUSY) {
		const auto now = std::chrono::steady_clock::now();
		if (now >= until || stopped()) {
			return;
		}
		std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(LOOK_AGAIN, until - now));
	}
}

RenewalLock::~RenewalLock() = default;

} // namespace jira
} // namespace duckdb
