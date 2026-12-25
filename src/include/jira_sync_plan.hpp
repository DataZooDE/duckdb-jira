// The decisions of a run of jira_sync, without DuckDB and without a request (docs/design/sync.md, 3 and 4).
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "jira_sync_options.hpp"

namespace duckdb {
namespace jira {

//! Times are microseconds since 1970 in UTC; this one stands for none.
extern const int64_t NO_TIME;

struct SyncColumn {
	std::string name;     //!< in the mirror; it stays when the label changes
	std::string field_id; //!< of issues; empty for the columns of the other tables, which are fixed
	std::string type;     //!< as DuckDB writes it
	bool gone;            //!< Jira does not list the field any more: the values stay as they are
};

//! What a mirror is a mirror of. Another call on the same target is refused.
struct Binding {
	std::string site, user; //!< host; account id
	SyncTable table;
	std::string query;
	std::vector<std::string> project_ids, project_keys; //!< PROJECTS of the ATTACH; keys only for texts
	bool adf;                                           //!< RICH_TEXT 'adf'
	bool all_fields;
	std::vector<SyncColumn> columns;
};

//! What the state says about the last run that committed.
struct MirrorState {
	int64_t watermark, last_reconcile, last_refresh;
	int64_t rows; //!< of the target
};

//! False with a text if they are not mirrors of the same: site, table, user, query, rich text. To be asked
//! before PlanColumns, which would otherwise complain about the columns of another table or the type of another
//! RICH_TEXT.
bool SameSource(const Binding &then, const Binding &now, const std::string &target, std::string &error);

//! How PROJECTS differs from the last run. Keys by id.
struct ProjectChange {
	std::map<std::string, std::string> added, dropped;
};

//! SameSource, the same fields, and projects that a run can follow. `now.columns` are those of PlanColumns. Fields are
//! compared by id, fields and projects without regard to order. If at least one project is the same, others may be new;
//! those that are missing must be in `accepted` (accept_missing_projects: keys or ids). A mirror of all projects and
//! one of some are never the same: nobody can tell which ones are missing. After the run `now` is the binding.
bool SameMirror(const Binding &then, const Binding &now, const std::vector<std::string> &accepted,
                const std::string &target, std::string &error, ProjectChange &projects);

struct ColumnPlan {
	std::vector<SyncColumn> columns; //!< of the target after the run, `gone` ones too
	std::vector<std::string> read;   //!< name in Jira of each column that is not gone, in the same order
	std::vector<std::string> added;  //!< new, or back again: they need a refresh. Empty if nothing was mirrored yet
	std::vector<std::string> notes;  //!< one for each column that is gone, in every run
};

//! `mirrored`: empty for a full run. `available`: the columns of the table in Jira now. `wanted`: names of the mirror,
//! which come first, or of today; empty: all but last_viewed, which is different for each user. The columns without
//! which there is no mirror (id, and key and updated or the ids of the issues) are always there. Order: as mirrored,
//! then new ones; the first time as in Jira, or those that are always there and then `wanted`. Mirrored columns that
//! are not wanted are left out, for SameMirror to see. Throws std::invalid_argument: an unknown name, a changed type.
ColumnPlan PlanColumns(const std::vector<SyncColumn> &mirrored, const std::vector<SyncColumn> &available,
                       const std::vector<std::string> &wanted, SyncTable table, const std::string &target);

struct RunKind {
	bool full;        //!< nothing of the mirror is kept
	bool refresh;     //!< everything is read, and the differences are applied
	bool compare;     //!< the ids are compared; always with refresh, and if a project was dropped; never with full
	std::string note; //!< why there is a refresh that was not due; and new projects, always
};

//! `state` is null for the first run, `rows_now` is -1 if the target does not exist. `columns_added`:
//! ColumnPlan::added, and `target` as SyncTarget::Text() writes it, both for the note. A last time that lies ahead of
//! `now` by more than the span was taken from a wrong clock and counts as due.
RunKind KindOfRun(const SyncOptions &options, const MirrorState *state, int64_t rows_now,
                  const std::vector<std::string> &columns_added, const ProjectChange &projects, int64_t now,
                  const std::string &target);

//! The Date header of an answer ("Tue, 05 Jan 2027 09:30:45 GMT"). False if it is not that.
bool ParseHttpDate(const std::string &text, int64_t &utc_micros);

//! The newest `updated` that was read, but not later than Jira's clock at the start of the run. Never earlier than
//! before, unless this run read everything: then the old one counts for nothing, so that a wrong one heals. NO_TIME, if
//! such a run found no issue: the next one has no lower bound, and must not compare with NULL.
int64_t NextWatermark(const RunKind &kind, int64_t before, int64_t newest_read, int64_t started);

//! What becomes of a mirrored issue that a run did not find.
enum class Fate {
	KEEP,         //!< it belongs here, and the search was behind: read it again by its id
	ARCHIVED,     //!< it stays as it is
	LEFT,         //!< it is there and is not meant by the query or PROJECTS any more
	DROPPED,      //!< its project was taken out of PROJECTS, with consent: it goes, archived or not, also with 'none'
	DELETED,      //!< or hidden from this user: neither of the two proofs has it
	CONTRADICTION //!< the proofs disagree: it stays, and is read again
};

struct Evidence {
	bool fetched;  //!< issue/bulkfetch brought it
	bool matches;  //!< the reconciled search for the query has it
	bool in_scope; //!< fetched, and its project is one of PROJECTS (or there are none)
	bool archived; //!< itself, or its project
	bool dropped;  //!< its project is in ProjectChange::dropped: that of now if fetched, else that of the mirror
};

Fate FateOf(const Evidence &evidence, bool has_query);

//! A project of the mirror with DELETED issues.
struct LostProject {
	std::string key; //!< for texts and for the consent; another project can have the same one by now
	size_t deleted;
	bool hidden; //!< the user does not see the project any more
};

//! Issues that would be removed.
struct Losses {
	size_t covered;                                //!< issues of the mirror before the run
	std::map<std::string, LostProject> by_project; //!< by id; "" if the project is not known
	std::map<std::string, size_t> dropped;         //!< DROPPED ones, by the id of the project
	size_t left;                                   //!< LEFT ones: no loss
	size_t arriving;                               //!< issues that are new to the mirror in this run
};

//! Throws std::invalid_argument if the options do not allow them. LEFT issues need no consent, and with deletes 'none'
//! DELETED ones do not count: the caller does not remove them then. Issues of an accepted project do not count for the
//! limit. accept_empty is needed, and enough, if none of the issues that stay in PROJECTS is left in Jira, or if the
//! mirror would end empty and lost issues other than LEFT ones. `secret` is for the texts.
void CheckLosses(const Losses &losses, const SyncOptions &options, const std::string &target,
                 const std::string &secret);

//! What the run says about the projects that were dropped; empty if none were.
std::string NoteOfDropped(const ProjectChange &projects, const Losses &losses);

//! The change ids of an issue that the mirror has and Jira did not bring: an issue's history only grows, so there is
//! something missing in the answer.
std::vector<std::string> MissingChanges(const std::vector<std::string> &mirrored, const std::vector<std::string> &read);

} // namespace jira
} // namespace duckdb
