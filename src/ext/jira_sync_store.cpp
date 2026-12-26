// jira_sync_store.hpp: package S6 of docs/design/sync.md.
#include "jira_sync_store.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb_compat.hpp"

#include "jira_json.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <random>
#include <set>
#include <thread>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

const char *const READ_ROWS = "_jira_rows";
const char *const READ_ISSUES = "_jira_issues";
const char *const GONE_ISSUES = "_jira_gone";
const char *const READ_AGAIN = "_jira_again";

namespace {

const char *const CHANGED = "_jira_changed"; //!< the keys of READ_ROWS that are new or different
const char *const COVERED = "_jira_covered"; //!< the rows of sync_issues that are new or different

const int64_t GIVEN_UP_AFTER = 3 * Interval::MICROS_PER_HOUR; //!< since the last sign of life
const int CLAIM_ATTEMPTS = 12;                                //!< about a second
const int STORE_ATTEMPTS = 6;                                 //!< once, and 5 times more

[[noreturn]] void Refuse(const string &text) {
	throw InvalidInputException("%s", "jira_sync: " + text);
}

//! Another transaction got in the way of ours: a DuckDB file says so at the statement, a DuckLake at the COMMIT, and
//! one whose catalog is a SQLite file also when another process writes to that file.
bool IsConflict(const std::exception &error) {
	const ErrorData data(error);
	const auto text = StringUtil::Lower(data.RawMessage());
	if (data.Type() == ExceptionType::CATALOG || data.Type() == ExceptionType::BINDER ||
	    StringUtil::StartsWith(text, "jira_sync: ")) {
		return false; // a name in it may contain the word
	}
	return text.find("conflict") != string::npos || text.find("duplicate key") != string::npos ||
	       text.find("has been altered") != string::npos || text.find("database is locked") != string::npos;
}

//! Longer from time to time, and not the same for all who wait.
void Pause(int attempt) {
	static thread_local std::minstd_rand random {std::random_device {}()};
	const auto most = 20 * (attempt + 1);
	std::this_thread::sleep_for(std::chrono::milliseconds(most / 2 + static_cast<int>(random() % most)));
}

int64_t Now() {
	return Timestamp::GetCurrentTimestamp().value;
}

string Time(int64_t micros) {
	return micros == NO_TIME ? "NULL" : Value::TIMESTAMPTZ(timestamp_tz_t(micros)).ToSQLString();
}

int64_t TimeOf(const Value &value) {
	return value.IsNull() ? NO_TIME : value.GetValue<timestamp_tz_t>().value;
}

string TextOf(const Value &value) {
	return value.IsNull() ? string() : value.ToString();
}

int64_t NumberOf(const Value &value) {
	return value.IsNull() ? 0 : value.GetValue<int64_t>();
}

string OrNull(const string &text) {
	return text.empty() ? "NULL" : Literal(text);
}

//! For a line that a user copies: in quotes only where it may be needed.
string Plain(const string &identifier) {
	const bool plain = !identifier.empty() && !StringUtil::CharacterIsDigit(identifier[0]) &&
	                   std::all_of(identifier.begin(), identifier.end(), [](char c) {
		                   return StringUtil::CharacterIsAlpha(c) || StringUtil::CharacterIsDigit(c) || c == '_';
	                   });
	return plain ? identifier : Quote(identifier);
}

string Join(const vector<string> &items, const string &between = ", ") {
	return StringUtil::Join(items, between);
}

// --- the lists in the state

struct FreeText {
	void operator()(char *text) const {
		std::free(text); // yyjson allocates with malloc
	}
};

class JsonOut {
public:
	JsonOut() : doc(yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free) {
	}
	yyjson_mut_doc *Doc() {
		return doc.get();
	}
	yyjson_mut_val *Text(const string &text) {
		return yyjson_mut_strncpy(doc.get(), text.data(), text.size());
	}
	//! As an SQL literal.
	string Write(yyjson_mut_val *root) {
		yyjson_mut_doc_set_root(doc.get(), root);
		size_t length = 0;
		const std::unique_ptr<char, FreeText> text(
		    yyjson_mut_write(doc.get(), YYJSON_WRITE_ALLOW_INVALID_UNICODE, &length));
		if (!text) {
			throw OutOfMemoryException("jira_sync: the state could not be written");
		}
		return Literal(string(text.get(), length));
	}

private:
	std::unique_ptr<yyjson_mut_doc, void (*)(yyjson_mut_doc *)> doc;
};

string WriteTexts(const std::vector<std::string> &texts) {
	JsonOut json;
	const auto list = yyjson_mut_arr(json.Doc());
	for (auto &text : texts) {
		yyjson_mut_arr_append(list, json.Text(text));
	}
	return json.Write(list);
}

string WriteKeys(const std::map<string, string> &keys) {
	JsonOut json;
	const auto object = yyjson_mut_obj(json.Doc());
	for (auto &key : keys) {
		yyjson_mut_obj_put(object, json.Text(key.first), json.Text(key.second));
	}
	return json.Write(object);
}

string WriteColumns(const std::vector<SyncColumn> &columns) {
	JsonOut json;
	const auto list = yyjson_mut_arr(json.Doc());
	for (auto &column : columns) {
		const auto object = yyjson_mut_arr_add_obj(json.Doc(), list);
		yyjson_mut_obj_put(object, json.Text("name"), json.Text(column.name));
		yyjson_mut_obj_put(object, json.Text("field_id"), json.Text(column.field_id));
		yyjson_mut_obj_put(object, json.Text("type"), json.Text(column.type));
		yyjson_mut_obj_put(object, json.Text("gone"), yyjson_mut_bool(json.Doc(), column.gone));
	}
	return json.Write(list);
}

bool ReadTexts(const string &text, std::vector<std::string> &texts) {
	const auto doc = ReadJson(text);
	const auto list = JsonRoot(doc);
	size_t i, n;
	yyjson_val *item;
	yyjson_arr_foreach(list, i, n, item) {
		texts.push_back(JsonText(item));
	}
	return yyjson_is_arr(list);
}

bool ReadKeys(const string &text, std::map<string, string> &keys) {
	const auto doc = ReadJson(text);
	const auto object = JsonRoot(doc);
	size_t i, n;
	yyjson_val *id, *key;
	yyjson_obj_foreach(object, i, n, id, key) {
		keys[JsonText(id)] = JsonText(key);
	}
	return yyjson_is_obj(object);
}

//! The state is data that others may write, and a type becomes part of a statement: only what DuckDB reads as a type,
//! in DuckDB's own words.
bool ReadType(ClientContext &context, string &type) {
	try {
		type = TransformStringToLogicalType(type, context).ToString();
		return true;
	} catch (const std::exception &) {
		return false;
	}
}

bool ReadColumns(ClientContext &context, const string &text, std::vector<SyncColumn> &columns) {
	const auto doc = ReadJson(text);
	const auto list = JsonRoot(doc);
	size_t i, n;
	yyjson_val *item;
	yyjson_arr_foreach(list, i, n, item) {
		columns.push_back({JsonText(item, "name"), JsonText(item, "field_id"), JsonText(item, "type"),
		                   yyjson_is_true(JsonMember(item, "gone"))});
		if (columns.back().name.empty() || columns.back().type.empty() || !ReadType(context, columns.back().type)) {
			return false;
		}
	}
	return !columns.empty();
}

bool ReadTable(const string &name, SyncTable &found) {
	for (auto table :
	     {SyncTable::ISSUES, SyncTable::COMMENTS, SyncTable::WORKLOGS, SyncTable::CHANGELOG, SyncTable::LINKS}) {
		if (name == NameOf(table)) {
			found = table;
			return true;
		}
	}
	return false;
}

// --- the columns of a mirrored table

//! What tells one row from another. For the changelog: one change, which has a row per field.
vector<string> KeyOf(SyncTable table) {
	switch (table) {
	case SyncTable::LINKS:
	case SyncTable::CHANGELOG:
		return {"issue_id", "id"};
	default:
		return {"id"};
	}
}

const char *IssueOf(SyncTable table) {
	return table == SyncTable::ISSUES ? "id" : "issue_id";
}

string Of(const string &alias, const string &column) {
	return alias + "." + Quote(column);
}

// --- renewing the claim

//! Moves alive_at on a connection of its own. When the row is another run's, `sql` is interrupted until this ends.
class Renewal {
public:
	Renewal(ClientContext &caller, Internal &sql_p, const string &state_table, const string &mine,
	        std::chrono::milliseconds every_p)
	    : sql(sql_p), update("UPDATE " + state_table + " SET alive_at = "), where(" WHERE " + mine), every(every_p),
	      connection(*caller.db), thread([this] { Work(); }) {
	}
	~Renewal() {
		{
			std::lock_guard<std::mutex> guard(lock);
			finished = true;
		}
		wake.notify_all();
		thread.join();
	}
	bool Lost() const {
		return lost;
	}

private:
	bool Finished(std::chrono::milliseconds after) {
		std::unique_lock<std::mutex> guard(lock);
		return wake.wait_for(guard, after, [this] { return finished; });
	}
	void Work() {
		auto wait = every;
		while (!Finished(wait)) {
			wait = every;
			if (!lost && !Renew()) {
				// somebody else commits, or the disk is full: there are some hours left
				wait = std::max(every / 60, std::chrono::milliseconds(10));
			}
			if (lost) {
				// again and again: a statement that starts forgets an interrupt that came before it
				sql.Context().Interrupt();
				wait = std::chrono::milliseconds(100);
			}
		}
	}
	//! False if it could not be tried.
	bool Renew() {
		try {
			const auto result = connection.Query(update + Time(Now()) + where);
			if (result->HasError()) {
				return false;
			}
			const auto rows = duckdb_compat::FetchRows(*result);
			lost = rows.empty() || NumberOf(rows[0][0]) == 0;
			return true;
		} catch (...) { // nobody would catch it in this thread
			return false;
		}
	}

	Internal &sql;
	const string update, where;
	const std::chrono::milliseconds every;
	Connection connection;
	std::mutex lock;
	std::condition_variable wake;
	bool finished = false;
	std::atomic<bool> lost {false};
	std::thread thread; //!< last: it uses the others
};

} // namespace

struct SyncStore::State {
	ClientContext &caller;
	Internal &sql;
	const SyncTarget target;
	const std::chrono::milliseconds renew_every;

	const string name;                                  //!< of the target, in quotes
	const string state_table, issues_table, runs_table; //!< in quotes
	const string key;                                   //!< of the target in them, as a literal

	string run_id;
	string mine; //!< the condition for our row
	int64_t started = 0;
	bool claimed = false;
	bool lost = false;
	bool refused = false; //!< by the caller of Claim, whose text may say anything
	StoredMirror stored;
	std::unique_ptr<Renewal> renewal;

	State(ClientContext &caller_p, Internal &sql_p, SyncTarget target_p, std::chrono::milliseconds renew_every_p)
	    : caller(caller_p), sql(sql_p), target(std::move(target_p)), renew_every(renew_every_p),
	      name(Quote(target.db) + "." + Quote(target.schema) + "." + Quote(target.table)),
	      state_table(Quote(target.db) + "._jira.sync_state"), issues_table(Quote(target.db) + "._jira.sync_issues"),
	      runs_table(Quote(target.db) + "._jira.sync_runs"), key(Literal(target.Key())) {
	}

	//! The number of rows that a statement changed.
	int64_t Change(const string &statement) {
		return NumberOf(sql.One(statement));
	}
	[[noreturn]] void Lose() {
		Refuse("another run has taken over " + target.Text() + ", as this one gave no sign of life for 3 hours");
	}
	void StopRenewing() {
		if (renewal) {
			lost = renewal->Lost();
			renewal.reset();
		}
	}
	//! `act` in a transaction. False if it came to nothing because of a conflict; the `last` time that is an error.
	bool Commit(const std::function<void()> &act, bool last);

	void CreateTables();
	void ReadState();
	void Take(const std::function<void(const StoredMirror &)> &accept);

	void CheckStaged(SyncTable table, bool full);
	void KeepOneOfEach(SyncTable table);
	RunCounts Store(const ApplyPlan &plan, const RunRecord &record);
	void AddColumns(const ApplyPlan &plan);
	void FindChanged(const ApplyPlan &plan);
	void StoreRows(const ApplyPlan &plan, RunCounts &counts);
	void StoreCovered(bool full);
	void Log(const RunRecord &record, const RunCounts &counts, int64_t watermark);
};

bool SyncStore::State::Commit(const std::function<void()> &act, bool last) {
	sql.Run("BEGIN"); // outside of the block below: what was open before is not ours to end
	try {
		act();
		sql.RunToTheEnd("COMMIT");
		return true;
	} catch (const std::exception &error) {
		try {
			sql.RunToTheEnd("ROLLBACK");
		} catch (...) { // a COMMIT that failed has ended it
		}
		if (last || refused || !IsConflict(error)) {
			throw;
		}
		return false;
	}
}

// --- the claim

void SyncStore::State::CreateTables() {
	sql.Run("CREATE SCHEMA IF NOT EXISTS " + Quote(target.db) + "._jira");
	const bool has_keys =
	    Catalog::GetCatalog(sql.Context(), duckdb_compat::Ident(target.db)).GetCatalogType() != "ducklake";
	sql.Run("CREATE TABLE IF NOT EXISTS " + state_table + " (target VARCHAR" + (has_keys ? " PRIMARY KEY" : "") +
	        ", site VARCHAR, \"user\" VARCHAR, \"table\" VARCHAR, query VARCHAR, fields VARCHAR, projects VARCHAR, "
	        "rich_text VARCHAR, \"columns\" VARCHAR, project_keys VARCHAR, generation INTEGER, watermark TIMESTAMPTZ, "
	        "last_reconcile TIMESTAMPTZ, last_refresh TIMESTAMPTZ, target_rows BIGINT, running_since TIMESTAMPTZ, "
	        "alive_at TIMESTAMPTZ, run_id VARCHAR)");
	sql.Run("CREATE TABLE IF NOT EXISTS " + issues_table +
	        " (target VARCHAR, issue_id VARCHAR, project_id VARCHAR, read_again BOOLEAN)");
	sql.Run("CREATE TABLE IF NOT EXISTS " + runs_table +
	        " (run_id VARCHAR, target VARCHAR, started TIMESTAMPTZ, finished TIMESTAMPTZ, mode VARCHAR, committed "
	        "BOOLEAN, rows_read BIGINT, inserted BIGINT, updated BIGINT, unchanged BIGINT, left_query BIGINT, deleted "
	        "BIGINT, restored BIGINT, deletes_by VARCHAR, watermark TIMESTAMPTZ, error VARCHAR, note VARCHAR)");
}

void SyncStore::State::ReadState() {
	auto rows = sql.Run("SELECT site, \"user\", \"table\", query, fields IS NULL, projects, rich_text, \"columns\", "
	                    "project_keys, generation, watermark, last_reconcile, last_refresh, target_rows FROM " +
	                    state_table + " WHERE target = " + key + " AND \"columns\" IS NOT NULL");
	stored = StoredMirror();
	if (rows.empty()) {
		return;
	}
	auto &row = rows[0];
	auto &binding = stored.binding;
	stored.exists = true;
	binding.site = TextOf(row[0]);
	binding.user = TextOf(row[1]);
	binding.query = TextOf(row[3]);
	binding.all_fields = BooleanValue::Get(row[4]);
	binding.adf = TextOf(row[6]) == "adf";
	bool readable =
	    ReadTable(TextOf(row[2]), binding.table) && ReadColumns(sql.Context(), TextOf(row[7]), binding.columns);
	readable = readable && (row[5].IsNull() || ReadTexts(TextOf(row[5]), binding.project_ids));
	readable = readable && ReadKeys(TextOf(row[8]), stored.project_keys);
	if (!readable) {
		Refuse("the state of " + target.Text() + " in " + target.db +
		       "._jira.sync_state cannot be read; it was changed, or written by another version of this extension");
	}
	for (auto &id : binding.project_ids) {
		const auto found = stored.project_keys.find(id);
		binding.project_keys.push_back(found == stored.project_keys.end() ? string() : found->second);
	}
	stored.generation = row[9].IsNull() ? 1 : row[9].GetValue<int32_t>();
	stored.state = {TimeOf(row[10]), TimeOf(row[11]), TimeOf(row[12]), NumberOf(row[13])};
}

void SyncStore::State::Take(const std::function<void(const StoredMirror &)> &accept) {
	CreateTables();
	const auto claims = sql.Run("SELECT running_since, coalesce(alive_at, running_since), run_id FROM " + state_table +
	                            " WHERE target = " + key);
	ReadState();
	started = Now();
	if (!claims.empty() && !claims[0][0].IsNull()) {
		const auto alive_at = TimeOf(claims[0][1]);
		// also one from the future: its clock was wrong
		if (alive_at > started - GIVEN_UP_AFTER && alive_at < started + GIVEN_UP_AFTER) {
			const auto since = TimeOf(claims[0][0]);
			const auto seconds = timestamp_tz_t(since - since % Interval::MICROS_PER_SEC);
			Refuse("another run on " + target.Text() + " is in progress (run " + TextOf(claims[0][2]) + ", since " +
			       Value::TIMESTAMPTZ(seconds).ToString() +
			       "). If it was killed, it is given up 3 hours after its last sign of life, or now: UPDATE " +
			       Plain(target.db) + "._jira.sync_state SET running_since = NULL WHERE target = " + key);
		}
	}
	if (sql.TableExists(target.db, target.schema, target.table)) {
		if (!stored.exists) {
			Refuse(target.Text() + " exists and is not a mirror (it is not in " + target.db +
			       "._jira.sync_state); choose another target, or drop it yourself");
		}
		stored.rows_now = NumberOf(sql.One("SELECT count(*) FROM " + name));
	}
	refused = true;
	accept(stored);
	refused = false;
	if (stored.rows_now < 0) {
		// a schema that is not there, or a view of this name: better now than after hours of reading
		sql.Run("CREATE TABLE " + name + " (id VARCHAR)");
		sql.Run("DROP TABLE " + name);
	}
	const auto now = Time(started);
	if (!claims.empty()) {
		sql.Run("UPDATE " + state_table + " SET running_since = " + now + ", alive_at = " + now +
		        ", run_id = " + Literal(run_id) + " WHERE target = " + key);
		return;
	}
	if (Catalog::GetCatalog(sql.Context(), duckdb_compat::Ident(target.db)).GetCatalogType() == "ducklake") {
		// there is no key, and two runs that both insert a row do not collide; two that change the table do
		sql.Run("COMMENT ON TABLE " + state_table + " IS 'The mirrors of jira_sync, a row for each'");
	}
	sql.Run("INSERT INTO " + state_table + " (target, running_since, alive_at, run_id) VALUES (" + key + ", " + now +
	        ", " + now + ", " + Literal(run_id) + ")");
}

SyncStore::SyncStore(ClientContext &caller, Internal &sql, SyncTarget target, std::chrono::milliseconds renew_every)
    : state(new State(caller, sql, std::move(target), renew_every)) {
}

SyncStore::~SyncStore() = default;

StoredMirror SyncStore::Claim(const string &run_id, const std::function<void(const StoredMirror &)> &accept) {
	auto &s = *state;
	if (StringUtil::Lower(s.target.db) == "temp") {
		Refuse("the target must not be temporary: the next run could not find it");
	}
	s.run_id = run_id;
	s.refused = false;
	s.mine = "target = " + s.key + " AND run_id = " + Literal(run_id);
	for (int attempt = 0;; attempt++) {
		if (s.Commit([&] { s.Take(accept); }, false)) {
			break;
		}
		if (attempt + 1 == CLAIM_ATTEMPTS) {
			Refuse("another run claimed " + s.target.Text() + " at the same moment; try again when it ends");
		}
		Pause(attempt);
	}
	s.claimed = true;
	s.lost = false;
	try {
		s.renewal.reset(new Renewal(s.caller, s.sql, s.state_table, s.mine, s.renew_every));
	} catch (const std::exception &error) { // no thread to be had: nobody else would give the claim back
		RunRecord record;
		record.run_id = run_id;
		Release(record, ErrorData(error).RawMessage());
		throw;
	}
	return s.stored;
}

void SyncStore::CheckClaim() {
	if (state->lost || (state->renewal && state->renewal->Lost())) {
		state->Lose();
	}
}

// --- what was read

void SyncStore::Stage(const ColumnPlan &plan) {
	auto &sql = state->sql;
	vector<string> columns;
	for (auto &column : plan.columns) {
		if (!column.gone) {
			columns.push_back(Quote(column.name) + " " + column.type);
		}
	}
	const auto create = [&](const string &table, const string &definition) {
		sql.Run("CREATE OR REPLACE TEMPORARY TABLE " + table + " (" + definition + ")");
	};
	create(READ_ROWS, Join(columns));
	create(READ_ISSUES, "issue_id VARCHAR, project_id VARCHAR, updated TIMESTAMPTZ");
	create(GONE_ISSUES, "issue_id VARCHAR, deleted BOOLEAN");
	create(READ_AGAIN, "issue_id VARCHAR");
}

//! Whoever read them made a mistake if this throws. Without it rows would be lost or doubled in silence.
void SyncStore::State::CheckStaged(SyncTable table, bool full) {
	const auto count = [](const string &from, const string &where) {
		return "(SELECT count(*) FROM " + from + " WHERE " + where + ")";
	};
	const string rows = string(READ_ROWS) + " r", issues = string(READ_ISSUES) + " i",
	             gone = string(GONE_ISSUES) + " g";
	const auto issue = Of("r", IssueOf(table));
	const auto found = sql.Run(
	    "SELECT " +
	    count(rows, Of("r", "id") + " IS NULL OR NOT EXISTS (FROM " + issues + " WHERE i.issue_id = " + issue + ")") +
	    ", " +
	    count(issues, table == SyncTable::ISSUES ? "NOT EXISTS (FROM " + rows + " WHERE " + issue + " = i.issue_id)"
		                                         : "i.issue_id IS NULL") +
	    ", " + count(string(READ_AGAIN) + " a", "a.issue_id IS NULL") + ", " +
	    count(gone, "g.issue_id IS NULL OR g.deleted IS NULL OR EXISTS (FROM " + issues +
		                " WHERE i.issue_id = g.issue_id) OR EXISTS (FROM " + READ_AGAIN +
		                " a WHERE a.issue_id = g.issue_id) OR EXISTS (FROM " + GONE_ISSUES +
		                " o WHERE o.issue_id = g.issue_id AND o.deleted <> g.deleted)"));
	const char *const what[] = {"rows of issues that are not among those read", "issues without a row",
	                            "issues to be read again without an id",
	                            "issues that are to be removed and are also there"};
	for (idx_t i = 0; i < 4; i++) {
		const auto wrong = NumberOf(found[0][i]);
		if (wrong > 0) {
			Refuse("a mistake in the extension, please report it: " + to_string(wrong) + " " + what[i]);
		}
	}
	if (full && NumberOf(sql.One("SELECT count(*) FROM " + string(GONE_ISSUES))) > 0) {
		Refuse("a mistake in the extension, please report it: a full run has nothing to remove");
	}
}

//! While pages are read an issue can move from one to the next, and comes twice.
void SyncStore::State::KeepOneOfEach(SyncTable table) {
	if (table == SyncTable::CHANGELOG) {
		return;
	}
	vector<string> keys;
	for (auto &column : KeyOf(table)) {
		keys.push_back(Quote(column));
	}
	const auto key_list = Join(keys);
	const auto twice = sql.One("SELECT count(*) FROM (SELECT 1 FROM " + string(READ_ROWS) + " GROUP BY " + key_list +
	                           " HAVING count(*) > 1)");
	if (NumberOf(twice) > 0) {
		sql.Run("CREATE OR REPLACE TEMPORARY TABLE " + string(READ_ROWS) + " AS SELECT * FROM " + READ_ROWS +
		        " QUALIFY row_number() OVER (PARTITION BY " + key_list +
		        (table == SyncTable::ISSUES ? " ORDER BY \"updated\" DESC NULLS LAST" : "") + ") = 1");
	}
}

// --- the transaction on the target

void SyncStore::State::AddColumns(const ApplyPlan &plan) {
	std::set<string> there;
	for (auto &column : sql.TableColumns(target.db, target.schema, target.table)) {
		there.insert(StringUtil::Lower(column.first));
	}
	for (auto &column : plan.columns.columns) {
		if (there.count(StringUtil::Lower(column.name)) > 0) {
			continue;
		}
		if (!plan.kind.refresh) { // most rows would not get a value
			Refuse(target.Text() + " has no column '" + column.name + "' any more; full := true loads it anew");
		}
		sql.Run("ALTER TABLE " + name + " ADD COLUMN " + Quote(column.name) + " " + column.type);
	}
}

//! CHANGED: k0, k1 (the key), issue_id, n (rows of READ_ROWS), found (rows of the target), g0, g1, ... (the values of
//! the columns that are gone). A key that the target has more than once is changed, too: it becomes one again.
void SyncStore::State::FindChanged(const ApplyPlan &plan) {
	const auto table = plan.binding.table;
	const auto keys = KeyOf(table);
	const string create = "CREATE OR REPLACE TEMPORARY TABLE " + string(CHANGED) + " AS ";
	if (table == SyncTable::CHANGELOG) {
		vector<string> read;
		for (auto &column : plan.columns.columns) {
			if (!column.gone) {
				read.push_back(Quote(column.name));
			}
		}
		// the rows of a change have no order, and two of them can be alike
		const auto changes = [&](const string &from) {
			return "(SELECT issue_id AS k0, id AS k1, count(*) AS n, sum(hash(" + Join(read) + ")) AS content FROM " +
			       from + " GROUP BY issue_id, id)";
		};
		sql.Run(create + "SELECT r.k0, r.k1, r.k0 AS issue_id, r.n, coalesce(t.n, 0) AS found FROM " +
		        changes(READ_ROWS) + " r LEFT JOIN " +
		        changes(name + " WHERE issue_id IN (SELECT issue_id FROM " + READ_ISSUES + ")") +
		        " t ON t.k0 = r.k0 AND t.k1 = r.k1 WHERE t.k0 IS NULL OR t.n <> r.n OR t.content <> r.content");
		return;
	}
	vector<string> selected, on, group, differences = {"false"};
	for (idx_t i = 0; i < keys.size(); i++) {
		selected.push_back(Of("r", keys[i]) + " AS k" + to_string(i));
		on.push_back(Of("t", keys[i]) + " = " + Of("r", keys[i]));
		group.push_back(Of("r", keys[i]));
	}
	const auto matches = "count(" + Of("t", keys[0]) + ")";
	selected.push_back("any_value(" + Of("r", IssueOf(table)) + ") AS issue_id");
	selected.push_back("1::BIGINT AS n");
	selected.push_back(matches + " AS found");
	idx_t gone = 0;
	for (auto &column : plan.columns.columns) {
		if (column.gone) {
			selected.push_back("any_value(" + Of("t", column.name) + ") AS g" + to_string(gone++));
		} else {
			differences.push_back(Of("r", column.name) + " IS DISTINCT FROM " + Of("t", column.name));
		}
	}
	sql.Run(create + "SELECT " + Join(selected) + " FROM " + READ_ROWS + " r LEFT JOIN " + name + " t ON " +
	        Join(on, " AND ") + " GROUP BY " + Join(group) + " HAVING " + matches + " <> 1 OR bool_or(" +
	        Join(differences, " OR ") + ")");
}

void SyncStore::State::StoreRows(const ApplyPlan &plan, RunCounts &counts) {
	const auto table = plan.binding.table;
	vector<string> into, values, definitions;
	idx_t gone = 0;
	for (auto &column : plan.columns.columns) {
		definitions.push_back(Quote(column.name) + " " + column.type);
		if (!column.gone) {
			into.push_back(Quote(column.name));
			values.push_back(Of("r", column.name));
		} else if (!plan.kind.full && table != SyncTable::CHANGELOG) {
			into.push_back(Quote(column.name));
			values.push_back("c.g" + to_string(gone++));
		}
	}
	const auto insert =
	    "INSERT INTO " + name + " (" + Join(into) + ") SELECT " + Join(values) + " FROM " + READ_ROWS + " r";
	if (plan.kind.full) {
		if (stored.exists) { // only then it is ours
			sql.Run("DROP TABLE IF EXISTS " + name);
		}
		sql.Run("CREATE TABLE " + name + " (" + Join(definitions) + ")");
		counts.inserted = Change(insert);
		return;
	}

	AddColumns(plan);
	FindChanged(plan);
	const auto sum = [](const string &condition) {
		return "coalesce(sum(c.n) FILTER (WHERE " + condition + "), 0)::BIGINT";
	};
	const string old = "coalesce(i.updated < " + Time(plan.changed_since) + ", false)";
	const auto numbers = sql.Run("SELECT " + sum("c.found > 0") + ", " + sum("c.found = 0 AND NOT " + old) + ", " +
	                             sum("c.found = 0 AND " + old) + ", (SELECT count(*) FROM " + READ_ROWS + ") FROM " +
	                             CHANGED + " c LEFT JOIN (SELECT issue_id, max(updated) AS updated FROM " +
	                             READ_ISSUES + " GROUP BY issue_id) i ON i.issue_id = c.issue_id");
	counts.updated = NumberOf(numbers[0][0]);
	counts.inserted = NumberOf(numbers[0][1]);
	counts.restored = NumberOf(numbers[0][2]);
	counts.unchanged = NumberOf(numbers[0][3]) - counts.updated - counts.inserted - counts.restored;

	const auto keys = KeyOf(table);
	const auto same_key = [&](const string &alias) {
		vector<string> on;
		for (idx_t i = 0; i < keys.size(); i++) {
			on.push_back(Of(alias, keys[i]) + " = c.k" + to_string(i));
		}
		return Join(on, " AND ");
	};
	const string issue = Of("t", IssueOf(table));
	const auto of_gone = [&](const string &which) {
		return Change("DELETE FROM " + name + " AS t WHERE " + issue + " IN (SELECT issue_id FROM " + GONE_ISSUES +
		              " WHERE " + which + ")");
	};
	counts.deleted = of_gone("deleted");
	counts.left_query = of_gone("NOT deleted");
	if (table != SyncTable::ISSUES && table != SyncTable::CHANGELOG) { // rows that their issue does not have any more
		vector<string> on;
		for (auto &column : keys) {
			on.push_back(Of("r", column) + " = " + Of("t", column));
		}
		counts.deleted +=
		    Change("DELETE FROM " + name + " AS t WHERE " + issue + " IN (SELECT issue_id FROM " + READ_ISSUES +
			       ") AND NOT EXISTS (FROM " + READ_ROWS + " r WHERE " + Join(on, " AND ") + ")");
	}
	sql.Run("DELETE FROM " + name + " AS t USING " + CHANGED + " c WHERE c.found > 0 AND " + same_key("t"));
	sql.Run(insert + " JOIN " + CHANGED + " c ON " + same_key("r"));
}

void SyncStore::State::StoreCovered(bool full) {
	const auto of_target = issues_table + " WHERE target = " + key;
	if (full) {
		sql.Run("DELETE FROM " + of_target);
	} else {
		sql.Run("DELETE FROM " + of_target + " AND issue_id IN (SELECT issue_id FROM " + GONE_ISSUES + ")");
	}
	// only what is different: a refresh would write every row otherwise
	sql.Run("CREATE OR REPLACE TEMPORARY TABLE " + string(COVERED) +
	        " AS SELECT n.issue_id, coalesce(n.project_id, o.project_id) AS project_id, n.again FROM (SELECT issue_id, "
	        "max(project_id) AS project_id, bool_or(again) AS again FROM (SELECT issue_id, project_id, false AS again "
	        "FROM " +
	        READ_ISSUES + " UNION ALL SELECT issue_id, NULL::VARCHAR, true FROM " + READ_AGAIN +
	        ") GROUP BY issue_id) n LEFT JOIN (SELECT issue_id, project_id, read_again FROM " + of_target +
	        ") o ON o.issue_id = n.issue_id WHERE o.issue_id IS NULL OR o.read_again IS DISTINCT FROM n.again OR "
	        "coalesce(n.project_id, o.project_id) IS DISTINCT FROM o.project_id");
	if (!full) {
		sql.Run("DELETE FROM " + of_target + " AND issue_id IN (SELECT issue_id FROM " + COVERED + ")");
	}
	sql.Run("INSERT INTO " + issues_table + " (target, issue_id, project_id, read_again) SELECT " + key +
	        ", issue_id, project_id, again FROM " + COVERED);
}

RunCounts SyncStore::State::Store(const ApplyPlan &plan, const RunRecord &record) {
	// first of all: nobody else can take the row from here to the COMMIT (in a DuckLake: not without a conflict there)
	if (Change("UPDATE " + state_table + " SET alive_at = " + Time(Now()) + " WHERE " + mine) != 1) {
		Lose();
	}
	RunCounts counts;
	StoreRows(plan, counts);
	StoreCovered(plan.kind.full);

	auto &binding = plan.binding;
	auto keys = plan.project_keys;
	for (idx_t i = 0; i < binding.project_ids.size() && i < binding.project_keys.size(); i++) {
		keys.emplace(binding.project_ids[i], binding.project_keys[i]);
	}
	std::vector<std::string> fields;
	for (auto &column : plan.columns.columns) {
		fields.push_back(column.name);
	}
	const auto generation = stored.exists ? stored.generation + (plan.kind.full ? 1 : 0) : 1;
	const auto changed = Change(
	    "UPDATE " + state_table + " SET site = " + Literal(binding.site) + ", \"user\" = " + Literal(binding.user) +
	    ", \"table\" = " + Literal(NameOf(binding.table)) + ", query = " + Literal(binding.query) +
	    ", fields = " + (binding.all_fields ? "NULL" : WriteTexts(fields)) +
	    ", projects = " + (binding.project_ids.empty() ? "NULL" : WriteTexts(binding.project_ids)) + ", rich_text = " +
	    (binding.adf ? "'adf'" : "'text'") + ", \"columns\" = " + WriteColumns(plan.columns.columns) +
	    ", project_keys = " + WriteKeys(keys) + ", generation = " + to_string(generation) +
	    ", watermark = " + Time(plan.state.watermark) + ", last_reconcile = " + Time(plan.state.last_reconcile) +
	    ", last_refresh = " + Time(plan.state.last_refresh) + ", target_rows = (SELECT count(*) FROM " + name +
	    "), running_since = NULL, alive_at = NULL, run_id = NULL WHERE " + mine);
	if (changed != 1) {
		Lose();
	}
	Log(record, counts, plan.state.watermark);
	return counts;
}

void SyncStore::State::Log(const RunRecord &record, const RunCounts &counts, int64_t watermark) {
	const vector<string> numbers = {to_string(record.rows_read),  to_string(counts.inserted),
	                                to_string(counts.updated),    to_string(counts.unchanged),
	                                to_string(counts.left_query), to_string(counts.deleted),
	                                to_string(counts.restored)};
	sql.Run("INSERT INTO " + runs_table +
	        " (run_id, target, started, finished, mode, committed, rows_read, inserted, updated, unchanged, "
	        "left_query, deleted, restored, deletes_by, watermark, note) VALUES (" +
	        Literal(run_id) + ", " + key + ", " + Time(started) + ", " + Time(Now()) + ", " + OrNull(record.mode) +
	        ", true, " + Join(numbers) + ", " + OrNull(record.deletes_by) + ", " + Time(watermark) + ", " +
	        OrNull(record.note) + ")");
}

RunCounts SyncStore::Apply(const ApplyPlan &plan, RunRecord &record) {
	auto &s = *state;
	s.StopRenewing(); // it would collide with the transaction, which holds the row itself
	CheckClaim();
	if (!s.claimed) {
		Refuse("a mistake in the extension, please report it: nothing is claimed");
	}
	s.CheckStaged(plan.binding.table, plan.kind.full);
	s.KeepOneOfEach(plan.binding.table);
	RunCounts counts;
	for (int attempt = 0; !s.Commit([&] { counts = s.Store(plan, record); }, attempt + 1 == STORE_ATTEMPTS);
	     attempt++) {
		Pause(attempt);
	}
	s.claimed = false;
	record.counts = counts;
	return counts;
}

void SyncStore::Release(const RunRecord &record, const string &error) {
	auto &s = *state;
	if (!s.claimed) {
		return;
	}
	s.claimed = false;
	try {
		s.StopRenewing();
	} catch (...) {
	}
	try {
		s.sql.RunToTheEnd("ROLLBACK");
	} catch (...) { // nothing was open
	}
	for (int attempt = 0; attempt < CLAIM_ATTEMPTS; attempt++) {
		try {
			s.sql.RunToTheEnd("BEGIN");
			// a first run leaves no row; both change nothing if another run has the claim
			s.sql.RunToTheEnd("DELETE FROM " + s.state_table + " WHERE " + s.mine + " AND \"columns\" IS NULL");
			s.sql.RunToTheEnd("UPDATE " + s.state_table +
			                  " SET running_since = NULL, alive_at = NULL, run_id = NULL WHERE " + s.mine);
			s.sql.RunToTheEnd("INSERT INTO " + s.runs_table +
			                  " (run_id, target, started, finished, mode, committed, error) VALUES (" +
			                  Literal(s.run_id) + ", " + s.key + ", " + Time(s.started) + ", " + Time(Now()) + ", " +
			                  OrNull(record.mode) + ", false, " + Literal(error) + ")");
			s.sql.RunToTheEnd("COMMIT");
			return;
		} catch (...) {
			try {
				s.sql.RunToTheEnd("ROLLBACK");
			} catch (...) {
			}
		}
		Pause(attempt);
	}
}

} // namespace jira
} // namespace duckdb
