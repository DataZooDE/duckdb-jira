// UTF-8 reading with full validation (overlong forms, surrogates and cut-off sequences are errors).
#pragma once

#include <cstdint>
#include <string>

namespace duckdb {
namespace jira {

//! The code point at pos, which moves behind it. False on invalid UTF-8; pos must be inside the text.
bool NextCodePoint(const std::string &text, size_t &pos, uint32_t &code_point);

//! Control characters, line ends, and what has no width or turns the direction of the text.
bool IsUnseen(uint32_t code_point);

} // namespace jira
} // namespace duckdb
