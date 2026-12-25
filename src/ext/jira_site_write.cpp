#include "jira_site_write.hpp"

namespace duckdb {
namespace jira {

namespace {

//! Until package 7 of docs/design/writes.md: nothing calls it yet.
[[noreturn]] void NotBuilt() {
	throw NotImplementedException("jira: not built yet: package 7");
}

} // namespace

struct SiteWriter::State {};

SiteWriter::SiteWriter(ClientContext &, shared_ptr<Site>) {
	NotBuilt();
}

SiteWriter::~SiteWriter() = default;

Reply SiteWriter::Read(const Request &, const datazoo::http::Canceller &) {
	NotBuilt();
}

Reply SiteWriter::Write(const Request &, const datazoo::http::Canceller &, bool) {
	NotBuilt();
}

} // namespace jira
} // namespace duckdb
