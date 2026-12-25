#include "jira_adf.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <vector>

#include "jira_json.hpp"
#include "jira_time.hpp"
#include "jira_utf8.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace {

//! Of nodes in nodes. Editors stop at a few levels of lists in tables in panels.
const int MAX_DEPTH = 100; // up to some 120 KiB of stack on x86-64; a thread has 512 KiB on macOS

std::string Join(const std::vector<std::string> &parts, const char *separator) {
	std::string out;
	for (size_t i = 0; i < parts.size(); i++) {
		out += (i == 0 ? "" : separator) + parts[i];
	}
	return out;
}

std::string ReplaceLineBreaks(const std::string &text, const std::string &with) {
	std::string out;
	for (char c : text) {
		if (c == '\n') {
			out += with;
		} else {
			out += c;
		}
	}
	return out;
}

std::string DateText(const std::string &millis) {
	std::string date;
	const bool number =
	    !millis.empty() && millis.size() < 16 && millis.find_first_not_of("0123456789") == std::string::npos;
	return number && FormatDate(std::stoll(millis) / 86400000, date) ? date : millis;
}

std::string TextWithLink(yyjson_val *node) {
	auto text = JsonText(node, "text");
	size_t i, n;
	yyjson_val *mark;
	yyjson_arr_foreach(JsonMember(node, "marks"), i, n, mark) {
		auto href = JsonText(JsonMember(mark, "attrs"), "href");
		if (JsonText(mark, "type") == "link" && !href.empty() && href != text) {
			return text + " (" + href + ")";
		}
	}
	return text;
}

class Renderer {
public:
	bool TooDeep() const {
		return too_deep;
	}

	//! The blocks inside a node; inline nodes next to each other are one block.
	std::vector<std::string> Blocks(yyjson_val *node) {
		std::vector<std::string> blocks;
		if (++depth > MAX_DEPTH) {
			too_deep = true;
		}
		std::string line, text;
		bool in_line = false;
		size_t i, n;
		yyjson_val *child;
		yyjson_arr_foreach(JsonMember(node, "content"), i, n, child) {
			if (too_deep) {
				break;
			}
			if (Inline(child, text)) {
				line += text;
				in_line = true;
			} else if (Block(child, text)) {
				if (in_line) {
					blocks.push_back(std::move(line));
					line.clear();
					in_line = false;
				}
				blocks.push_back(std::move(text));
			}
		}
		if (in_line) {
			blocks.push_back(std::move(line));
		}
		depth--;
		return blocks;
	}

private:
	//! False if the node is not one that stands inside a line.
	static bool Inline(yyjson_val *node, std::string &out) {
		const auto type = JsonText(node, "type");
		auto attrs = JsonMember(node, "attrs");
		if (type == "text") {
			out = TextWithLink(node);
		} else if (type == "hardBreak") {
			out = "\n";
		} else if (type == "date") {
			out = DateText(JsonText(attrs, "timestamp"));
		} else if (yyjson_get_len(JsonMember(attrs, "text")) > 0) { // mention, emoji, status
			out = JsonText(attrs, "text");
		} else if (type == "mention") {
			out = "@" + JsonText(attrs, "id");
		} else if (type == "emoji") {
			out = JsonText(attrs, "shortName");
		} else if (type == "inlineCard" || type == "blockCard" || type == "embedCard") {
			out = JsonText(attrs, "url");
		} else if (type == "media" || type == "mediaInline") {
			out = JsonText(attrs, "alt");
		} else {
			return false;
		}
		return true;
	}

	//! False if there is nothing to show, not even an empty line.
	bool Block(yyjson_val *node, std::string &out) {
		const auto type = JsonText(node, "type");
		if (type == "rule") {
			out = "---";
		} else if (type == "bulletList" || type == "orderedList" || type == "taskList" || type == "decisionList") {
			out = List(node, type == "orderedList");
		} else if (type == "table") {
			out = Join(Blocks(node), "\n");
		} else if (type == "tableRow") {
			auto cells = Blocks(node);
			for (auto &cell : cells) {
				cell = ReplaceLineBreaks(cell, " ");
			}
			out = Join(cells, "\t");
		} else if (type == "tableCell" || type == "tableHeader") {
			out = Join(Blocks(node), "\n");
		} else {
			auto blocks = Blocks(node);
			auto title = JsonText(JsonMember(node, "attrs"), "title"); // expand
			if (!title.empty()) {
				blocks.insert(blocks.begin(), title);
			}
			if (blocks.empty() && type != "paragraph") {
				return false;
			}
			out = Join(blocks, "\n\n");
		}
		return true;
	}

	std::string List(yyjson_val *list, bool ordered) {
		std::vector<std::string> items;
		if (++depth > MAX_DEPTH) { // here too: a list can stand in a list without Blocks in between
			too_deep = true;
		}
		auto number = ordered ? yyjson_get_sint(JsonMember(JsonMember(list, "attrs"), "order")) : 0;
		number = number > 0 && number < INT32_MAX ? number : 1;
		size_t i, n;
		yyjson_val *item;
		yyjson_arr_foreach(JsonMember(list, "content"), i, n, item) {
			if (too_deep) {
				break;
			}
			const auto type = JsonText(item, "type");
			std::string marker = "- ", text;
			if (type == "taskItem") {
				marker = JsonText(JsonMember(item, "attrs"), "state") == "DONE" ? "[x] " : "[ ] ";
			} else if (ordered) {
				marker = std::to_string(number++) + ". ";
			} else if (type == "taskList") { // stands beside the item it belongs to
				marker = "  ";
				Block(item, text);
			}
			if (text.empty()) {
				text = Join(Blocks(item), "\n");
			}
			items.push_back(marker + ReplaceLineBreaks(text, "\n" + std::string(marker.size(), ' ')));
		}
		depth--;
		return Join(items, "\n");
	}

	int depth = 0;
	bool too_deep = false;
};

using MutDoc = std::unique_ptr<yyjson_mut_doc, void (*)(yyjson_mut_doc *)>;

yyjson_mut_val *AddNode(yyjson_mut_doc *doc, yyjson_mut_val *content, const char *type) {
	auto node = yyjson_mut_arr_add_obj(doc, content);
	yyjson_mut_obj_add_str(doc, node, "type", type);
	return node;
}

//! False if the text is not UTF-8.
bool Clean(const std::string &text, std::string &out) {
	for (size_t pos = 0; pos < text.size();) {
		const auto start = pos;
		uint32_t cp;
		if (!NextCodePoint(text, pos, cp)) {
			return false;
		}
		if (cp == '\r') { // \r\n and a lone \r are both a line break
			if (pos == text.size() || text[pos] != '\n') {
				out += '\n';
			}
		} else if (cp >= 0x20 || cp == '\t' || cp == '\n') {
			out.append(text, start, pos - start);
		}
	}
	return true;
}

void AddParagraph(yyjson_mut_doc *doc, yyjson_mut_val *blocks, const std::string &text) {
	auto paragraph = AddNode(doc, blocks, "paragraph");
	auto content = yyjson_mut_obj_add_arr(doc, paragraph, "content");
	for (size_t from = 0;;) {
		const auto to = std::min(text.find('\n', from), text.size());
		if (to > from) { // a text node must not be empty
			auto node = AddNode(doc, content, "text");
			yyjson_mut_obj_add_strncpy(doc, node, "text", text.data() + from, to - from);
		}
		if (to == text.size()) {
			return;
		}
		AddNode(doc, content, "hardBreak");
		from = to + 1;
	}
}

//! An array, or nothing.
bool IsList(yyjson_val *value) {
	return !value || yyjson_is_arr(value);
}

//! No marks, and no attributes but the id the editor gives a node.
bool IsUnformatted(yyjson_val *node, bool may_have_text = false) {
	auto marks = JsonMember(node, "marks");
	if (!IsList(marks) || yyjson_arr_size(marks) > 0) {
		return false;
	}
	size_t i, n;
	yyjson_val *key, *value;
	yyjson_obj_foreach(JsonMember(node, "attrs"), i, n, key, value) {
		const auto name = JsonText(key);
		if (name != "localId" && !(may_have_text && name == "text")) {
			return false;
		}
	}
	return true;
}

} // namespace

bool AdfToText(const std::string &json, std::string &text) {
	auto parsed = ReadJson(json);
	auto root = JsonRoot(parsed);
	if (yyjson_is_str(root)) {
		text = JsonText(root);
		return true;
	}
	if (JsonText(root, "type") != "doc") {
		return false;
	}
	Renderer renderer;
	auto blocks = renderer.Blocks(root);
	if (renderer.TooDeep()) {
		return false;
	}
	text = Join(blocks, "\n\n");
	return true;
}

bool TextToAdf(const std::string &text, std::string &json) {
	std::string clean;
	if (!Clean(text, clean)) {
		return false;
	}
	MutDoc doc(yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free);
	auto root = yyjson_mut_obj(doc.get());
	yyjson_mut_doc_set_root(doc.get(), root);
	yyjson_mut_obj_add_int(doc.get(), root, "version", 1);
	yyjson_mut_obj_add_str(doc.get(), root, "type", "doc");
	auto blocks = yyjson_mut_obj_add_arr(doc.get(), root, "content");
	for (size_t from = 0; !clean.empty();) {
		const auto to = clean.find("\n\n", from);
		AddParagraph(doc.get(), blocks, clean.substr(from, to == std::string::npos ? to : to - from));
		if (to == std::string::npos) {
			break;
		}
		from = to + 2;
	}
	size_t size;
	std::unique_ptr<char, void (*)(void *)> written(yyjson_mut_write(doc.get(), 0, &size), std::free);
	if (!written) {
		return false;
	}
	json.assign(written.get(), size);
	return true;
}

bool IsPlainText(const std::string &json) {
	if (json.empty()) {
		return true;
	}
	auto parsed = ReadJson(json);
	auto root = JsonRoot(parsed);
	if (yyjson_is_null(root) || yyjson_is_str(root)) {
		return true;
	}
	if (JsonText(root, "type") != "doc" || !IsList(JsonMember(root, "content"))) {
		return false;
	}
	size_t i, n, j, m;
	yyjson_val *paragraph, *node;
	yyjson_arr_foreach(JsonMember(root, "content"), i, n, paragraph) {
		auto content = JsonMember(paragraph, "content");
		if (JsonText(paragraph, "type") != "paragraph" || !IsUnformatted(paragraph) || !IsList(content)) {
			return false;
		}
		yyjson_arr_foreach(content, j, m, node) {
			const auto type = JsonText(node, "type");
			// the editor writes the line break of a hardBreak into its attrs
			if ((type != "text" && type != "hardBreak") || !IsUnformatted(node, type == "hardBreak")) {
				return false;
			}
		}
	}
	return true;
}

} // namespace jira
} // namespace duckdb
