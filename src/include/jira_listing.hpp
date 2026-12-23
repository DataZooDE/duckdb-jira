// Lists ids by search/jql and makes a range of each block; used by issues, comments, worklogs and changelog. Repeated
// ids, warnings, loops and empty pages are dealt with here.
#pragma once

#include <functional>
#include <memory>

#include "datazoo/http_duckdb/paged_scan.hpp"
#include "duckdb.hpp"

#include "jira_blocks.hpp"
#include "jira_ids.hpp"
#include "jira_site.hpp"
#include "jira_site_api.hpp"

namespace duckdb {
namespace jira {

using datazoo::http::Outcome;
using datazoo::http::PageSource;
using datazoo::http::PageStep;
using datazoo::http::RangeListing;

class IssueListing : public RangeListing {
public:
	//! Key and project only if asked for: 100 per page then.
	struct Listed {
		std::string id, key, project_id, project_key;
	};
	using MakeRange = std::function<std::unique_ptr<PageSource>(std::vector<Listed> block)>;

	IssueListing(shared_ptr<Site> site, SearchRequest first, ProjectScope scope, BlockRule rule, MakeRange make);
	~IssueListing() override;

	Request Next() override;
	PageStep Accept(Response &answer, std::vector<std::unique_ptr<PageSource>> &ranges) override;
	PageStep Failed(const Outcome &outcome) override;
	//! The scan proves the login at its end.
	bool SawEmptyPage() const;

private:
	//! Defined in jira_listing.cpp.
	struct State;
	std::unique_ptr<State> state;
};

} // namespace jira
} // namespace duckdb
