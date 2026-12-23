#include "jira_site_api.hpp"

#include <stdexcept>

namespace duckdb {
namespace jira {

std::unique_ptr<SiteApi> CloudApi(const Origin &) {
	throw std::logic_error("jira: not implemented yet (package 1C)");
}

} // namespace jira
} // namespace duckdb
