// One change of a transaction: what a statement staged, and what became of it (docs/design/writes.md). No DuckDB.
#pragma once

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jira_columns.hpp"
#include "jira_upload.hpp"

namespace duckdb {
namespace jira {

enum class ChangeOp { INSERT, UPDATE, TRANSITION, DELETE, COMMENT, WORKLOG, LINK, UPLOAD };
enum class ChangeStatus { PENDING, APPLIED, REJECTED, UNKNOWN, SKIPPED };
enum class Verification { NONE, MATCHED, DIFFERENT, UNVERIFIABLE };
enum class Mailed { NO, YES, NOT_KNOWN };

struct SentField {
	std::string id;    //!< of the field, as Jira knows it
	std::string label; //!< for texts
	FieldKind kind = FieldKind::JSON;
	std::string json; //!< the value as it goes to Jira; "null" clears
	//! JSON array of the names written beside ids, in their order; empty: none. Not sent, only compared.
	std::string names;
};

//! What was read of an issue that must still be so when it is written. Only the fields that were asked for.
struct SeenIssue {
	std::string project_id, issue_type_id, status_id, status_name;
	std::string updated; //!< as Jira wrote it; of an issue to delete: if it moved, the issue stays
	std::map<std::string, std::string> rich_text; //!< field id to document; "null" without one
};

struct StagedChange {
	// ---- staged
	size_t seq = 0; //!< from 1, unique in the COMMIT; also the row in the marker of a new issue, comment or worklog
	size_t statement = 0; //!< creates of one statement share a request
	ChangeOp op = ChangeOp::UPDATE;
	std::string table;        //!< issues, comments, worklogs, links, uploads
	std::string issue_id;     //!< of the issue it changes or adds to; of a new issue once it is known
	std::string key, summary; //!< for texts and the log
	std::string child_id;     //!< of the new comment, worklog, link or file, once it is known
	//! Of a link: the other end, the type's name, and whether issue_id has its outward phrase ("blocks").
	std::string linked_id, linked_key, link_type;
	bool link_outward = true;
	//! Of an upload. The content is shared, as it can be large.
	std::string filename, media_type;
	std::shared_ptr<const FileContent> content;
	std::vector<SentField> fields;    //!< of a transition: only what is on its screen
	std::string transition_id;        //!< empty: chosen at COMMIT, or the issue was in the wanted status already
	std::string to_status_id;         //!< of a transition
	std::string to_status_name;       //!< of a transition
	std::string preferred_transition; //!< jira_transition as the statement saw it
	//! As the statement read it. Of a new issue: the id of its project, without which a lost create is not looked for.
	SeenIssue seen;

	// ---- what became of it
	ChangeStatus status = ChangeStatus::PENDING;
	bool held_back = false; //!< REJECTED by the extension: Jira was not asked
	Verification verification = Verification::NONE;
	Mailed mailed = Mailed::NO;
	int http_status = 0; //!< 0: no answer
	std::string error_message, error_detail;
};

const char *OpName(ChangeOp op);                    //!< insert, update, transition, delete, upload
const char *StatusName(ChangeStatus status);        //!< applied, rejected, unknown, skipped; pending: ""
const char *VerificationName(Verification checked); //!< matched, different, unverifiable; none: ""

} // namespace jira
} // namespace duckdb
