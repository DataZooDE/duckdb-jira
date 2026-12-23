#include "jira_site.hpp"

namespace duckdb {
namespace jira {

static constexpr const char *NOT_YET = "jira: not implemented yet (package 1C)";

struct Site::State {};

Site::Site(std::unique_ptr<State> state_p) : state(std::move(state_p)) {
}

Site::~Site() = default;

const Credentials &Site::Login() const {
	throw NotImplementedException(NOT_YET);
}

const SiteApi &Site::Api() const {
	throw NotImplementedException(NOT_YET);
}

Response Site::Send(ClientContext &, const Request &) {
	throw NotImplementedException(NOT_YET);
}

Myself Site::Me(ClientContext &, bool) {
	throw NotImplementedException(NOT_YET);
}

void Site::ProveLogin(ClientContext &) {
	throw NotImplementedException(NOT_YET);
}

void Site::CheckAnswer(const Response &) const {
	throw NotImplementedException(NOT_YET);
}

PagedScanOptions Site::ScanOptions(ClientContext &) {
	throw NotImplementedException(NOT_YET);
}

SiteNames &Site::Names() {
	throw NotImplementedException(NOT_YET);
}

SiteColumns &Site::Columns() {
	throw NotImplementedException(NOT_YET);
}

shared_ptr<Site> SiteOf(ClientContext &, const string &) {
	throw NotImplementedException(NOT_YET);
}

string FindSecret(ClientContext &, const string &) {
	throw NotImplementedException(NOT_YET);
}

} // namespace jira
} // namespace duckdb
