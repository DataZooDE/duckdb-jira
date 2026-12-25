// The JSON bodies that jira_site_api.cpp and jira_write_api.cpp put into their requests.
#pragma once

#include <cstdlib>
#include <new>
#include <stdexcept>
#include <string>
#include <vector>

#include "jira_ids.hpp"
#include "jira_json.hpp"

namespace duckdb {
namespace jira {

//! A JSON object as the body of a request.
class RequestBody {
public:
	RequestBody() : doc(duckdb_yyjson::yyjson_mut_doc_new(nullptr), duckdb_yyjson::yyjson_mut_doc_free) {
		if (!doc) {
			throw std::bad_alloc();
		}
		root = duckdb_yyjson::yyjson_mut_obj(doc.get());
		duckdb_yyjson::yyjson_mut_doc_set_root(doc.get(), root);
	}
	RequestBody &Add(const char *name, const std::string &text) {
		Done(duckdb_yyjson::yyjson_mut_obj_add_val(doc.get(), root, name, Text(text)));
		return *this;
	}
	RequestBody &Add(const char *name, size_t number) {
		Done(duckdb_yyjson::yyjson_mut_obj_add_uint(doc.get(), root, name, number));
		return *this;
	}
	RequestBody &Add(const char *name, const std::vector<std::string> &texts) {
		auto list = duckdb_yyjson::yyjson_mut_obj_add_arr(doc.get(), root, name);
		for (auto &text : texts) {
			Done(duckdb_yyjson::yyjson_mut_arr_append(list, Text(text)));
		}
		return *this;
	}
	RequestBody &AddIds(const char *name, const std::vector<std::string> &ids) {
		auto list = duckdb_yyjson::yyjson_mut_obj_add_arr(doc.get(), root, name);
		for (auto &id : ids) {
			uint64_t number;
			if (!ParseIssueId(id, number)) {
				throw std::invalid_argument("jira: an issue id is not a number");
			}
			Done(duckdb_yyjson::yyjson_mut_arr_add_uint(doc.get(), list, number));
		}
		return *this;
	}
	std::string Write() const {
		size_t size = 0;
		std::unique_ptr<char, decltype(&std::free)> text(duckdb_yyjson::yyjson_mut_write(doc.get(), 0, &size),
		                                                 std::free);
		if (!text) { // never an empty body instead: Jira could take it for a question without conditions
			throw std::invalid_argument("jira: a text for a request is not valid UTF-8");
		}
		return std::string(text.get(), size);
	}

private:
	//! yyjson says false without memory; the request would ask for something else.
	static void Done(bool added) {
		if (!added) {
			throw std::bad_alloc();
		}
	}
	duckdb_yyjson::yyjson_mut_val *Text(const std::string &text) {
		return duckdb_yyjson::yyjson_mut_strncpy(doc.get(), text.data(), text.size());
	}

	std::unique_ptr<duckdb_yyjson::yyjson_mut_doc, void (*)(duckdb_yyjson::yyjson_mut_doc *)> doc;
	duckdb_yyjson::yyjson_mut_val *root;
};

//! Without any, a search brings ids and bulkfetch all fields: so ids are asked for by name.
inline std::vector<std::string> FieldsOrId(const std::vector<std::string> &fields) {
	return fields.empty() ? std::vector<std::string> {"id"} : fields;
}

} // namespace jira
} // namespace duckdb
