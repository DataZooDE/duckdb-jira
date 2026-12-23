#include "jira_ids.hpp"

#include <algorithm>
#include <stdexcept>

namespace duckdb {
namespace jira {

namespace {

const size_t MAX_DIGITS = 18; // fits into BIGINT
const size_t CHUNK_BITS = 16;
const size_t BITMAP_WORDS = (size_t(1) << CHUNK_BITS) / 16;
//! A sorted list never gets as long as a bitmap, so the length tells which of the two a chunk is.
const size_t MAX_LIST = BITMAP_WORDS - 1;

bool IsLetter(char c) {
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool IsDigit(char c) {
	return c >= '0' && c <= '9';
}

bool SetBit(std::vector<uint16_t> &bitmap, uint16_t low) {
	auto &word = bitmap[low / 16];
	const auto bit = static_cast<uint16_t>(1U << (low % 16));
	const bool added = (word & bit) == 0;
	word = static_cast<uint16_t>(word | bit);
	return added;
}

void CheckScope(const ProjectScope &scope) {
	if (scope.ids.empty() && !scope.keys.empty()) {
		throw std::logic_error("jira: the ids of the projects in PROJECTS are not known");
	}
	for (auto &id : scope.ids) {
		uint64_t number;
		if (!ParseIssueId(id, number)) {
			throw std::logic_error("jira: a project in PROJECTS has an id that is no number");
		}
	}
}

} // namespace

bool ParseIssueId(const std::string &text, uint64_t &id) {
	if (text.empty() || text.size() > MAX_DIGITS || text[0] == '0' || !std::all_of(text.begin(), text.end(), IsDigit)) {
		return false;
	}
	uint64_t number = 0;
	for (char c : text) {
		number = number * 10 + static_cast<uint64_t>(c - '0');
	}
	id = number;
	return true;
}

bool IsIssueKey(const std::string &text) {
	const auto dash = text.find('-');
	uint64_t number;
	return dash != std::string::npos && IsLetter(text[0]) &&
	       std::all_of(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(dash),
	                   [](char c) { return IsLetter(c) || IsDigit(c) || c == '_'; }) &&
	       ParseIssueId(text.substr(dash + 1), number);
}

bool IdSet::Insert(uint64_t id) {
	auto &chunk = chunks[id >> CHUNK_BITS];
	const auto low = static_cast<uint16_t>(id & 0xFFFF);
	if (chunk.size() == BITMAP_WORDS) {
		const bool added = SetBit(chunk, low);
		size += added;
		return added;
	}
	const auto place = std::lower_bound(chunk.begin(), chunk.end(), low);
	if (place != chunk.end() && *place == low) {
		return false;
	}
	if (chunk.size() < MAX_LIST) {
		chunk.insert(place, low);
	} else {
		Chunk bitmap(BITMAP_WORDS, 0);
		for (auto member : chunk) {
			SetBit(bitmap, member);
		}
		SetBit(bitmap, low);
		chunk = std::move(bitmap);
	}
	size++;
	return true;
}

size_t IdSet::Bytes() const {
	const size_t links = 4 * sizeof(void *); // of a node of the map: parent, two children, colour
	size_t bytes = 0;
	for (auto &chunk : chunks) {
		bytes += links + sizeof(chunk) + chunk.second.capacity() * sizeof(uint16_t);
	}
	return bytes;
}

bool ProjectScope::Allows(const std::string &project_id) const {
	if (std::find(ids.begin(), ids.end(), project_id) != ids.end()) {
		return true;
	}
	CheckScope(*this);
	return ids.empty();
}

std::string ProjectScope::Condition() const {
	CheckScope(*this);
	std::string list;
	for (auto &id : ids) {
		list += (list.empty() ? "" : ", ") + id;
	}
	return list.empty() ? "" : "project IN (" + list + ")";
}

} // namespace jira
} // namespace duckdb
