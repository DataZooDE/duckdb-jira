// Jira's fields (GET /rest/api/3/field) as columns of the issues table.
#pragma once

#include <string>
#include <vector>

namespace duckdb {
namespace jira {

//! What a field's value looks like on the wire, which decides the column type and the filters that may be sent.
enum class FieldKind {
	JSON,        //!< anything not listed here: the raw value
	TEXT,        //!< a string
	RICH_TEXT,   //!< an Atlassian Document
	NUMBER,      //!< a double
	DATE,        //!< "2026-01-05"
	TIMESTAMP,   //!< "2026-01-05T10:30:45.123+0100"
	USER,        //!< an object with accountId and displayName
	NAMED,       //!< an object with id and name: priority, resolution
	OPTION,      //!< an object with id and value: a select list
	PROJECT,     //!< an object with id, key and name
	ISSUE,       //!< an object with id and key: the parent
	TEXT_LIST,   //!< strings: labels
	NAMED_LIST,  //!< objects with id and name: versions, components
	OPTION_LIST, //!< objects with id and value
	USER_LIST,
	STATUS,     //!< {id, name, category}
	ISSUE_TYPE, //!< {id, name, level}
	SPRINT_LIST //!< {id[], name[], state[]}
};

struct FieldMeta {
	std::string id;   //!< summary, customfield_10016
	std::string name; //!< the label; of a system field it depends on the user's language
	bool custom = false;
	std::string type;        //!< schema.type
	std::string items;       //!< schema.items, for arrays
	std::string custom_type; //!< schema.custom, e.g. com.atlassian.jira.plugin.system.customfieldtypes:textarea
};

struct FieldColumn {
	std::string name;
	std::string field_id;
	std::string label;
	FieldKind kind;
};

//! False with an error if the body is not a list of fields.
bool ParseFields(const std::string &json, std::vector<FieldMeta> &fields, std::string &error);

FieldKind KindOf(const FieldMeta &field);

//! "Kühl-Typ (°C)" -> "kuehl_typ_c"; empty if nothing usable is left.
std::string SnakeCase(const std::string &label);

//! One column per field: system fields in a fixed order, then custom fields by number. System fields are named after their id, which is the same in every
//! language; custom fields after their label. Custom fields whose names clash, with each other or with a system field,
//! all get their number appended (story_points_10016), so that a name does not depend on the order of the fields.
//! Left out: what is a column, a table or a member of its own already (issuekey, comment, worklog, statusCategory).
std::vector<FieldColumn> BuildColumns(const std::vector<FieldMeta> &fields);

} // namespace jira
} // namespace duckdb
