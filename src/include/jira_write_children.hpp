// INSERT INTO comments, worklogs and links: planned and staged; jira_commit.cpp sends them.
#pragma once

#include "jira_write.hpp"

namespace duckdb {

class TableCatalogEntry;

namespace jira {

//! comments, worklogs or links.
bool IsChildTable(const TableCatalogEntry &table);
//! Throws for everything that is wrong before a row is read.
PhysicalOperator &PlanChildInsert(PhysicalPlanGenerator &planner, LogicalInsert &op,
                                  optional_ptr<PhysicalOperator> source, WriteTarget target);
//! UPDATE and DELETE: throws for a child table, returns for any other.
void RefuseChildChange(const TableCatalogEntry &table);

} // namespace jira
} // namespace duckdb
