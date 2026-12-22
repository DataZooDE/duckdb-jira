#include "jira_utf8.hpp"

namespace duckdb {
namespace jira {

bool NextCodePoint(const std::string &text, size_t &pos, uint32_t &code_point) {
	const auto lead = static_cast<unsigned char>(text[pos++]);
	if (lead < 0x80) {
		code_point = lead;
		return true;
	}
	const int more = lead >= 0xF0 ? 3 : lead >= 0xE0 ? 2 : 1;
	if (lead < 0xC2 || lead > 0xF4) {
		return false;
	}
	uint32_t cp = lead & (0x3F >> more);
	for (int i = 0; i < more; i++) {
		if (pos == text.size() || (static_cast<unsigned char>(text[pos]) & 0xC0) != 0x80) {
			return false;
		}
		cp = (cp << 6) | (static_cast<unsigned char>(text[pos++]) & 0x3F);
	}
	if ((more == 2 && cp < 0x800) || (more == 3 && cp < 0x10000) || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
		return false;
	}
	code_point = cp;
	return true;
}

} // namespace jira
} // namespace duckdb
