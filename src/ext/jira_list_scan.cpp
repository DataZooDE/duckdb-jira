#include "jira_list_scan.hpp"

namespace duckdb {
namespace jira {

TableFunction ListScan(shared_ptr<const ListTable>) {
	throw NotImplementedException("jira: not implemented yet (package 3A)");
}

} // namespace jira
} // namespace duckdb
