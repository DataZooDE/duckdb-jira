// Small helpers over DuckDB's yyjson: an owned document and tolerant member access.
#pragma once

#include <memory>
#include <string>

#include "yyjson.hpp"

namespace duckdb {
namespace jira {

using JsonDoc = std::unique_ptr<duckdb_yyjson::yyjson_doc, void (*)(duckdb_yyjson::yyjson_doc *)>;

inline JsonDoc ReadJson(const std::string &text) {
	return JsonDoc(duckdb_yyjson::yyjson_read(text.data(), text.size(), 0), duckdb_yyjson::yyjson_doc_free);
}

//! Whether both are the same document. False if one is nested too deep to look: yyjson_equals calls itself for each
//! level, and a site can send any document.
inline bool SameJson(const std::string &a, const std::string &b) {
	const auto shallow = [](const std::string &json) {
		int depth = 0;
		bool text = false;
		for (size_t i = 0; i < json.size(); i++) {
			const char c = json[i];
			if (text) {
				i += c == '\\';
				text = c != '"';
			} else if (c == '"') {
				text = true;
			} else if (c == '[' || c == '{') {
				if (++depth > 500) {
					return false;
				}
			} else if (c == ']' || c == '}') {
				depth--;
			}
		}
		return true;
	};
	if (!shallow(a) || !shallow(b)) {
		return false;
	}
	const auto one = ReadJson(a), other = ReadJson(b);
	const auto x = duckdb_yyjson::yyjson_doc_get_root(one.get()), y = duckdb_yyjson::yyjson_doc_get_root(other.get());
	return x && y && duckdb_yyjson::yyjson_equals(x, y);
}

//! Null for an empty document and for a missing member, which every function below accepts.
inline duckdb_yyjson::yyjson_val *JsonRoot(const JsonDoc &doc) {
	return duckdb_yyjson::yyjson_doc_get_root(doc.get());
}

inline duckdb_yyjson::yyjson_val *JsonMember(duckdb_yyjson::yyjson_val *object, const char *name) {
	return duckdb_yyjson::yyjson_obj_get(object, name);
}

//! Empty for anything that is not a string.
inline std::string JsonText(duckdb_yyjson::yyjson_val *value) {
	return duckdb_yyjson::yyjson_is_str(value)
	           ? std::string(duckdb_yyjson::yyjson_get_str(value), duckdb_yyjson::yyjson_get_len(value))
			   : std::string();
}

inline std::string JsonText(duckdb_yyjson::yyjson_val *object, const char *name) {
	return JsonText(JsonMember(object, name));
}

//! No value as Jira's screens see it: missing, null, an empty list or an empty text.
inline bool IsNothing(duckdb_yyjson::yyjson_val *value) {
	using namespace duckdb_yyjson; // NOLINT
	return !value || yyjson_is_null(value) || (yyjson_is_arr(value) && yyjson_arr_size(value) == 0) ||
	       (yyjson_is_str(value) && yyjson_get_len(value) == 0);
}

} // namespace jira
} // namespace duckdb
