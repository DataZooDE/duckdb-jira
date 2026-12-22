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

} // namespace jira
} // namespace duckdb
