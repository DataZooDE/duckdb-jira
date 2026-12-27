// Jira's error bodies as readable text.
#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace duckdb {
namespace jira {

enum class ErrorKind {
	BAD_REQUEST,
	AUTH,
	FORBIDDEN,
	NOT_FOUND,
	GONE, //!< the endpoint was removed
	RATE_LIMITED,
	TRANSIENT, //!< 502, 503, 504: a read may be repeated
	SERVER,
	NOT_JSON, //!< a login page or a proxy answered, whatever the status
	OTHER
};

struct JiraError {
	int http_status = 0;
	ErrorKind kind = ErrorKind::OTHER;
	std::vector<std::string> messages;
	std::vector<std::pair<std::string, std::string>> fields; //!< field id, message
};

JiraError ParseError(int http_status, const std::string &body);

//! Field id to label, to name customfield_10016 as the user knows it.
using FieldLabels = std::map<std::string, std::string>;

//! All messages in one line; never empty.
std::string DescribeError(const JiraError &error, const FieldLabels &labels = {});

//! As one line of clean UTF-8, cut after 300 bytes. Remove credentials first: nobody knows half a token.
std::string OneLine(const std::string &text);

//! A name that somebody else can have chosen, as of a file, in quotes for an error text: without what cannot be seen or
//! turns the text around, and cut after 100 characters.
std::string Shown(const std::string &name);

//! "Jira 400 on POST /rest/api/3/issue: ..."
std::string FormatError(const JiraError &error, const std::string &method, const std::string &path,
                        const FieldLabels &labels = {});

} // namespace jira
} // namespace duckdb
