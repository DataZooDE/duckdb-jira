#include "jira_time.hpp"

#include <cstdio>

namespace duckdb {
namespace jira {

namespace {

const int64_t MICROS_PER_SECOND = 1000000;
const int64_t SECONDS_PER_DAY = 86400;
const int64_t MIN_DAY = -719162; // 0001-01-01
const int64_t MAX_DAY = 2932896; // 9999-12-31

struct Reader {
	const std::string &text;
	size_t pos = 0;

	//! Exactly n digits.
	bool Digits(int n, int &out) {
		out = 0;
		for (int i = 0; i < n; i++, pos++) {
			if (pos >= text.size() || text[pos] < '0' || text[pos] > '9') {
				return false;
			}
			out = out * 10 + (text[pos] - '0');
		}
		return true;
	}
	bool Is(char c) {
		if (pos < text.size() && text[pos] == c) {
			pos++;
			return true;
		}
		return false;
	}
	bool AtEnd() const {
		return pos == text.size();
	}
};

// Howard Hinnant's days_from_civil and civil_from_days: years run from March, 400 years are an era of 146097 days.
int64_t DaysFromCivil(int year, int month, int day) {
	const int64_t y = year - (month <= 2);
	const int64_t era = FloorDiv(y, 400);
	const int64_t year_of_era = y - era * 400;
	const int64_t day_of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
	const int64_t day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
	return era * 146097 + day_of_era - 719468;
}

void CivilFromDays(int64_t days, int &year, int &month, int &day) {
	days += 719468;
	const int64_t era = FloorDiv(days, 146097);
	const int64_t day_of_era = days - era * 146097;
	const int64_t year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
	const int64_t day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
	const int64_t shifted_month = (5 * day_of_year + 2) / 153;
	day = static_cast<int>(day_of_year - (153 * shifted_month + 2) / 5 + 1);
	month = static_cast<int>(shifted_month < 10 ? shifted_month + 3 : shifted_month - 9);
	year = static_cast<int>(year_of_era + era * 400 + (month <= 2));
}

int DaysInMonth(int year, int month) {
	static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
	return month == 2 && leap ? 29 : days[month - 1];
}

bool ReadDate(Reader &r, int64_t &days) {
	int year, month, day;
	if (!r.Digits(4, year) || !r.Is('-') || !r.Digits(2, month) || !r.Is('-') || !r.Digits(2, day)) {
		return false;
	}
	if (year < 1 || month < 1 || month > 12 || day < 1 || day > DaysInMonth(year, month)) {
		return false;
	}
	days = DaysFromCivil(year, month, day);
	return true;
}

bool ReadFraction(Reader &r, int64_t &micros) {
	micros = 0;
	if (!r.Is('.')) {
		return true;
	}
	int digits = 0, digit;
	for (; !r.AtEnd() && r.text[r.pos] >= '0' && r.text[r.pos] <= '9'; digits++) {
		r.Digits(1, digit);
		if (digits < 6) {
			micros = micros * 10 + digit;
		}
	}
	for (int i = digits; i < 6; i++) {
		micros *= 10;
	}
	return digits > 0;
}

bool ReadOffset(Reader &r, int64_t &seconds) {
	if (r.Is('Z')) {
		seconds = 0;
		return true;
	}
	const bool west = r.Is('-');
	int hours, minutes;
	if ((!west && !r.Is('+')) || !r.Digits(2, hours)) {
		return false;
	}
	r.Is(':');
	if (!r.Digits(2, minutes) || hours > 18 || minutes > 59) {
		return false;
	}
	seconds = (hours * 60 + minutes) * (west ? -60 : 60);
	return true;
}

template <class... ARGS>
std::string Print(const char *format, ARGS... args) {
	char buffer[64];
	std::snprintf(buffer, sizeof(buffer), format, args...);
	return buffer;
}

} // namespace

int64_t FloorDiv(int64_t a, int64_t b) {
	return a / b - (a % b < 0);
}

bool ParseTimestamp(const std::string &text, int64_t &utc_micros) {
	Reader r {text};
	int64_t days, micros, offset;
	int hour, minute, second;
	if (!ReadDate(r, days) || !r.Is('T') || !r.Digits(2, hour) || !r.Is(':') || !r.Digits(2, minute) || !r.Is(':') ||
	    !r.Digits(2, second) || !ReadFraction(r, micros) || !ReadOffset(r, offset) || !r.AtEnd()) {
		return false;
	}
	if (hour > 23 || minute > 59 || second > 59) {
		return false;
	}
	const int64_t seconds = days * SECONDS_PER_DAY + hour * 3600 + minute * 60 + second - offset;
	utc_micros = seconds * MICROS_PER_SECOND + micros;
	return true;
}

bool ParseDate(const std::string &text, int32_t &days) {
	Reader r {text};
	int64_t d;
	if (!ReadDate(r, d) || !r.AtEnd()) {
		return false;
	}
	days = static_cast<int32_t>(d);
	return true;
}

bool FormatDate(int64_t days, std::string &out) {
	if (days < MIN_DAY || days > MAX_DAY) {
		return false;
	}
	int year, month, day;
	CivilFromDays(days, year, month, day);
	out = Print("%04d-%02d-%02d", year, month, day);
	return true;
}

bool FormatTimestamp(int64_t utc_micros, std::string &out) {
	const int64_t millis = FloorDiv(utc_micros, 1000);
	const int64_t seconds = FloorDiv(millis, 1000);
	const int64_t days = FloorDiv(seconds, SECONDS_PER_DAY);
	if (!FormatDate(days, out)) {
		return false;
	}
	const int second = static_cast<int>(seconds - days * SECONDS_PER_DAY);
	out += Print("T%02d:%02d:%02d.%03d+0000", second / 3600, second / 60 % 60, second % 60,
	             static_cast<int>(millis - seconds * 1000));
	return true;
}

bool FormatJqlMinute(int64_t wall_minutes, std::string &out) {
	const int64_t days = FloorDiv(wall_minutes, 1440);
	if (!FormatDate(days, out)) {
		return false;
	}
	const int minute = static_cast<int>(wall_minutes - days * 1440);
	out += Print(" %02d:%02d", minute / 60, minute % 60);
	return true;
}

} // namespace jira
} // namespace duckdb
