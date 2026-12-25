// Which transition leads to a status, and what to say if none or several do. No DuckDB.
#pragma once

#include <map>
#include <set>
#include <string>
#include <vector>

#include "jira_change.hpp"

namespace duckdb {
namespace jira {

struct TransitionWay {
	std::string id, name, to_id, to_name;
	//! False only if Jira says so: then there are no fields to ask for.
	bool may_have_screen = true;
	bool fields_known = false;
	std::map<std::string, std::string> on_screen; //!< field id to label
	std::set<std::string> required;               //!< of these, without a default
};

//! The ways of each issue id: from bulkfetch with expand=transitions, which has no fields. An
//! issue that Jira did not bring (issueErrors, or simply missing) is not in `out`: that is not "no way". What is in
//! `out` from the block before stays.
bool ReadWaysOfIssues(const std::string &body, std::map<std::string, std::vector<TransitionWay>> &out,
                      std::string &error);
//! The ways of one issue: from GET .../transitions?expand=transitions.fields. Both leave out what
//! is not available now, and leave `out` as it was after an error.
bool ReadWays(const std::string &body, std::vector<TransitionWay> &out, std::string &error);

struct Wish {
	std::string key, from_name, to_id, to_name; //!< `to_id` empty: only the name is known, and it must match exactly
	std::string preferred;                      //!< jira_transition: a name or an id; used only if several ways exist
	std::set<std::string> sent;                 //!< the fields that the UPDATE gives a value, without those it clears
	std::set<std::string> no_value;             //!< fields known to be empty in the issue, or cleared by the UPDATE
};

struct Choice {
	const TransitionWay *way = nullptr; //!< one of `ways`; null with a mistake
	std::string mistake;                //!< error 14, 15 or a required field, without "Nothing was sent"
	std::string advice; //!< of error 15, for behind "Nothing was sent. ": "Choose one: SET jira_transition = ..."
};
//! Not for an issue that is in the wanted status already: it needs no way, and its workflow may have none.
Choice ChooseWay(const std::vector<TransitionWay> &ways, const Wish &wish);

//! The fields of an UPDATE that also names a status, without the status itself. `edit` goes first, as it can be silent;
//! `transition` has the resolution if it is on the screen, and what the screen requires; `after` has the resolution if
//! it is not on the screen, or if the issue is in the status already (`way` null).
struct SplitFields {
	std::vector<SentField> edit, transition, after;
};
SplitFields Split(const std::vector<SentField> &fields, const TransitionWay *way);

} // namespace jira
} // namespace duckdb
