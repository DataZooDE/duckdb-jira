// Half a character in an answer. JavaScript can cut an emoji in two, and JSON can carry the half ("\ud83d"), which is
// no text in any encoding: yyjson then refuses the whole answer, and with it up to 1000 issues.
#pragma once

#include <cstddef>
#include <string>

namespace duckdb {
namespace jira {

//! Writes U+FFFD, the sign for an unreadable character, in the place of every half. Returns how many there were.
size_t ReplaceHalfSurrogates(std::string &json);

} // namespace jira
} // namespace duckdb
