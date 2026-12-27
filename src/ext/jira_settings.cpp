// The settings of docs/design/duckdb-layer.md §2; jira_telemetry_enabled is registered with the telemetry.
#include "jira_register.hpp"

#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {
namespace jira {

static void StreamsInRange(ClientContext &, SetScope, Value &value) {
	if (value.IsNull() || IntegerValue::Get(value) < 1 || IntegerValue::Get(value) > 16) {
		throw InvalidInputException("jira_max_streams must be between 1 and 16; RESET jira_max_streams restores the "
		                            "default (4)");
	}
}

static void RequireAtLeast(const Value &value, int64_t least, const char *name, const char *unit, int64_t fallback) {
	if (value.IsNull() || value.GetValue<int64_t>() < least) {
		throw InvalidInputException("%s must be at least %lld%s; RESET %s restores the default (%lld)", name, least,
		                            unit, name, fallback);
	}
}

static void RetriesInRange(ClientContext &, SetScope, Value &value) {
	RequireAtLeast(value, 0, "jira_max_retries", "", 5);
}
static void RetryWaitInRange(ClientContext &, SetScope, Value &value) {
	RequireAtLeast(value, 0, "jira_max_retry_wait", " seconds", 120);
}
static void TtlInRange(ClientContext &, SetScope, Value &value) {
	RequireAtLeast(value, 0, "jira_metadata_ttl", " seconds", 3600);
}
static void WriteRowsInRange(ClientContext &, SetScope, Value &value) {
	RequireAtLeast(value, 1, "jira_max_write_rows", "", 1000);
}
static void DeleteRowsInRange(ClientContext &, SetScope, Value &value) {
	RequireAtLeast(value, 1, "jira_max_delete_rows", "", 100);
}
static void AttachmentBytesInRange(ClientContext &, SetScope, Value &value) {
	// at most what a BLOB holds
	if (value.IsNull() || value.GetValue<int64_t>() < 1 || value.GetValue<int64_t>() > 4294967295LL) {
		throw InvalidInputException("jira_max_attachment_bytes must be between 1 and 4294967295; RESET "
		                            "jira_max_attachment_bytes restores the default (67108864)");
	}
}
static void LoginTimeoutInRange(ClientContext &, SetScope, Value &value) {
	RequireAtLeast(value, 1, "jira_login_timeout", " seconds", 300);
}

static void BrowserCommandIsGlobal(ClientContext &, SetScope scope, Value &value) {
	if (scope != SetScope::GLOBAL) {
		throw InvalidInputException("jira_login_browser_command starts a program, so it is set for the whole database "
		                            "only: SET GLOBAL jira_login_browser_command = '/absolute/path'");
	}
	const auto path = value.IsNull() ? string() : value.ToString();
	if (!path.empty() && path[0] != '/' && !(path.size() > 2 && path[1] == ':')) {
		throw InvalidInputException("jira_login_browser_command must be an absolute path (got '%s')", path);
	}
}

void RegisterSettings(ExtensionLoader &loader) {
	auto &config = loader.GetDatabaseInstance().config;
	config.AddExtensionOption(
	    "jira_pushdown",
	    "Send WHERE conditions to Jira where that cannot lose rows; DuckDB checks every row again. "
	    "false: read all issues and filter in DuckDB.",
	    LogicalType::BOOLEAN, Value::BOOLEAN(true));
	config.AddExtensionOption("jira_max_streams", "Requests at a time when issues are read (1 to 16).",
	                          LogicalType::INTEGER, Value::INTEGER(4), StreamsInRange);
	config.AddExtensionOption("jira_max_retries",
	                          "How often a request that may be repeated is sent again after 429, 502, 503, 504 or a "
	                          "dropped connection.",
	                          LogicalType::INTEGER, Value::INTEGER(5), RetriesInRange);
	config.AddExtensionOption(
	    "jira_max_retry_wait",
	    "Seconds a request waits at most when Jira says Retry-After; a longer wait fails at once.", LogicalType::BIGINT,
	    Value::BIGINT(120), RetryWaitInRange);
	config.AddExtensionOption("jira_metadata_ttl",
	                          "Seconds before fields and the user's profile are read from Jira again (0: for every "
	                          "statement; jira_refresh_metadata() does it at once).",
	                          LogicalType::BIGINT, Value::BIGINT(3600), TtlInRange);
	config.AddExtensionOption("jira_max_write_rows",
	                          "At most this many changes (INSERT, UPDATE and DELETE rows) per transaction on a Jira "
	                          "catalog.",
	                          LogicalType::BIGINT, Value::BIGINT(1000), WriteRowsInRange);
	config.AddExtensionOption("jira_max_delete_rows",
	                          "At most this many issues deleted per transaction on a Jira catalog.",
	                          LogicalType::BIGINT, Value::BIGINT(100), DeleteRowsInRange);
	config.AddExtensionOption("jira_max_attachment_bytes",
	                          "jira_attachment_content: a file that is longer is refused before it is asked for (1 to "
	                          "4294967295).",
	                          LogicalType::BIGINT, Value::BIGINT(64LL << 20), AttachmentBytesInRange);
	config.AddExtensionOption(
	    "jira_notify_users",
	    "true: Jira sends its normal mails for edits of issues and new worklogs too. false: it is "
	    "asked not to.",
	    LogicalType::BOOLEAN, Value::BOOLEAN(false));
	config.AddExtensionOption(
	    "jira_overwrite_formatting",
	    "Let an UPDATE with plain text replace rich text that has lists, links or mentions, which "
	    "deletes them.",
	    LogicalType::BOOLEAN, Value::BOOLEAN(false));
	config.AddExtensionOption(
	    "jira_transition",
	    "The transition to take where several lead an issue to the status that an UPDATE sets: its "
	    "name or id. Not used where there is one way only.",
	    LogicalType::VARCHAR, Value(""));
	config.AddExtensionOption("jira_strict_writes",
	                          "Fail COMMIT when Jira stored a written value differently than sent. The changes stay "
	                          "applied either way; jira_last_commit() shows them.",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(false));
	config.AddExtensionOption("jira_ca_cert_file",
	                          "CA bundle for TLS verification (default: SSL_CERT_FILE, else the system store).",
	                          LogicalType::VARCHAR, Value(""));
	config.AddExtensionOption("jira_login_timeout", "jira_login: seconds to wait for the browser's redirect.",
	                          LogicalType::BIGINT, Value::BIGINT(300), LoginTimeoutInRange);
	config.AddExtensionOption(
	    "jira_login_browser_command",
	    "jira_login: a program that opens the authorization URL (its only argument) instead of the "
	    "default browser; an absolute path, set with SET GLOBAL. Empty: the default browser.",
	    LogicalType::VARCHAR, Value(""), BrowserCommandIsGlobal);
	config.AddExtensionOption("jira_allow_insecure_loopback",
	                          "Allow http:// site URLs on 127.0.0.1/localhost (test mocks only).", LogicalType::BOOLEAN,
	                          Value::BOOLEAN(false));
}

} // namespace jira
} // namespace duckdb
