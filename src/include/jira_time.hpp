// Jira's date and time texts. Timestamps are microseconds since 1970 in UTC, dates are days since 1970.
#pragma once

#include <cstdint>
#include <string>

namespace duckdb {
namespace jira {

//! "2026-01-05T10:30:45.123+0100", also "+01:00" and "Z". False without an offset: the instant would be a guess.
bool ParseTimestamp(const std::string &text, int64_t &utc_micros);
//! "2026-01-05"
bool ParseDate(const std::string &text, int32_t &days);

// The writers return false outside the years 1 to 9999.

//! "2026-01-05T09:30:45.123+0000", as Jira takes it in a field. Jira keeps milliseconds; smaller parts are cut off.
bool FormatTimestamp(int64_t utc_micros, std::string &out);
bool FormatDate(int64_t days, std::string &out);
//! "2026-01-05 10:30" for JQL, from minutes since 1970 of a wall clock.
bool FormatJqlMinute(int64_t wall_minutes, std::string &out);

//! Division that rounds down, also for times before 1970.
int64_t FloorDiv(int64_t a, int64_t b);

} // namespace jira
} // namespace duckdb
