#include "jira_error.hpp"

#include <algorithm>

#include "jira_error_json.hpp"
#include "jira_utf8.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

const size_t MAX_SNIPPET = 300;

ErrorKind KindFor(int status) {
	switch (status) {
	case 400:
		return ErrorKind::BAD_REQUEST;
	case 401:
		return ErrorKind::AUTH;
	case 403:
		return ErrorKind::FORBIDDEN;
	case 404:
		return ErrorKind::NOT_FOUND;
	case 410:
		return ErrorKind::GONE;
	case 429:
		return ErrorKind::RATE_LIMITED;
	case 502:
	case 503:
	case 504:
		return ErrorKind::TRANSIENT;
	default:
		return status >= 500 ? ErrorKind::SERVER : ErrorKind::OTHER;
	}
}

} // namespace

std::string OneLine(const std::string &body) {
	std::string out;
	bool gap = false;
	for (size_t pos = 0; pos < body.size();) {
		const auto start = pos;
		uint32_t cp;
		if (!NextCodePoint(body, pos, cp) || cp == ' ' || IsUnseen(cp)) {
			gap = !out.empty();
			continue;
		}
		const auto piece = (gap ? " " : "") + body.substr(start, pos - start);
		if (out.size() + piece.size() > MAX_SNIPPET) {
			return out + "...";
		}
		out += piece;
		gap = false;
	}
	return out;
}

std::string Shown(const std::string &name) {
	std::string out;
	size_t at = 0, kept = 0;
	while (at < name.size()) {
		const auto from = at;
		uint32_t code;
		if (!NextCodePoint(name, at, code)) {
			break;
		}
		if (IsUnseen(code)) {
			continue;
		}
		if (kept++ == 100) {
			return "'" + out + "...'";
		}
		out.append(name, from, at - from);
	}
	return "'" + out + "'";
}

void ReadErrorCollection(yyjson_val *value, JiraError &error) {
	size_t i, n;
	yyjson_val *key, *message;
	auto messages = yyjson_is_arr(value) ? value : JsonMember(value, "errorMessages"); // issue/bulkfetch: a bare list
	yyjson_arr_foreach(messages, i, n, message) {
		if (yyjson_get_len(message) > 0 && yyjson_is_str(message)) {
			error.messages.push_back(JsonText(message));
		}
	}
	yyjson_obj_foreach(JsonMember(value, "errors"), i, n, key, message) {
		if (yyjson_is_str(message)) {
			error.fields.emplace_back(JsonText(key), JsonText(message));
		}
	}
}

JiraError ParseError(int http_status, const std::string &body) {
	JiraError e;
	e.http_status = http_status;
	e.kind = KindFor(http_status);
	if (body.empty()) {
		e.messages.push_back("status " + std::to_string(http_status) + " with an empty body");
		return e;
	}
	auto doc = ReadJson(body);
	if (!doc) {
		const auto first = body.find_first_not_of(" \t\r\n");
		if (first != std::string::npos && body[first] == '<') {
			e.kind = ErrorKind::NOT_JSON;
			e.messages.push_back("expected JSON, got HTML (a wrong site address, a login page or a proxy?)");
		} else if (auto text = OneLine(body); !text.empty()) {
			e.messages.push_back(text);
		}
		return e;
	}
	auto root = JsonRoot(doc);
	ReadErrorCollection(root, e);
	if (e.messages.empty() && e.fields.empty()) { // the API gateway and the token endpoint have their own shapes
		const auto oauth = JsonText(root, "error"), detail = JsonText(root, "error_description");
		const auto text = oauth.empty() ? JsonText(root, "message") : oauth + (detail.empty() ? "" : ": ") + detail;
		if (!text.empty()) {
			e.messages.push_back(text);
			return e;
		}
		const auto title = JsonText(root, "title"), more = JsonText(root, "detail"); // application/problem+json
		if (!title.empty() || !more.empty()) {
			e.messages.push_back(title + (title.empty() || more.empty() ? "" : ": ") + more);
		}
	}
	return e;
}

std::string DescribeError(const JiraError &error, const FieldLabels &labels) {
	std::string out;
	for (auto &m : error.messages) {
		out += (out.empty() ? "" : " ") + m;
	}
	for (auto &f : error.fields) {
		const bool said = std::any_of(error.messages.begin(), error.messages.end(), [&](const std::string &m) {
			return m == f.second ||
			       (m.size() > f.second.size() + 2 &&
			        m.compare(m.size() - f.second.size() - 2, std::string::npos, ": " + f.second) == 0);
		});
		if (said) {
			continue;
		}
		// Jira's screens name its own fields as the label does; only a custom field needs its id
		auto label = labels.find(f.first);
		const bool custom = f.first.compare(0, 12, "customfield_") == 0;
		const auto name = label == labels.end() ? f.first
		                  : custom              ? label->second + " (" + f.first + ")"
		                                        : label->second;
		out += (out.empty() ? "" : " ") + name + ": " + f.second;
	}
	return out.empty() ? "status " + std::to_string(error.http_status) + " without a message" : out;
}

std::string FormatError(const JiraError &error, const std::string &method, const std::string &path,
                        const FieldLabels &labels) {
	return "Jira " + std::to_string(error.http_status) + " on " + method + " " + path + ": " +
	       DescribeError(error, labels);
}

} // namespace jira
} // namespace duckdb
