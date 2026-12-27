// jira_last_commit(): what became of each change of the last COMMIT of this connection.
#include "jira_register.hpp"
#include "jira_write.hpp"

#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb_compat.hpp"

namespace duckdb {
namespace jira {

namespace {

class LastCommit : public ClientContextState {
public:
	mutex lock;
	CommitLog log;

	static shared_ptr<LastCommit> Of(ClientContext &context) {
		return context.registered_state->GetOrCreate<LastCommit>("jira_last_commit");
	}
};

struct LogState : public GlobalTableFunctionState {
	CommitLog log;
	idx_t next = 0;
};

unique_ptr<FunctionData> Bind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                              duckdb_compat::BindNames &names) {
	const auto text = LogicalType::VARCHAR;
	types = {text,
	         LogicalType::BIGINT,
	         text,
	         text,
	         text,
	         text,
	         text,
	         text,
	         text,
	         text,
	         LogicalType::BOOLEAN,
	         LogicalType::INTEGER,
	         text,
	         text};
	duckdb_compat::AssignBindNames(names,
	                               {"commit_id", "seq", "site", "table_name", "op", "id", "key", "summary", "status",
	                                "verification", "may_have_mailed", "http_status", "error_message", "error_detail"});
	return make_uniq<TableFunctionData>();
}

unique_ptr<GlobalTableFunctionState> Init(ClientContext &context, TableFunctionInitInput &) {
	auto state = make_uniq<LogState>();
	const auto last = LastCommit::Of(context);
	lock_guard<mutex> guard(last->lock);
	state->log = last->log;
	return std::move(state);
}

Value TextOrNull(const string &text) {
	return text.empty() ? Value(LogicalType::VARCHAR) : Value(text);
}

void Scan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<LogState>();
	idx_t row = 0;
	for (; state.next < state.log.changes.size() && row < STANDARD_VECTOR_SIZE; state.next++, row++) {
		auto &change = state.log.changes[state.next];
		const bool child = change.op == ChangeOp::COMMENT || change.op == ChangeOp::WORKLOG ||
		                   change.op == ChangeOp::LINK || change.op == ChangeOp::UPLOAD;
		const vector<Value> values {Value(state.log.commit_id),
		                            Value::BIGINT(NumericCast<int64_t>(change.seq)),
		                            Value(state.log.site),
		                            Value(change.table),
		                            Value(OpName(change.op)),
		                            TextOrNull(child ? change.child_id : change.issue_id),
		                            TextOrNull(change.key),
		                            TextOrNull(change.summary),
		                            TextOrNull(StatusName(change.status)),
		                            TextOrNull(VerificationName(change.verification)),
		                            change.mailed == Mailed::NOT_KNOWN ? Value(LogicalType::BOOLEAN)
		                                                               : Value::BOOLEAN(change.mailed == Mailed::YES),
		                            change.http_status == 0 ? Value(LogicalType::INTEGER)
		                                                    : Value::INTEGER(change.http_status),
		                            TextOrNull(change.error_message),
		                            TextOrNull(change.error_detail)};
		for (idx_t i = 0; i < values.size(); i++) {
			output.data[i].SetValue(row, values[i]);
		}
	}
	duckdb_compat::SetChildCardinality(output, row);
}

} // namespace

void RememberCommit(ClientContext &context, CommitLog log) {
	const auto last = LastCommit::Of(context);
	lock_guard<mutex> guard(last->lock);
	last->log = std::move(log);
}

void RegisterLastCommit(ExtensionLoader &loader) {
	TableFunction function("jira_last_commit", {}, Scan, Bind, Init);
	CreateTableFunctionInfo info(function);
	FunctionDescription description;
	description.description =
	    "What became of each change that the last COMMIT of this connection sent to Jira: applied, rejected, skipped "
	    "(not sent) or unknown, the id and key of new issues, and whether Jira stored what was sent.";
	description.examples = {"SELECT seq, key, status, error_message FROM jira_last_commit()"};
	description.categories = {"jira"};
	info.descriptions.push_back(std::move(description));
	loader.RegisterFunction(std::move(info));
}

} // namespace jira
} // namespace duckdb
