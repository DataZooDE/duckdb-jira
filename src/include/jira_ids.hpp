// Ids and keys of issues, a small set for many ids, and the projects that an ATTACH is limited to.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace duckdb {
namespace jira {

//! Digits, no leading zero, at most 18. id is only written on success.
bool ParseIssueId(const std::string &text, uint64_t &id);

//! SUP-12, in any case, as Jira ignores it. Wider than Jira Cloud's own rule for project keys, because a text that is
//! refused here counts as one that no issue has.
bool IsIssueKey(const std::string &text);

//! A compressed bitmap: about 8 KB per 65,536 neighbouring ids, 2 to 4 bytes per id where they are scattered.
class IdSet {
public:
	//! False: was there already.
	bool Insert(uint64_t id);
	size_t Size() const {
		return size;
	}
	//! Of the heap, as far as it can be known: with the nodes of the map, without what the allocator adds.
	size_t Bytes() const;

private:
	//! The ids that share all but their last 16 bits: sorted while they are few, then one bit for each possible id.
	using Chunk = std::vector<uint16_t>;

	std::map<uint64_t, Chunk> chunks;
	size_t size = 0;
};

//! PROJECTS of an ATTACH; empty: all projects. Both functions throw std::logic_error instead of answering by keys
//! without ids or by an id that is none: the limit, or the rows, would be lost without a word.
struct ProjectScope {
	std::vector<std::string> ids, keys;

	bool Allows(const std::string &project_id) const;
	//! "project IN (10000, 10001)", empty if all.
	std::string Condition() const;
};

} // namespace jira
} // namespace duckdb
