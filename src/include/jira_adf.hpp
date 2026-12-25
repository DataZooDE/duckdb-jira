// Atlassian Document Format (the JSON of rich text fields) to plain text and back.
#pragma once

#include <string>

namespace duckdb {
namespace jira {

//! The text a reader sees: blocks separated by an empty line, list items by a line break, table cells by a tab.
//! Unknown nodes give the text inside them. A JSON string is returned as it is (fields that hold no document). False
//! if the value is neither, or nested deeper than any document an editor makes.
bool AdfToText(const std::string &json, std::string &text);

//! A document whose text is the given one: an empty line starts a paragraph, a line break is a hard break. No markup
//! is interpreted. Control characters that a document cannot hold are dropped; false on invalid UTF-8.
bool TextToAdf(const std::string &text, std::string &json);

//! Nothing but paragraphs of unmarked text and hard breaks, or no document at all: a text can replace it without loss.
bool IsPlainText(const std::string &json);

} // namespace jira
} // namespace duckdb
