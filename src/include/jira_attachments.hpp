// The files of an issue: for the table attachments and for jira_attachment_content.
#pragma once

#include <vector>

#include "duckdb.hpp"
#include "yyjson.hpp"

namespace duckdb {

class ExtensionLoader;

namespace jira {

//! The field `attachment` of an issue: a plain list without a total, so it is complete (J-195). Throws if it is
//! missing or no list, or holds a file without a usable id or one twice.
std::vector<duckdb_yyjson::yyjson_val *> ReadFiles(duckdb_yyjson::yyjson_val *fields, const string &issue_id);

//! jira_attachment_content(catalog, issue or [issues], filename := pattern, ids := [...])
void RegisterAttachmentContent(ExtensionLoader &loader);

} // namespace jira
} // namespace duckdb
