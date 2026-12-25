// How many issues are asked for at once, and what is left to ask for when an answer was too heavy or incomplete.
#pragma once

#include <cstddef>
#include <deque>
#include <string>
#include <vector>

#include "jira_columns.hpp"

namespace duckdb {
namespace jira {

//! What Jira gives of any field, in one issue/bulkfetch.
constexpr size_t ISSUES_OF_ANY_FIELD = 100;

//! Sizes of the first blocks, and at most.
struct BlockRule {
	size_t first, most;
};

//! 1000/1000 for simple fields, 200/1000 with rich text or JSON, 100/100 where Jira takes no more. `columns` are those
//! that are read; the field project is asked for besides, and counted here.
BlockRule RuleFor(const std::vector<FieldColumn> &columns);

//! Aims at 8 MB, by what the issues seen so far weighed.
size_t NextBlock(const BlockRule &rule, size_t issues_seen, size_t bytes_seen);

//! The work of one block: what is still to be asked for. After Next() the answer is either complete, or one of Halve()
//! and Again() says what of it is missing; then comes Next() again.
class BlockPlan {
public:
	//! An id that is there twice is asked for once.
	BlockPlan(std::vector<std::string> ids, size_t size);
	//! Empty: done.
	std::vector<std::string> Next();
	//! Nothing of the answer could be used, as it was too large or too slow. Both halves come next, in their order.
	//! False: a single issue is left, or nothing is open.
	bool Halve();
	//! These, all of the block asked for last, could not be delivered. They come after everything else: once in blocks
	//! of a tenth of their block, then alone, so each is asked for three times whatever the size of the block was.
	//! False: they failed alone already, or nothing is open; there is no other try then.
	bool Again(const std::vector<std::string> &ids);

private:
	enum class Round { FIRST, TENTHS, ALONE };
	struct Piece {
		std::vector<std::string> ids;
		Round round = Round::FIRST;
	};

	void Add(const std::vector<std::string> &ids, size_t size, Round round);

	std::deque<Piece> waiting;
	Piece open; //!< asked for last; empty when it is settled
};

} // namespace jira
} // namespace duckdb
