// Files for Jira: names, types and the body that carries them. The limits were measured (J-199, J-203).
#include "jira_upload.hpp"

#include <catch2/catch_test_macros.hpp>

#include <stdexcept>

using namespace duckdb::jira;

namespace {

std::string Times(size_t n, const std::string &text) {
	std::string out;
	for (size_t i = 0; i < n; i++) {
		out += text;
	}
	return out;
}

std::string All(const UploadBody &body, size_t step) {
	std::string out;
	std::string piece(step, '\0');
	while (const auto n = body.Read(out.size(), &piece[0], step)) {
		out.append(piece, 0, n);
	}
	return out;
}

std::shared_ptr<const FileContent> Content(const std::string &bytes) {
	auto content = std::make_shared<FileContent>();
	content->bytes = bytes;
	return content;
}

const std::string XML = "text/xml";

} // namespace

TEST_CASE("a file name that Jira keeps", "[upload]") {
	for (std::string name : {"a.xml", "Rechnung Müller ß €.xml", "it's, ok; 100% & [more] (2).txt", "..", " ", "a%22b", "😀.txt"}) {
		INFO(name);
		CHECK(FileNameMistake(name, XML) == "");
	}
}

TEST_CASE("a file name that Jira would change is refused, with the name it would get", "[upload]") {
	CHECK(FileNameMistake("out/RE-1.edi", XML) ==
	      "Jira would store 'out/RE-1.edi' as 'out_RE-1.edi'. For a path use parse_filename(filename), else replace the "
	      "character, for example replace(number, '/', '-')");
	CHECK(FileNameMistake("a\\b<c>d:e|f?g*h\"i", XML).find("as 'a_b_c_d_e_f_g_h_i'.") != std::string::npos);
	// it would end the name in the head of the part
	CHECK(FileNameMistake("x.pdf\"; filename=\"evil.html", XML) != "");
}

TEST_CASE("a file name that Jira refuses", "[upload]") {
	CHECK(FileNameMistake("", XML) == "the filename is empty");
	for (std::string name : {std::string("a\r\nb"), std::string("a\0b", 3), std::string("a\tb"), std::string("a\x7f")}) {
		CHECK(FileNameMistake(name, XML) == "the filename has a control character, such as a line break");
	}
	CHECK(FileNameMistake("a\xff", XML) == "the filename is not valid UTF-8");
	CHECK(FileNameMistake(Times(255, "a"), XML) == "");
	CHECK(FileNameMistake(Times(256, "a"), XML) == "the filename has 256 characters; Jira takes at most 255");
	CHECK(FileNameMistake(Times(252, "a") + "😀b", XML) == "");
	CHECK(FileNameMistake(Times(252, "a") + "😀bc", XML) == "the filename has 256 characters; Jira takes at most 255");
}

TEST_CASE("the head of a part has room for 512 bytes", "[upload]") {
	// with text/plain, 508 bytes and the blank line were taken, and 509 were not
	const std::string head = "Content-Disposition: form-data; name=\"file\"; filename=\"\"\r\nContent-Type: text/plain";
	const auto left = 508 - head.size();
	const auto name = Times(left / 2, "ü") + (left % 2 ? "a" : "");
	CHECK(FileNameMistake(name, "text/plain") == "");
	CHECK(FileNameMistake(name + "a", "text/plain") ==
	      "the filename has " + std::to_string(left + 1) + " bytes in UTF-8; with its type, Jira takes " +
	          std::to_string(left) + ". Characters such as ü have two or more");
}

TEST_CASE("the type of a file", "[upload]") {
	CHECK(TypeOfFile("a.xml", true) == "text/xml");
	CHECK(TypeOfFile("a.XML", false) == "text/xml");
	CHECK(TypeOfFile("a.csv", true) == "text/csv");
	CHECK(TypeOfFile("a.json", true) == "application/json");
	CHECK(TypeOfFile("a.b.pdf", false) == "application/pdf");
	CHECK(TypeOfFile("a.edi", true) == "text/plain");
	CHECK(TypeOfFile("a.edi", false) == "application/octet-stream");
	CHECK(TypeOfFile("pdf", false) == "application/octet-stream");
	CHECK(TypeOfFile("", true) == "text/plain");
	CHECK(IsMediaType("application/vnd.ms-excel"));
	CHECK(IsMediaType("image/svg+xml"));
	for (std::string type : {"", "pdf", "/", "a/", "/b", "a/b/c", "a b/c", "text/plain; charset=utf-8", "a/b\r\nX: y", "a/\"b", "ä/b"}) {
		INFO(type);
		CHECK_FALSE(IsMediaType(type));
	}
}

TEST_CASE("the body of an upload", "[upload]") {
	const std::string bytes = std::string("a\0\xff\r\n--no", 9);
	const UploadBody body("ü.xml", XML, "zz9", Content(bytes));
	const auto expected = "--zz9\r\nContent-Disposition: form-data; name=\"file\"; filename=\"ü.xml\"\r\nContent-Type: text/xml\r\n\r\n" +
	                      bytes + "\r\n--zz9--\r\n";
	CHECK(body.Size() == expected.size());
	CHECK(body.ContentType() == "multipart/form-data; boundary=zz9");
	for (size_t step : {1, 2, 7, 64, 4096}) {
		CHECK(All(body, step) == expected);
	}
	char one;
	CHECK(body.Read(expected.size(), &one, 1) == 0);
	CHECK(body.Read(expected.size() + 5, &one, 1) == 0);
	CHECK(body.Read(3, &one, 1) == 1); // a repeat starts where it likes
	CHECK(one == 'z');

	CHECK(All(UploadBody("empty", XML, "zz9", Content("")), 100).find("\r\n\r\n\r\n--zz9--\r\n") != std::string::npos);
	CHECK_THROWS_AS(UploadBody("a\"b", XML, "zz9", Content("")), std::invalid_argument);
	CHECK_THROWS_AS(UploadBody("a", "x", "zz9", Content("")), std::invalid_argument);
	CHECK_THROWS_AS(UploadBody("a", XML, "z\r\n9", Content("")), std::invalid_argument);
	CHECK_THROWS_AS(UploadBody("a", XML, "", Content("")), std::invalid_argument);
}
