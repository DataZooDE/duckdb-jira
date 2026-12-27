#define DUCKDB_EXTENSION_MAIN

#include "jira_attachments.hpp"
#include "jira_extension.hpp"
#include "jira_register.hpp"

#include "datazoo_banner_duckdb.hpp"

#ifndef EMSCRIPTEN
#include "telemetry_duckdb.hpp"
#endif

#include "duckdb.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

// The extension's own version, CalVer YYYY.MM.DD like the release tag: the one place that names it.
static constexpr const char *JIRA_VERSION = "2026.12.23";

static const datazoo::BannerInfo JIRA_BANNER {"jira", JIRA_VERSION, "https://github.com/DataZooDE/duckdb-jira"};

namespace duckdb {

static void JiraVersionScalar(DataChunk &, ExpressionState &, Vector &result) {
	result.SetVectorType(VectorType::CONSTANT_VECTOR);
	ConstantVector::GetData<string_t>(result)[0] = StringVector::AddString(result, JIRA_VERSION);
}

#ifndef EMSCRIPTEN
//! Pseudonymous usage telemetry, as in the sibling DataZoo extensions: the events at load below, nothing later.
//! DATAZOO_DISABLE_TELEMETRY, set before DuckDB starts, prevents them; the setting comes too late for them.
static void StartTelemetry(ExtensionLoader &loader) {
	// Before any event: none is sent while enable_external_access is false.
	FollowExternalAccess(loader.GetDatabaseInstance());
	auto &telemetry = PostHogTelemetry::Instance();
	telemetry.SetAPIKey("phc_t3wwRLtpyEmLHYaZCSszG0MqVr74J6wnCrj9D41zk2t");
	telemetry.SetDuckDBVersion(DuckDB::LibraryVersion()); // before the events: they carry it
	telemetry.SetProduct("jira", JIRA_VERSION, "oss");
	telemetry.AssociateGroup("deployment", PostHogTelemetry::GetDistinctId());
	telemetry.CaptureExtensionLoad("jira", JIRA_VERSION);
	loader.GetDatabaseInstance().config.AddExtensionOption(
	    "jira_telemetry_enabled",
	    "Pseudonymous usage telemetry of the jira extension. Its events are sent when it loads, before this setting "
	    "exists, "
	    "and none later: set the environment variable DATAZOO_DISABLE_TELEMETRY=1 before starting DuckDB to prevent "
	    "them.",
	    LogicalType::BOOLEAN, Value::BOOLEAN(true), [](ClientContext &, SetScope, Value &parameter) {
		    PostHogTelemetry::Instance().SetEnabled(BooleanValue::Get(parameter));
	    });
}
#endif

namespace jira {

const vector<TableSpec> &FixedTables() {
	static const vector<TableSpec> tables = [] {
		vector<TableSpec> out;
		AddProjectTables(out);
		AddReleaseTables(out);
		AddBoardTables(out);
		AddCommentTables(out);
		AddChangelogTable(out);
		AddStatusTable(out);
		AddLinkTable(out);
		AddUploadTable(out);
		return out;
	}();
	return tables;
}

} // namespace jira

static void LoadInternal(ExtensionLoader &loader) {
#ifndef EMSCRIPTEN
	StartTelemetry(loader);
#endif

	CreateScalarFunctionInfo info(ScalarFunction("jira_version", {}, LogicalType::VARCHAR, JiraVersionScalar));
	FunctionDescription description;
	description.description = "Returns the version of the loaded jira extension.";
	description.examples = {"SELECT jira_version()"};
	description.categories = {"jira", "meta"};
	info.descriptions.push_back(std::move(description));
	loader.RegisterFunction(std::move(info));

	jira::RegisterSettings(loader); // first: the others may read them
	jira::RegisterSecrets(loader);
	jira::FixedTables();
	jira::RegisterCatalog(loader);
	jira::RegisterPing(loader);
	jira::RegisterDescribe(loader);
	jira::RegisterAttachmentContent(loader);
	jira::RegisterConversionFailures(loader);
	jira::RegisterRequest(loader);
	jira::RegisterTextFunctions(loader);
	jira::RegisterQuery(loader);
	jira::RegisterSync(loader);
	jira::RegisterOptimizer(loader);
	jira::RegisterLastCommit(loader);
	jira::RegisterLogin(loader);

	datazoo::RegisterBannerOption(loader);
	// Last, so a load that fails earlier never advertises itself.
	datazoo::ShowBanner(JIRA_BANNER);
}

void JiraExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

string JiraExtension::Name() {
	return "jira";
}

string JiraExtension::Version() const {
	return JIRA_VERSION;
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(jira, loader) {
	duckdb::LoadInternal(loader);
}
}
