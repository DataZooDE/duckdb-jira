#include "jira_upload.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

#include "jira_error.hpp"
#include "jira_utf8.hpp"

namespace duckdb {
namespace jira {

namespace {

constexpr size_t MOST_NAME = 255; //!< characters
constexpr size_t MOST_HEAD = 512; //!< bytes of the head of a part, with the blank line behind it

const char *const CHANGED = "/\\<>:|?*\""; //!< Jira writes _ for each

std::string HeadOf(const std::string &name, const std::string &type) {
	return "Content-Disposition: form-data; name=\"file\"; filename=\"" + name + "\"\r\nContent-Type: " + type +
	       "\r\n\r\n";
}

bool IsToken(const std::string &text) {
	return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) {
		return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
		       (c != '\0' && std::strchr("!#$%&'*+-.^_`|~", c));
	});
}

} // namespace

std::string TypeOfFile(const std::string &name, bool is_text) {
	static const char *const KNOWN[][2] = {
	    {"xml", "text/xml"},
	    {"csv", "text/csv"},
	    {"txt", "text/plain"},
	    {"html", "text/html"},
	    {"json", "application/json"},
	    {"pdf", "application/pdf"},
	    {"zip", "application/zip"},
	    {"xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
	    {"docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
	    {"png", "image/png"},
	    {"jpg", "image/jpeg"},
	    {"jpeg", "image/jpeg"}};
	const auto dot = name.rfind('.');
	if (dot != std::string::npos) {
		auto extension = name.substr(dot + 1);
		for (auto &c : extension) {
			c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
		}
		for (auto &known : KNOWN) {
			if (extension == known[0]) {
				return known[1];
			}
		}
	}
	return is_text ? "text/plain" : "application/octet-stream";
}

bool IsMediaType(const std::string &type) {
	const auto slash = type.find('/');
	return slash != std::string::npos && IsToken(type.substr(0, slash)) && IsToken(type.substr(slash + 1));
}

std::string FileNameMistake(const std::string &name, const std::string &type) {
	if (name.empty()) {
		return "the filename is empty";
	}
	size_t units = 0; // of UTF-16, as Java counts
	for (size_t pos = 0; pos < name.size();) {
		uint32_t c;
		if (!NextCodePoint(name, pos, c)) {
			return "the filename is not valid UTF-8";
		}
		if (c < 0x20 || (c >= 0x7f && c < 0xa0)) {
			return "the filename has a control character, such as a line break";
		}
		units += c > 0xffff ? 2 : 1;
	}
	if (units > MOST_NAME) {
		return "the filename has " + std::to_string(units) + " characters; Jira takes at most " +
		       std::to_string(MOST_NAME);
	}
	auto stored = name;
	for (auto &c : stored) {
		c = std::strchr(CHANGED, c) ? '_' : c;
	}
	if (stored != name) {
		return "Jira would store " + Shown(name) + " as " + Shown(stored) +
		       ". For a path use parse_filename(filename), else replace the character, for example replace(number, "
		       "'/', '-')";
	}
	const auto others = HeadOf("", type).size();
	if (others + name.size() > MOST_HEAD) {
		return "the filename has " + std::to_string(name.size()) + " bytes in UTF-8; with its type, Jira takes " +
		       std::to_string(MOST_HEAD - std::min(others, MOST_HEAD)) + ". Characters such as ü have two or more";
	}
	return std::string();
}

UploadBody::UploadBody(const std::string &name, const std::string &type, const std::string &boundary_p,
                       std::shared_ptr<const FileContent> content_p)
    : boundary(boundary_p), content(std::move(content_p)) {
	const bool usable = !boundary.empty() && boundary.size() <= 70 &&
	                    std::all_of(boundary.begin(), boundary.end(), [](char c) {
		                    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
		                           c == '-' || c == '_';
	                    });
	if (!usable || !IsMediaType(type) || !FileNameMistake(name, type).empty()) {
		throw std::invalid_argument("jira: a file whose name, type or boundary cannot be sent");
	}
	head = "--" + boundary + "\r\n" + HeadOf(name, type);
	tail = "\r\n--" + boundary + "--\r\n";
}

uint64_t UploadBody::Size() const {
	return uint64_t(head.size()) + content->bytes.size() + tail.size();
}

size_t UploadBody::Read(uint64_t offset, char *data, size_t size) const {
	size_t written = 0;
	for (auto part : {&head, &content->bytes, &tail}) {
		if (offset >= part->size()) {
			offset -= part->size();
			continue;
		}
		const auto n = std::min<size_t>(size - written, part->size() - static_cast<size_t>(offset));
		std::memcpy(data + written, part->data() + offset, n);
		written += n;
		offset = 0;
		if (written == size) {
			break;
		}
	}
	return written;
}

std::string UploadBody::ContentType() const {
	return "multipart/form-data; boundary=" + boundary;
}

} // namespace jira
} // namespace duckdb
