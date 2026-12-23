#include "jira_issue_scan.hpp"
#include "jira_pushdown.hpp"
#include "jira_register.hpp"

#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"

namespace duckdb {
namespace jira {

void RegisterOptimizer(ExtensionLoader &loader) {
	OptimizerExtension extension;
	// before DuckDB's own rules: they make an inner join of LEFT JOIN ... WHERE i.labels IS NOT NULL, which is allowed
	extension.pre_optimize_function = [](OptimizerExtensionInput &, unique_ptr<LogicalOperator> &plan) {
		CheckListNulls(*plan);
	};
	extension.optimize_function = [](OptimizerExtensionInput &, unique_ptr<LogicalOperator> &plan) {
		SetScanHints(*plan);
	};
	OptimizerExtension::Register(DBConfig::GetConfig(loader.GetDatabaseInstance()), std::move(extension));
}

} // namespace jira
} // namespace duckdb
