// INSERT INTO comments, worklogs, links and uploads: planned and staged; jira_commit.cpp sends them.
#pragma once

#include "jira_write.hpp"

namespace duckdb {

class TableCatalogEntry;

namespace jira {

//! comments, worklogs, links or uploads.
bool IsChildTable(const TableCatalogEntry &table);
//! Throws for everything that is wrong before a row is read.
PhysicalOperator &PlanChildInsert(PhysicalPlanGenerator &planner, LogicalInsert &op,
                                  optional_ptr<PhysicalOperator> source, WriteTarget target);

} // namespace jira
} // namespace duckdb
