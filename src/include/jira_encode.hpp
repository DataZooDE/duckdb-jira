// Values of SQL as Jira's JSON, the bodies of the writes, and the marker of what was created. No DuckDB.
#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "jira_change.hpp"

namespace duckdb {
namespace jira {

//! A value as the statement gave it, without DuckDB's types.
struct WrittenValue {
	struct Part {
		bool null = true;
		std::string text;
	};
	bool null = true;
	bool written_as_struct = false; //!< `id` and `name` count, otherwise `text`
	Part text;                      //!< numbers, dates and times in the form that Jira reads
	Part id, name;                  //!< of a struct; `name` is the key of a project or parent
	std::vector<Part> texts;        //!< a list
	std::vector<Part> ids, names;   //!< a struct of lists
	bool ids_null = true, names_null = true;
	bool texts_null = true;
};

//! False with a mistake that follows "UPDATE issues.<column>: ". A struct without id and name, an empty text in it, a
//! NULL in a list, lists of different length and more than one sprint are mistakes: none of them may clear a field.
//! `is_document`: the value is a document already (RICH_TEXT 'adf').
bool EncodeField(const FieldColumn &column, const WrittenValue &value, bool is_document, SentField &out,
                 std::string &mistake);
//! Empty, or why this column cannot be written: what Jira sets itself, the project of an issue that exists, the status
//! of a new one.
std::string ColumnMistake(const FieldColumn &column, bool insert);

//! {"commit": "...", "row": 3} under the key duckdb-jira.
extern const char *const MARKER_KEY;
std::string Marker(const std::string &commit_id, size_t seq);
//! The value of the property; false if it is not ours.
bool ReadMarker(const std::string &json, std::string &commit_id, size_t &seq);

std::string BodyOfCreates(const std::vector<const StagedChange *> &changes, const std::string &commit_id);
std::string BodyOfEdit(const StagedChange &change);
std::string BodyOfTransition(const StagedChange &change);
std::string BodyOfComment(const StagedChange &change, const std::string &commit_id);
std::string BodyOfWorklog(const StagedChange &change, const std::string &commit_id);
std::string BodyOfLink(const StagedChange &change);

} // namespace jira
} // namespace duckdb
