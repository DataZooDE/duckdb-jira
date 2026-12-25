// One run of jira_sync for the table issues: package S7 of docs/design/sync.md, where 4 has the steps.
//
// What is read and what is known about the ids lies in temporary tables of the internal connection. The target changes
// in SyncStore::Apply alone, which comes last: whatever fails before it leaves the mirror as it was.
#include "jira_sync.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb_compat.hpp"

#include "jira_jql_check.hpp"
#include "jira_sync_source.hpp"
#include "jira_time.hpp"
#include "jira_unread.hpp"

#include <algorithm>
#include <random>
#include <stdexcept>

namespace duckdb {
namespace jira {

namespace {

// Temporary tables besides those of the store, all with the column issue_id.
const char *const MIRRORED = "_jira_mirrored"; //!< also project_id: what the target has now; empty for a full run
const char *const WAITING = "_jira_waiting";   //!< the last run left them to this one
const char *const LISTED = "_jira_listed";     //!< what the query lists now
const char *const UNREAD = "_jira_unread";     //!< asked for and not delivered, since the table was emptied
const char *const WANTED = "_jira_wanted";     //!< to be read by id
const char *const JUDGED = "_jira_judged"; //!< mirrored or waiting, and it is not known whether they still belong here
//! A column more in READ_ROWS: the project of each issue, which `fields` need not name.
const char *const PROJECT = "_jira_project";
const char *const IDS = "_jira_ids"; //!< a variable

const size_t MOST_IDS_READ = 10000; // by one statement
const size_t NAMED = 5;             // ids in a note; the others are counted
const int64_t MINUTE = 60LL * 1000000;
const int64_t SHORT_OVERLAP = 10 * MINUTE; // the search was seen 2 to 6 minutes behind (J-34)
const int64_t WEST_OF_UTC = 12 * 60;       // minutes: no time zone is farther behind
const size_t ANY_NUMBER = static_cast<size_t>(-1);

[[noreturn]] void Refuse(const string &text) {
	throw InvalidInputException("%s", "jira_sync: " + text);
}

[[noreturn]] void Mistake(const string &what) {
	Refuse("a mistake in the extension, please report it: " + what);
}

string NewRunId() {
	std::random_device random;
	char text[17];
	snprintf(text, sizeof(text), "%08x%08x", random(), random());
	return text;
}

string Only(const string &table) {
	return "(SELECT issue_id FROM " + table + ")";
}

string Issues(size_t count) {
	return to_string(count) + (count == 1 ? " issue" : " issues");
}

string Named(const std::vector<std::string> &ids) {
	string text;
	for (size_t i = 0; i < ids.size() && i < NAMED; i++) {
		text += (i > 0 ? ", " : "") + ids[i];
	}
	return text + (ids.size() > NAMED ? " and " + to_string(ids.size() - NAMED) + " more" : "");
}

std::vector<SyncColumn> ColumnsOf(const Metadata &metadata) {
	std::vector<SyncColumn> columns;
	for (idx_t i = 0; i < metadata.columns.size(); i++) {
		columns.push_back(
		    {metadata.columns[i].name, metadata.columns[i].field_id, metadata.types[i].ToString(), false});
	}
	return columns;
}

//! Issues that a run did not find, by what becomes of them. Those that are not mirrored are only of interest if they
//! are to be read again.
struct Verdicts {
	std::vector<std::string> keep, deleted, left;  //!< the last two: also DROPPED ones
	std::vector<std::string> unclear, unclear_new; //!< CONTRADICTION: mirrored, not mirrored
	std::map<string, size_t> archived; //!< by the id of the project that is archived; "": the issue itself is
	size_t left_query = 0, kept_deleted = 0;
};

class IssueRun {
public:
	IssueRun(ClientContext &context, const SyncCall &call)
	    : context(context), call(call), options(call.options), scope(call.attached.options.projects),
	      mirror(call.target.Text()), parts(SplitJql(call.options.query)),
	      start(BeginSync(context, call.attached, call.options.query, parts)), sql(context),
	      unread(UnreadIssues::Listen(sql.Context())), store(context, sql, call.target) {
	}

	SyncResult Run() {
		auto &record = result.record;
		record.run_id = NewRunId();
		try {
			stored = store.Claim(record.run_id, [this](const StoredMirror &found) { Decide(found); });
		} catch (std::invalid_argument &error) {
			Refuse(error.what());
		}
		try {
			Work();
		} catch (std::exception &error) {
			Fail(error);
		}
		return result;
	}

private:
	//! In a transaction of the store: asks nobody anything. Can be called again.
	void Decide(const StoredMirror &found) {
		const auto available = ColumnsOf(*start.metadata);
		const auto wanted = options.some_fields ? options.fields : std::vector<std::string>();
		projects = ProjectChange();
		columns = ColumnPlan();
		binding = Binding();
		binding.site = HostOf(start.site->Login().origin);
		binding.user = start.me.account_id;
		binding.table = call.table;
		binding.query = options.query;
		binding.project_ids = scope.ids;
		binding.project_keys = scope.keys;
		binding.adf = call.attached.options.rich_text == RichText::ADF;
		binding.all_fields = !options.some_fields;
		if (found.exists && !options.full) {
			string error;
			if (!SameSource(found.binding, binding, mirror, error)) {
				throw std::invalid_argument(error);
			}
			columns = PlanColumns(found.binding.columns, available, wanted, call.table, mirror);
			binding.columns = columns.columns;
			if (!SameMirror(found.binding, binding, options.accept_missing_projects, mirror, error, projects)) {
				throw std::invalid_argument(error);
			}
		}
		kind = KindOfRun(options, found.exists ? &found.state : nullptr, found.rows_now, columns.added, projects,
		                 start.server_time, mirror);
		if (kind.full) {
			columns = PlanColumns({}, available, wanted, call.table, mirror);
			binding.columns = columns.columns;
		}
		result.record.mode = kind.full ? "full" : kind.refresh ? "refresh" : "incremental";
	}

	[[noreturn]] void Fail(const std::exception &error) {
		const auto text = ErrorData(error).RawMessage();
		try {
			store.CheckClaim(); // a run that lost it was interrupted, which says nothing
		} catch (std::exception &lost) {
			store.Release(result.record, ErrorData(lost).RawMessage());
			throw;
		}
		if (dynamic_cast<const std::invalid_argument *>(&error)) {
			store.Release(result.record, "jira_sync: " + text);
			Refuse(text);
		}
		store.Release(result.record, text);
		throw; // the one that Run caught
	}

	void Work() {
		Prepare();
		ReadChanged();
		FindUnknown();
		auto verdicts = Judge();
		ReadKept(verdicts);
		CheckQuery();
		Allow();
		Finish(verdicts);
	}

	// --- what the mirror has

	void Prepare() {
		store.Stage(columns);
		auto &fields = start.metadata->columns;
		const auto project = std::find_if(fields.begin(), fields.end(),
		                                  [](const FieldColumn &field) { return field.field_id == "project"; });
		if (project == fields.end()) {
			throw IOException("Jira answered GET /rest/api/3/field without the field project");
		}
		project_name = project->name;
		const auto type = start.metadata->types[static_cast<idx_t>(project - fields.begin())].ToString();
		sql.Run("ALTER TABLE " + string(READ_ROWS) + " ADD COLUMN " + Quote(PROJECT) + " " + type);
		for (auto table : {WAITING, LISTED, UNREAD, WANTED, JUDGED}) {
			sql.Run("CREATE OR REPLACE TEMPORARY TABLE " + string(table) + " (issue_id VARCHAR)");
		}
		sql.Run("CREATE OR REPLACE TEMPORARY TABLE " + string(MIRRORED) + " (issue_id VARCHAR, project_id VARCHAR)");
		if (kind.full) { // nothing of the mirror stays, so nothing is compared with it
			return;
		}
		const auto covered = Quote(call.target.db) + "._jira.sync_issues WHERE target = " + Literal(call.target.Key());
		const auto target = Quote(call.target.db) + "." + Quote(call.target.schema) + "." + Quote(call.target.table);
		sql.Run("INSERT INTO " + string(MIRRORED) +
		        " SELECT t.id, any_value(c.project_id) FROM (SELECT DISTINCT id FROM " + target +
		        " WHERE id IS NOT NULL) t LEFT JOIN (SELECT issue_id, project_id FROM " + covered +
		        ") c ON c.issue_id = t.id GROUP BY t.id");
		sql.Run("INSERT INTO " + string(WAITING) + " SELECT DISTINCT issue_id FROM " + covered + " AND read_again");
	}

	// --- reading

	string Table() const {
		return Quote(call.attached.name) + ".main.issues";
	}

	//! The first of the three things that every run does. Everything if there is no lower bound.
	void ReadChanged() {
		const auto watermark = stored.state.watermark;
		if (!kind.full && watermark != NO_TIME && watermark > options.overlap) {
			changed_since = watermark - options.overlap;
		} // otherwise from 1970 on
		string where;
		if (!kind.refresh && changed_since != NO_TIME) {
			where = " WHERE s.\"updated\" >= " + Value::TIMESTAMPTZ(timestamp_tz_t(changed_since)).ToSQLString();
		}
		Read(parts.where.empty() ? Table()
		                         : "jira_query(" + Literal(call.attached.name) + ", " + Literal(options.query) + ")",
		     where, ANY_NUMBER);
		// Not that of issues which are read by their ids: the search can be behind for others that changed before them.
		const auto newest = sql.One("SELECT max(\"updated\") FROM " + string(READ_ROWS));
		newest_read = newest.IsNull() ? NO_TIME : newest.GetValue<timestamp_tz_t>().value;
	}

	void Read(const string &source, const string &where, size_t asked) {
		string into, from;
		for (auto &column : columns.columns) {
			into += column.gone ? "" : Quote(column.name) + ", ";
		}
		for (auto &name : columns.read) {
			from += "s." + Quote(name) + ", ";
		}
		try {
			sql.Run("INSERT INTO " + string(READ_ROWS) + " (" + into + Quote(PROJECT) + ") SELECT " + from + "s." +
			        Quote(project_name) + " FROM " + source + " AS s" + where);
		} catch (std::exception &error) {
			const ErrorData data(error);
			const string other = "jira_query: ";
			if (!StringUtil::StartsWith(data.RawMessage(), other)) {
				throw;
			}
			ErrorData(data.Type(), "jira_sync: " + data.RawMessage().substr(other.size())).Throw();
		}
		const auto report = unread->Take();
		if (!report.complete || (asked != ANY_NUMBER && report.asked != asked)) {
			Mistake("it is not known whether all issues were read");
		}
		CheckNames();
		if (!report.ids.empty()) { // one can have come all the same, if it was listed twice
			Insert(UNREAD, {report.ids.begin(), report.ids.end()});
			sql.Run("DELETE FROM " + string(READ_ROWS) + " WHERE id IN " + Only(UNREAD));
		}
		store.CheckClaim();
	}

	//! The scan finds a field by the name that it has at that moment.
	void CheckNames() {
		const auto now = MetadataOf(context, *start.site, call.attached.options.rich_text);
		if (now == start.metadata) {
			return;
		}
		std::map<string, string> ids;
		for (auto &column : now->columns) {
			ids[column.name] = column.field_id;
		}
		size_t at = 0;
		bool same = ids[project_name] == "project";
		for (auto &column : columns.columns) {
			same = same && (column.gone || ids[columns.read[at++]] == column.field_id);
		}
		if (!same) {
			throw IOException("jira_sync: fields were renamed in Jira while they were read. Run the statement again");
		}
	}

	void ReadWanted() {
		const auto count = Count(WANTED);
		for (size_t first = 0; first < count; first += MOST_IDS_READ) {
			sql.Run("SET VARIABLE " + string(IDS) + " = (SELECT list(issue_id) FROM (FROM " + WANTED +
			        " ORDER BY issue_id LIMIT " + to_string(MOST_IDS_READ) + " OFFSET " + to_string(first) + "))");
			Read(Table(), " WHERE s.\"id\" IN getvariable('" + string(IDS) + "')",
			     MinValue<size_t>(MOST_IDS_READ, count - first));
		}
	}

	// --- comparing the ids

	//! The second thing: reads what the query lists and the mirror does not have. Then JUDGED has every issue of which
	//! nobody can say yet whether it still belongs here.
	void FindUnknown() {
		const auto missing = [](const string &table) {
			return "issue_id NOT IN " + Only(table);
		};
		const auto not_read = "issue_id NOT IN (SELECT id FROM " + string(READ_ROWS) + ")";
		if (kind.compare) {
			ListIssueIds(context, start, scope, parts,
			             [this](const std::vector<std::string> &ids) { Insert(LISTED, ids); });
			sql.Run("INSERT INTO " + string(WANTED) + " SELECT DISTINCT issue_id FROM " + LISTED + " WHERE (" +
			        missing(MIRRORED) + " OR issue_id IN " + Only(WAITING) + ") AND " + not_read + " AND " +
			        missing(UNREAD));
			ReadWanted();
			sql.Run("INSERT INTO " + string(JUDGED) + " SELECT issue_id FROM (SELECT issue_id FROM " + MIRRORED +
			        " UNION SELECT issue_id FROM " + WAITING + ") WHERE " + missing(LISTED) + " AND " + not_read);
		} else if (!kind.full) {
			sql.Run("INSERT INTO " + string(JUDGED) + " SELECT issue_id FROM " + WAITING + " WHERE " + not_read);
			FindChangedOthers();
		}
		sql.Run("INSERT INTO " + string(JUDGED) + " SELECT issue_id FROM " + UNREAD);
	}

	//! Without a comparison: the mirrored issues that changed in the window and that the query did not bring.
	void FindChangedOthers() {
		if (parts.where.empty() && scope.ids.empty()) {
			return; // no change leads out of all issues
		}
		JqlParts changed;
		if (changed_since != NO_TIME) {
			// JQL has the time zone of the user, which nobody reads: the earliest it can mean
			string minute;
			if (!FormatJqlMinute(FloorDiv(changed_since, MINUTE) - WEST_OF_UTC, minute)) {
				Mistake("no text for the time of the last run");
			}
			changed.where = "updated >= \"" + minute + "\"";
		}
		ListIssueIds(context, start, ProjectScope(), changed,
		             [this](const std::vector<std::string> &ids) { Insert(LISTED, ids); });
		const auto others = Ids("SELECT issue_id FROM " + string(MIRRORED) + " WHERE issue_id IN " + Only(LISTED) +
		                        " AND issue_id NOT IN (SELECT id FROM " + READ_ROWS + ")");
		const auto found = FetchExisting(context, start, others);
		std::vector<std::string> judged;
		for (auto &id : others) {
			const auto issue = found.find(id);
			const bool before =
			    issue != found.end() && issue->second.updated != NO_TIME && issue->second.updated < changed_since;
			if (!before) {
				judged.push_back(id);
			}
		}
		Insert(JUDGED, judged);
	}

	// --- what became of them

	Verdicts Judge() {
		Verdicts verdicts;
		losses = Losses();
		losses.covered = Count(MIRRORED);
		const auto ids = Ids("SELECT DISTINCT issue_id FROM " + string(JUDGED));
		sql.Run("DELETE FROM " + string(UNREAD));
		if (ids.empty()) {
			return verdicts;
		}
		const auto existing = FetchExisting(context, start, ids);
		const auto matching = FindReconciled(context, start, scope, parts, ids);
		seen = ProjectsNow(context, start); // after both
		std::map<string, string> mirrored;  // the project of each
		for (auto &row : sql.Run("SELECT issue_id, coalesce(project_id, '') FROM " + string(MIRRORED) +
		                         " WHERE issue_id IN " + Only(JUDGED))) {
			mirrored[row[0].ToString()] = row[1].ToString();
		}
		for (auto &id : ids) {
			const auto issue = existing.find(id);
			const auto here = mirrored.find(id);
			const bool is_mirrored = here != mirrored.end();
			Evidence evidence = {};
			evidence.fetched = issue != existing.end();
			evidence.matches = matching.count(id) > 0;
			const auto project = evidence.fetched ? issue->second.project_id : is_mirrored ? here->second : string();
			const auto now = seen.find(project);
			const bool project_archived = now != seen.end() && now->second.archived;
			evidence.in_scope = evidence.fetched && scope.Allows(project);
			evidence.archived = project_archived || (evidence.fetched && issue->second.archived);
			evidence.dropped = projects.dropped.count(project) > 0;

			switch (FateOf(evidence, !parts.where.empty())) {
			case Fate::KEEP:
				verdicts.keep.push_back(id);
				break;
			case Fate::CONTRADICTION:
				(is_mirrored ? verdicts.unclear : verdicts.unclear_new).push_back(id);
				break;
			case Fate::ARCHIVED:
				if (is_mirrored) {
					verdicts.archived[project_archived ? project : string()]++;
				} else {
					verdicts.left.push_back(id); // no search finds it, so it cannot arrive any more
				}
				break;
			case Fate::LEFT:
				verdicts.left.push_back(id);
				verdicts.left_query += is_mirrored ? 1 : 0;
				break;
			case Fate::DROPPED:
				verdicts.left.push_back(id);
				losses.dropped[project] += is_mirrored ? 1 : 0;
				break;
			case Fate::DELETED:
				if (is_mirrored && options.deletes == "none") {
					verdicts.kept_deleted++;
					break;
				}
				verdicts.deleted.push_back(id);
				if (is_mirrored) {
					auto &lost = losses.by_project[project];
					lost.key = KeyOf(project);
					lost.hidden = now == seen.end();
					lost.deleted++;
				}
				break;
			}
		}
		losses.left = verdicts.left_query;
		return verdicts;
	}

	//! For texts; empty if nobody knows it.
	string KeyOf(const string &project) const {
		const auto now = seen.find(project);
		if (now != seen.end()) {
			return now->second.key;
		}
		const auto then = stored.project_keys.find(project);
		return then == stored.project_keys.end() ? string() : then->second;
	}

	//! They are there though the search did not list or bring them. Afterwards UNREAD has those that do not come at
	//! all.
	void ReadKept(const Verdicts &verdicts) {
		sql.Run("DELETE FROM " + string(WANTED));
		Insert(WANTED, verdicts.keep);
		ReadWanted();
	}

	// --- whether it may be stored

	//! A sprint or a field that the query names can be gone by now. Then it finds nothing, without an error (J-6):
	//! changes are missing, and issues seem to have left it.
	void CheckQuery() {
		if (!parts.where.empty()) {
			CheckJql(context, *start.site, "jira_sync", options.query, parts);
		}
	}

	void Allow() {
		if (kind.full) {
			const auto rows = stored.rows_now;
			if (stored.exists && rows > 0 && Count(READ_ROWS) == 0 && !options.accept_empty) {
				throw std::invalid_argument("full := true found no issue and would empty " + mirror + ", which has " +
				                            to_string(rows) + ". If that is right: accept_empty := true");
			}
			return;
		}
		losses.arriving = static_cast<size_t>(
		    sql.One("SELECT count(DISTINCT id) FROM " + string(READ_ROWS) + " WHERE id NOT IN " + Only(MIRRORED))
		        .GetValue<int64_t>());
		CheckLosses(losses, options, mirror, start.site->Login().secret_name);
	}

	void Finish(const Verdicts &verdicts) {
		sql.Run("INSERT INTO " + string(READ_ISSUES) +
		        " SELECT id, coalesce(arg_max(project_id, updated), any_value(project_id)), "
		        "max(updated) FROM (SELECT id, struct_extract(" +
		        Quote(PROJECT) +
		        ", 'id') AS project_id, \"updated\" AS "
		        "updated FROM " +
		        READ_ROWS + ") GROUP BY id");
		if (!kind.full) {
			InsertGone(verdicts.left, false);
			InsertGone(verdicts.deleted, true);
		}
		sql.Run("INSERT INTO " + string(READ_AGAIN) + " SELECT DISTINCT issue_id FROM " + UNREAD);
		Insert(READ_AGAIN, verdicts.unclear);
		Insert(READ_AGAIN, verdicts.unclear_new);

		ApplyPlan plan;
		plan.kind = kind;
		plan.binding = binding;
		plan.columns = columns;
		plan.state = stored.state;
		plan.state.watermark = NextWatermark(kind, stored.state.watermark, newest_read, start.server_time);
		if (kind.full || kind.compare) {
			plan.state.last_reconcile = start.server_time;
		}
		if (kind.full || kind.refresh) {
			plan.state.last_refresh = start.server_time;
		}
		plan.changed_since = changed_since;
		plan.project_keys = ProjectKeys();

		auto &record = result.record;
		record.rows_read = static_cast<int64_t>(Count(READ_ISSUES));
		record.deletes_by = kind.compare && options.deletes != "none" ? "reconcile" : "none";
		record.note = Notes(verdicts);
		result.watermark = plan.state.watermark;
		result.conversion_failures = sql.One("SELECT count(*) FROM jira_conversion_failures()").GetValue<int64_t>();
		store.Apply(plan, record);
	}

	//! For the texts of later runs, when nobody can ask Jira for them any more.
	std::map<string, string> ProjectKeys() {
		auto keys = kind.full ? std::map<string, string>() : stored.project_keys;
		for (auto &row :
		     sql.Run("SELECT project.id, arg_max(project.key, updated) FROM (SELECT " + Quote(PROJECT) +
		             " AS project, coalesce(\"updated\", TIMESTAMPTZ '1970-01-01 00:00:00+00') AS updated FROM " +
		             READ_ROWS + ") WHERE project.id IS NOT NULL AND project.key IS NOT NULL GROUP BY ALL")) {
			keys[row[0].ToString()] = row[1].ToString();
		}
		for (auto &project : seen) {
			const auto known = keys.find(project.first);
			if (known != keys.end()) {
				known->second = project.second.key;
			}
		}
		return keys;
	}

	string Notes(const Verdicts &verdicts) {
		std::vector<string> notes;
		const auto add = [&](const string &note) {
			if (!note.empty()) {
				notes.push_back(note);
			}
		};
		add(kind.note);
		for (auto &note : columns.notes) {
			add(note);
		}
		add(NoteOfDropped(projects, losses));
		if (verdicts.left_query > 0) {
			add(Issues(verdicts.left_query) + " left the query");
		}
		if (verdicts.kept_deleted > 0) {
			const bool one = verdicts.kept_deleted == 1;
			add(Issues(verdicts.kept_deleted) + (one ? " is" : " are") + " gone from Jira and " +
			    (one ? "was" : "were") + " kept (deletes := 'none')");
		}
		for (auto &archived : verdicts.archived) {
			const bool one = archived.second == 1;
			if (archived.first.empty()) {
				add(to_string(archived.second) + " archived " +
				    (one ? "issue stays as it is" : "issues stay as they are"));
			} else {
				add("project " + KeyOf(archived.first) + " is archived: its " + Issues(archived.second) +
				    (one ? " stays as it is" : " stay as they are"));
			}
		}
		add(NoteOfUnclear(verdicts.unclear, true));
		add(NoteOfUnclear(verdicts.unclear_new, false));
		const auto unread_here = " FROM " + string(UNREAD) + " WHERE issue_id ";
		add(NoteOfUnread(Ids("SELECT DISTINCT issue_id" + unread_here + "IN " + Only(MIRRORED)), true));
		add(NoteOfUnread(Ids("SELECT DISTINCT issue_id" + unread_here + "NOT IN " + Only(MIRRORED)), false));
		if (options.overlap < SHORT_OVERLAP) {
			add("overlap is less than 10 minutes: Jira's search was seen 2 to 6 minutes behind");
		}
		return StringUtil::Join(vector<string>(notes.begin(), notes.end()), "; ");
	}
	static string WhatNow(size_t count, bool mirrored) {
		const bool one = count == 1;
		return string(one ? "it " : "they ") +
		       (mirrored ? (one ? "stays" : "stay") : (one ? "is missing here" : "are missing here")) +
		       ", and the next run reads " + (one ? "it" : "them") + " again";
	}
	static string NoteOfUnclear(const std::vector<std::string> &ids, bool mirrored) {
		return ids.empty() ? string()
		                   : "Jira gave two answers about " + Issues(ids.size()) + " (" + Named(ids) + "); " +
		                         WhatNow(ids.size(), mirrored);
	}
	static string NoteOfUnread(const std::vector<std::string> &ids, bool mirrored) {
		return ids.empty() ? string()
		                   : "Jira left out " + Issues(ids.size()) + " without saying why (" + Named(ids) + "); " +
		                         WhatNow(ids.size(), mirrored);
	}

	// --- the temporary tables

	void Insert(const string &table, const std::vector<std::string> &ids, const string &more = "") {
		for (size_t first = 0; first < ids.size(); first += MOST_IDS_READ) {
			string list;
			for (size_t i = first; i < ids.size() && i < first + MOST_IDS_READ; i++) {
				list += (list.empty() ? "" : ", ") + Literal(ids[i]);
			}
			sql.Run("INSERT INTO " + table + " SELECT unnest([" + list + "])" + more);
		}
	}
	void InsertGone(const std::vector<std::string> &ids, bool deleted) {
		Insert(GONE_ISSUES, ids, deleted ? ", true" : ", false");
	}
	size_t Count(const string &table) {
		return static_cast<size_t>(sql.One("SELECT count(*) FROM " + table).GetValue<int64_t>());
	}
	//! The older ones first.
	duckdb::vector<string> Ids(const string &select) {
		duckdb::vector<string> ids;
		for (auto &row : sql.Run("SELECT issue_id FROM (" + select + ") ORDER BY length(issue_id), issue_id")) {
			ids.push_back(row[0].ToString());
		}
		return ids;
	}

	ClientContext &context;
	const SyncCall &call;
	const SyncOptions &options;
	const ProjectScope &scope;
	const string mirror; //!< for texts
	const JqlParts parts;
	const SyncStart start;
	Internal sql;
	const shared_ptr<UnreadIssues> unread;
	SyncStore store; //!< after `sql`, which it uses until it is destroyed

	StoredMirror stored;
	Binding binding;
	ColumnPlan columns;
	ProjectChange projects;
	RunKind kind = {};
	string project_name;             //!< of the column in Jira
	int64_t changed_since = NO_TIME; //!< where the window of changes begins
	int64_t newest_read = NO_TIME;
	std::map<string, SeenProject> seen; //!< empty if nothing had to be judged
	Losses losses = {};
	SyncResult result;
};

} // namespace

SyncResult RunSync(ClientContext &context, const SyncCall &call) {
	if (call.table != SyncTable::ISSUES) {
		throw NotImplementedException("jira_sync: this version mirrors issues; " + string(NameOf(call.table)) +
		                              " are not built yet");
	}
	return IssueRun(context, call).Run();
}

} // namespace jira
} // namespace duckdb
