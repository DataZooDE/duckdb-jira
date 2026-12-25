// Which paths jira_request may send, by what a catalog may do (duckdb-layer.md §2). No DuckDB.
#pragma once

#include <string>

namespace duckdb {
namespace jira {

enum class Access { READ_ONLY, WRITABLE, ALLOW_DELETE };

//! Empty: the path may be used at all.
std::string PathMistake(const std::string &path);
bool MaySend(Access access, const std::string &method, const std::string &path);
//! Empty, or why this body needs ALLOW_DELETE: an edit or transition whose `update` does more to comment, worklog,
//! issuelinks or attachment than `add`, or that names a key twice, as Jira may read the other one.
std::string BodyMistake(const std::string &method, const std::string &path, const std::string &body);

//! What a refusal says about the catalog: its name, the ATTACH lines to copy, and, where a site cannot be attached for
//! writing yet, the text that says so (then no ATTACH is offered).
struct Refusing {
	std::string catalog, attach_write, attach_delete, not_built;
};
//! Empty: a catalog with this access sends it. Else the text of the error (duckdb-layer.md §12, 10 to 12).
std::string Refusal(Access access, const std::string &method, const std::string &path, const std::string &body,
                    const Refusing &refusing);

// What jira_request says about a change that did not end well, and what it remembers (writes.md, P-17).

//! Whether Jira can have carried out a change whose answer became an error. `json`, `html`: what the answer is.
//! `login_refused`: by a 401 or X-Seraph-LoginReason.
bool MayHaveChanged(int status, bool json, bool html, bool login_refused);
//! An error about a change that may have been made.
std::string MaybeMade(const std::string &error);
std::string LostText(const std::string &method, const std::string &path, const std::string &cause);
std::string NotSentText(const std::string &method, const std::string &path, const std::string &cause);
//! The issue that the path names, as a key in capitals or an id; empty if none. `answer`: the body of a success, or
//! empty: an edit that answers with the issue gives its id.
std::string ChangedIssue(const std::string &method, const std::string &path, const std::string &answer);

} // namespace jira
} // namespace duckdb
