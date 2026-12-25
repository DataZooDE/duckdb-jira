// jira_internal.hpp: package S4 of docs/design/sync.md.
#include "jira_internal.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/database.hpp"

#include "datazoo/http_duckdb/query.hpp"
#include "duckdb_compat.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace duckdb {
namespace jira {

namespace {

//! The settings of the caller that a run must see on its internal connection. TimeZone needs icu.
const char *const COPIED[] = {"jira_allow_insecure_loopback",
                              "jira_ca_cert_file",
                              "jira_max_retries",
                              "jira_max_retry_wait",
                              "jira_max_streams",
                              "jira_metadata_ttl",
                              "TimeZone"};

//! Interrupts the connection while the caller is stopped, by Ctrl-C or by max_execution_time (which IsInterrupted()
//! does not tell).
class Watcher {
public:
	Watcher(ClientContext &caller, Connection &connection)
	    : thread([this, &caller, &connection] {
		      const datazoo::http::QueryCanceller canceller(caller);
		      std::unique_lock<std::mutex> guard(lock);
		      while (!finished) {
			      // again and again: a statement that starts forgets an interrupt that came before it
			      if (canceller.Stopped()) {
				      connection.Interrupt();
			      }
			      wake.wait_for(guard, std::chrono::milliseconds(100));
		      }
	      }) {
	}
	~Watcher() {
		{
			std::lock_guard<std::mutex> guard(lock);
			finished = true;
		}
		wake.notify_all();
		thread.join();
	}

private:
	std::mutex lock;
	std::condition_variable wake;
	bool finished = false;
	std::thread thread; //!< last: it uses the others
};

Internal::Rows Fetch(unique_ptr<QueryResult> result) {
	if (result->HasError()) {
		result->ThrowError();
	}
	return duckdb_compat::FetchRows(*result);
}

} // namespace

string Quote(const string &identifier) {
	if (identifier.find('\0') != string::npos) {
		throw InvalidInputException("jira_sync: an identifier cannot hold a zero byte");
	}
	return "\"" + StringUtil::Replace(identifier, "\"", "\"\"") + "\"";
}

string Literal(const string &text) {
	const auto quoted = "'" + StringUtil::Replace(text, "'", "''") + "'";
	if (text.find('\0') == string::npos) {
		return quoted;
	}
	// the parser would stop at a zero byte
	return "(" + StringUtil::Replace(quoted, string(1, '\0'), "' || chr(0) || '") + ")";
}

Internal::Internal(ClientContext &caller_p) : caller(caller_p), connection(*caller_p.db) {
	Value value;
	if (duckdb_compat::TryGetContextSetting(caller, "lock_configuration", value) && BooleanValue::Get(value)) {
		throw InvalidInputException(
		    "jira_sync does not run with lock_configuration = true: a run copies the settings of "
		    "your session to a connection of its own. Run it before you lock");
	}
	for (auto name : COPIED) {
		// every one, also where it is the default: the database can say something else
		if (duckdb_compat::TryGetContextSetting(caller, name, value) && !value.IsNull()) {
			Run("SET SESSION " + string(name) + " = " + value.ToSQLString());
		}
	}
	Run("SET SESSION jira_pushdown = true");
	// 2.0: the caller's time limit is watched; a limit of its own would also stop a COMMIT
	if (duckdb_compat::TryGetContextSetting(caller, "max_execution_time", value)) {
		Run("SET SESSION max_execution_time = 0");
	}
}

Internal::Rows Internal::Run(const string &sql) {
	const datazoo::http::QueryCanceller canceller(caller);
	canceller.Check();
	connection.context->ClearInterrupt();
	unique_ptr<QueryResult> result;
	{
		Watcher watcher(caller, connection);
		result = connection.Query(sql);
	}
	if (result->HasError()) {
		canceller.Check(); // the reason why the caller stopped says more than "Interrupted!"
	}
	return Fetch(std::move(result));
}

Internal::Rows Internal::RunToTheEnd(const string &sql) {
	connection.context->ClearInterrupt();
	return Fetch(connection.Query(sql));
}

Value Internal::One(const string &sql) {
	const auto rows = Run(sql);
	return rows.empty() || rows[0].empty() ? Value() : rows[0][0];
}

bool Internal::TableExists(const string &db, const string &schema, const string &table) {
	return !TableColumns(db, schema, table).empty(); // a table has a column
}

vector<std::pair<string, string>> Internal::TableColumns(const string &db, const string &schema, const string &table) {
	vector<std::pair<string, string>> out;
	auto &context = *connection.context;
	context.RunFunctionInTransaction([&]() {
		auto catalog = Catalog::GetCatalogEntry(context, duckdb_compat::Ident(db));
		if (!catalog) {
			return;
		}
		// not GetEntry<TableCatalogEntry>: that throws for a view of this name
		const EntryLookupInfo lookup(CatalogType::TABLE_ENTRY, duckdb_compat::EntryName(table));
		auto entry = duckdb_compat::GetEntryInSchema(*catalog, context, schema, lookup, OnEntryNotFound::RETURN_NULL);
		if (!entry || entry->type != CatalogType::TABLE_ENTRY) {
			return;
		}
		for (auto &column : entry->Cast<TableCatalogEntry>().GetColumns().Logical()) {
			out.emplace_back(duckdb_compat::Str(column.GetName()), column.Type().ToString());
		}
	});
	return out;
}

ClientContext &Internal::Context() {
	return *connection.context;
}

} // namespace jira
} // namespace duckdb
