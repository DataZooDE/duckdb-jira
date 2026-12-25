#include "jira_encode.hpp"

#include <stdexcept>

namespace duckdb {
namespace jira {

namespace {

//! Until its package is built (docs/design/writes.md, 5): nothing calls it yet.
[[noreturn]] void NotBuilt() {
	throw std::logic_error("jira: not built yet: package 2");
}

} // namespace

bool EncodeField(const FieldColumn &, const WrittenValue &, bool, SentField &, std::string &) {
	NotBuilt();
}

std::string ColumnMistake(const FieldColumn &, bool) {
	NotBuilt();
}

const char *const MARKER_KEY = "duckdb-jira";

std::string Marker(const std::string &, size_t) {
	NotBuilt();
}

bool ReadMarker(const std::string &, std::string &, size_t &) {
	NotBuilt();
}

std::string BodyOfCreates(const std::vector<const StagedChange *> &, const std::string &) {
	NotBuilt();
}

std::string BodyOfEdit(const StagedChange &) {
	NotBuilt();
}

std::string BodyOfTransition(const StagedChange &) {
	NotBuilt();
}

std::string BodyOfComment(const StagedChange &, const std::string &) {
	NotBuilt();
}

std::string BodyOfWorklog(const StagedChange &, const std::string &) {
	NotBuilt();
}

} // namespace jira
} // namespace duckdb
