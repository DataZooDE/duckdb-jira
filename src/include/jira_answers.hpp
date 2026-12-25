// What /search/jql and /issue/bulkfetch bring. Whatever could mean that rows are missing or there twice is an error: a
// list that is missing, named twice or of the wrong type, an issue without a usable id, a warning.
// Numbers that do not fit into 64 bits or a double are raw values of yyjson (yyjson_is_raw), as they would otherwise
// make the whole page unreadable.
#pragma once

#include <string>
#include <vector>

#include "jira_ids.hpp"
#include "jira_json.hpp"
#include "jira_page_cursor.hpp"

namespace duckdb {
namespace jira {

struct ListedPage {
	TokenPage page;
	std::vector<std::string> ids; //!< as they came: one that is there twice is for the listing to see
	JsonDoc doc {nullptr, duckdb_yyjson::yyjson_doc_free};
	std::vector<duckdb_yyjson::yyjson_val *> issues; //!< of the ids, for what else was asked for; not bound by PROJECTS
};

//! The body of a 200. False with an error text; out is only written on success.
bool ReadListedPage(const std::string &body, ListedPage &out, std::string &error);

enum class Asked { IDS, KEYS };

struct FetchedPage {
	JsonDoc doc {nullptr, duckdb_yyjson::yyjson_doc_free};
	//! Each once, inside the scope, in the order asked for (KEYS: as they came).
	std::vector<duckdb_yyjson::yyjson_val *> issues;
	std::vector<std::string> again; //!< named in issueErrors: not gone
	std::string why;                //!< Jira's first message for them
	//! In neither list. For KEYS at most so many, as an old and a new key can lead to the same issue.
	size_t gone = 0;
	size_t outside = 0; //!< of another project
	//! IDS: those of `gone` and `outside`, in the order asked for. KEYS: none, as nobody can tell which key it was.
	std::vector<std::string> unread;
};

//! The body of a 200, which is moved from. False with an error text; out is only written on success. For IDS each asked
//! id is counted once, also if it was asked for twice, and issues + again + gone + outside is their number; an id that
//! was not asked for or comes twice is an error. With KEYS Jira ignores case and follows moved issues, so an issue is
//! dropped where it comes again, but only within this answer. A limited scope needs the field project in every issue.
//! An issue that has none of the fields asked for comes without the object for them (J-54).
bool ReadFetchedPage(std::string &&body, const std::vector<std::string> &asked, Asked how, const ProjectScope &scope,
                     FetchedPage &out, std::string &error);

} // namespace jira
} // namespace duckdb
