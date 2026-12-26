// Lists ids by search/jql and makes a range of each block; used by issues, comments, worklogs and changelog. Repeated
// ids, warnings, loops and empty pages are dealt with here.
#pragma once

#include <functional>
#include <memory>

#include "datazoo/http_duckdb/paged_scan.hpp"
#include "duckdb.hpp"

#include "jira_answers.hpp"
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

//! The pages of one search, for the listing and for a scan that reads whole issues from them.
class SearchPages {
public:
	//! prove_each: /myself is asked right after an answer that does not name the user, not at the end.
	SearchPages(shared_ptr<Site> site, SearchRequest first, ProjectScope scope, bool prove_each);
	~SearchPages();

	Request Next(size_t max);
	//! `page`: its issues that no page had before, without those outside of PROJECTS if the field project was asked
	//! for. Throws if the search is not complete.
	PageStep Accept(Response &answer, ListedPage &page);
	[[noreturn]] void Failed(const Outcome &outcome) const;
	//! All answers so far came to the user who is logged in.
	bool IsProven() const;
	//! The request sent last was for issues.
	bool AskedForIssues() const;
	size_t Pages() const;

private:
	//! Defined in jira_listing.cpp.
	struct State;
	std::unique_ptr<State> state;
};

class IssueListing : public RangeListing {
public:
	//! Key and project only if asked for: 100 per page then.
	struct Listed {
		std::string id, key, project_id, project_key;
	};
	using MakeRange = std::function<std::unique_ptr<PageSource>(std::vector<Listed> block)>;

	//! `beside`: ids that the search may miss. They are taken from no page, and come in blocks of their own when the
	//! listing ends, made by `make_beside`.
	IssueListing(shared_ptr<Site> site, SearchRequest first, ProjectScope scope, BlockRule rule, MakeRange make,
	             std::vector<std::string> beside = {}, MakeRange make_beside = nullptr);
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
