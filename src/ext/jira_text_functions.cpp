// jira_adf_text(json): the text of a rich text document (issue descriptions, comments) as a reader sees it.
#include "jira_register.hpp"

#include "jira_adf.hpp"

#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb_compat.hpp"

namespace duckdb {
namespace jira {

namespace {

//! NULL for what is no document, as after TRY_CAST: one odd value must not end a query over a whole project.
void AdfText(DataChunk &args, ExpressionState &, Vector &result) {
	duckdb_compat::ExecuteUnaryNullable<string_t, string_t>(
	    args.data[0], result, args.size(), [&](string_t json, bool &is_null) {
		    std::string text;
		    is_null = !AdfToText(json.GetString(), text);
		    return is_null ? string_t() : StringVector::AddString(result, text);
	    });
}

} // namespace

void RegisterTextFunctions(ExtensionLoader &loader) {
	ScalarFunction function("jira_adf_text", {LogicalType::VARCHAR}, LogicalType::VARCHAR, AdfText);
	duckdb_compat::NameParameters(function, {"document"});
	CreateScalarFunctionInfo info(std::move(function));
	FunctionDescription description;
	description.parameter_names = {"document"};
	description.description = "The text of a rich text document (Atlassian Document Format) as a reader sees it: "
	                          "blocks separated by an empty line, list items by a line break, table cells by a tab. "
	                          "NULL if the value is no document.";
	description.examples = {"SELECT key, jira_adf_text(description) FROM j.issues"};
	description.categories = {"jira"};
	info.descriptions.push_back(std::move(description));
	loader.RegisterFunction(std::move(info));
}

} // namespace jira
} // namespace duckdb
