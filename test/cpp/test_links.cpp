#include <catch2/catch_test_macros.hpp>

#include "jira_links.hpp"
#include "random_input.hpp"

#include <set>

using namespace duckdb::jira;
using namespace duckdb_yyjson; // NOLINT

namespace {

const std::string BLOCKS = R"("type": {"id": "10000", "name": "Blocks", "inward": "is blocked by", "outward": "blocks"})";

std::string Entry(const std::string &id, const std::string &ends) {
	return "{\"id\": \"" + id + "\", " + BLOCKS + (ends.empty() ? "" : ", " + ends) + "}";
}

std::string Out(const std::string &id, const std::string &key) {
	return "\"outwardIssue\": {\"id\": \"" + id + "\", \"key\": \"" + key + "\"}";
}

std::string In(const std::string &id, const std::string &key) {
	return "\"inwardIssue\": {\"id\": \"" + id + "\", \"key\": \"" + key + "\"}";
}

struct Read {
	JsonDoc doc;
	std::vector<IssueLink> links;
	std::string error;
	bool ok;

	explicit Read(const std::string &field) : doc(ReadJson(field)) {
		REQUIRE((field.empty() || doc != nullptr));
		ok = ReadIssueLinks(JsonRoot(doc), "10042", links, error);
	}
};

std::string Refused(const std::string &field) {
	Read read(field);
	REQUIRE_FALSE(read.ok);
	CHECK(read.links.empty());
	return read.error;
}

} // namespace

TEST_CASE("each shape of a link", "[links]") {
	Read read("[" + Entry("1", Out("10", "DEV-1")) + "," + Entry("2", In("11", "DEV-2")) + "," + Entry("3", "") + "]");
	REQUIRE(read.ok);
	REQUIRE(read.links.size() == 3);
	CHECK(read.links[0].id == "1");
	CHECK(read.links[0].direction == LinkDirection::OUTWARD);
	CHECK(read.links[0].linked_id == "10");
	CHECK(read.links[0].linked_key == "DEV-1");
	CHECK(JsonText(read.links[0].relation) == "blocks");
	CHECK(JsonText(read.links[0].type, "name") == "Blocks");
	CHECK(read.links[1].direction == LinkDirection::INWARD);
	CHECK(read.links[1].linked_key == "DEV-2");
	CHECK(JsonText(read.links[1].relation) == "is blocked by");
	CHECK(read.links[2].direction == LinkDirection::UNKNOWN);
	CHECK(read.links[2].linked_id.empty());
	CHECK(read.links[2].linked_key.empty());
	CHECK(read.links[2].relation == nullptr);
	CHECK(JsonText(read.links[2].type, "id") == "10000");
}

TEST_CASE("no field, null and an empty list are no links", "[links]") {
	for (auto &field : {"", "null", "[]"}) {
		INFO(field);
		Read read(field);
		CHECK(read.ok);
		CHECK(read.links.empty());
	}
}

TEST_CASE("an end that is null is not there; a type that does not fit is left to the decoder", "[links]") {
	Read read("[" + Entry("1", "\"inwardIssue\": null, " + Out("10", "A-1")) + R"(, {"id": "2", "type": 7}, {"id": "3"}])");
	REQUIRE(read.ok);
	REQUIRE(read.links.size() == 3);
	CHECK(read.links[0].direction == LinkDirection::OUTWARD);
	CHECK(yyjson_is_int(read.links[1].type));
	CHECK(read.links[1].relation == nullptr);
	CHECK(read.links[2].type == nullptr);
}

TEST_CASE("one link from both of its ends: a link of an issue to itself", "[links]") {
	Read read("[" + Entry("1", Out("10042", "A-1")) + "," + Entry("1", In("10042", "A-1")) + "]");
	REQUIRE(read.ok);
	CHECK(read.links.size() == 2);
}

TEST_CASE("what could mean a missing or wrong row is an error", "[links]") {
	const std::string no_list = "Jira's links of issue 10042 came without a list, so some could be missing";
	CHECK(Refused("{}") == no_list);
	CHECK(Refused("\"none\"") == no_list);
	CHECK(Refused("7") == no_list);
	const std::string no_id = "Jira's links of issue 10042 came with one that has no usable id";
	for (auto &entry : {"7", "null", "{}", R"({"id": 7})", R"({"id": ""})", R"({"id": "x"})", R"({"id": "07"})"}) {
		INFO(entry);
		CHECK(Refused("[" + Entry("1", Out("10", "A-1")) + "," + entry + "]") == no_id);
	}
	for (auto &ends : {Out("10", "A-1"), std::string()}) {
		CHECK(Refused("[" + Entry("10301", ends) + "," + Entry("10301", ends) + "]") ==
		      "Jira's links of issue 10042 came with 10301 twice, so another could be missing");
	}
	CHECK(Refused("[" + Entry("10301", Out("10", "A-1") + ", " + In("11", "A-2")) + "]") ==
	      "Jira's link 10301 of issue 10042 names both an inward and an outward issue, so its direction is not known");
	const std::string no_end = "Jira's link 10301 of issue 10042 names an issue without a usable id or key";
	for (auto &end : {"7", "\"A-1\"", "[]", "{}", R"({"id": "10"})", R"({"key": "A-1"})", R"({"id": 10, "key": "A-1"})",
	                  R"({"id": "x", "key": "A-1"})", R"({"id": "10", "key": ""})", R"({"id": "10", "key": 1})"}) {
		INFO(end);
		CHECK(Refused("[" + Entry("10301", std::string("\"outwardIssue\": ") + end) + "]") == no_end);
		CHECK(Refused("[" + Entry("10301", std::string("\"inwardIssue\": ") + end) + "]") == no_end);
	}
}

TEST_CASE("random lists are read as written", "[links][property]") {
	Rng rng;
	for (int round = 0; round < FuzzRounds(500); round++) {
		std::string field = "[";
		std::vector<std::string> wanted;
		std::set<std::string> ids;
		for (int n = rng.Int(0, 80); n > 0; n--) {
			const auto id = std::to_string(rng.Int(1, 100000));
			const auto other = std::to_string(rng.Int(1, 100000));
			if (!ids.insert(id).second) {
				continue;
			}
			const auto key = "K" + other + "-" + std::to_string(rng.Int(1, 9));
			const int direction = rng.Int(0, 2);
			field += (field.size() > 1 ? "," : "") +
			         Entry(id, direction == 0 ? std::string() : direction == 1 ? Out(other, key) : In(other, key));
			wanted.push_back(id + " " + std::to_string(direction) + " " + (direction ? other + " " + key : " "));
		}
		Read read(field + "]");
		REQUIRE(read.ok);
		std::vector<std::string> found;
		for (auto &link : read.links) {
			found.push_back(link.id + " " + std::to_string(static_cast<int>(link.direction)) + " " + link.linked_id +
			                (link.linked_id.empty() ? " " : " ") + link.linked_key);
		}
		CHECK(found == wanted);
	}
}

TEST_CASE("any bytes are read or refused", "[links][property]") {
	Rng rng;
	const std::string body = "[" + Entry("1", Out("10", "A-1")) + "," + Entry("2", In("11", "A-2")) + "]";
	for (int round = 0; round < FuzzRounds(2000); round++) {
		std::string text = body;
		for (int n = rng.Int(1, 4); n > 0 && !text.empty(); n--) {
			const auto at = static_cast<size_t>(rng.Int(0, static_cast<int>(text.size()) - 1));
			switch (rng.Int(0, 3)) {
			case 0:
				text.erase(at, static_cast<size_t>(rng.Int(1, 20)));
				break;
			case 1:
				text.insert(at, rng.Text({"[", "]", "{", "}", "\"", ",", ":", "1e999", "null"}, 3));
				break;
			case 2:
				text[at] = static_cast<char>(rng.Int(0, 255));
				break;
			default:
				text.resize(at + 1);
			}
		}
		const auto doc = ReadJson(text);
		std::vector<IssueLink> links;
		std::string error;
		const bool ok = ReadIssueLinks(JsonRoot(doc), "10042", links, error);
		CHECK(ok == error.empty());
	}
}
