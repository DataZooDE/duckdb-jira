#include "jira_flush.hpp"

#include <stdexcept>
#include <utility>

namespace duckdb {
namespace jira {

namespace {

//! Until its package is built (docs/design/writes.md, 5): nothing calls it yet.
[[noreturn]] void NotBuilt() {
	throw std::logic_error("jira: not built yet: package 3");
}

} // namespace

const char *OpName(ChangeOp) {
	NotBuilt();
}

const char *StatusName(ChangeStatus) {
	NotBuilt();
}

const char *VerificationName(Verification) {
	NotBuilt();
}

struct Flush::State {
	std::vector<StagedChange> changes;
	FlushOptions options;
};

Flush::Flush(std::vector<StagedChange> changes, FlushOptions options) : state(new State()) {
	state->changes = std::move(changes);
	state->options = std::move(options);
}

Flush::~Flush() = default;

Step Flush::Next(Millis) {
	NotBuilt();
}

void Flush::Done(const Step &, const Reply &, Millis) {
	NotBuilt();
}

void Flush::NotStarted(const std::string &) {
	NotBuilt();
}

void Flush::Cancel() {
	NotBuilt();
}

void Flush::GiveUp(const std::string &) {
	NotBuilt();
}

const std::vector<StagedChange> &Flush::Changes() const {
	return state->changes;
}

std::vector<std::string> Flush::TouchedIssues() const {
	NotBuilt();
}

std::string Flush::ErrorText(bool) const {
	NotBuilt();
}

} // namespace jira
} // namespace duckdb
