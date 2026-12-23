#include "jira_surrogates.hpp"

#include <cstdint>

namespace duckdb {
namespace jira {

namespace {

const size_t ESCAPE = 6; // \uXXXX

//! The number in the \uXXXX that stands there; 0 if there is none, or a zero.
uint32_t UnitAt(const std::string &json, size_t at) {
	if (at + ESCAPE > json.size() || json[at] != '\\' || json[at + 1] != 'u') {
		return 0;
	}
	uint32_t unit = 0;
	for (size_t i = at + 2; i < at + ESCAPE; i++) {
		const char c = json[i];
		const char lower = static_cast<char>(c | 0x20);
		if (c >= '0' && c <= '9') {
			unit = unit * 16 + static_cast<uint32_t>(c - '0');
		} else if (lower >= 'a' && lower <= 'f') {
			unit = unit * 16 + static_cast<uint32_t>(lower - 'a' + 10);
		} else {
			return 0;
		}
	}
	return unit;
}

bool IsFirstHalf(uint32_t unit) {
	return unit >= 0xD800 && unit <= 0xDBFF;
}

bool IsSecondHalf(uint32_t unit) {
	return unit >= 0xDC00 && unit <= 0xDFFF;
}

} // namespace

size_t ReplaceHalfSurrogates(std::string &json) {
	size_t replaced = 0;
	for (size_t at = json.find('\\'); at != std::string::npos; at = json.find('\\', at)) {
		const auto unit = UnitAt(json, at);
		if (IsFirstHalf(unit) && IsSecondHalf(UnitAt(json, at + ESCAPE))) {
			at += 2 * ESCAPE;
		} else if (IsFirstHalf(unit) || IsSecondHalf(unit)) {
			json.replace(at, ESCAPE, "\\ufffd");
			at += ESCAPE;
			replaced++;
		} else {
			at += 2; // the backslash and what it stands before, which can be a backslash too
		}
	}
	return replaced;
}

} // namespace jira
} // namespace duckdb
