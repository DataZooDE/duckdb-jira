// A file on its way to Jira: what its name and type may be, and the body that carries it (docs/design/attachments.md,
// T-5). No DuckDB, no sockets.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace duckdb {
namespace jira {

//! Bytes and what the user wrote them as.
struct FileContent {
	std::string bytes;
	bool is_text = false;
};

//! The type that a file gets if the user names none: by its extension, else by what was written.
std::string TypeOfFile(const std::string &name, bool is_text);
//! "type/subtype" in the characters of RFC 7230, so that nothing else gets into the head of the part.
bool IsMediaType(const std::string &type);
//! Why Jira would refuse a file of this name, or store it under another one; empty if it would not. `type`: a media
//! type.
std::string FileNameMistake(const std::string &name, const std::string &type);

//! The body of an upload of one file. The content is not copied. Reads by offset, so that a repeat can start again.
class UploadBody {
public:
	//! `boundary`: random, as a line of the content that has it would end the file. Throws std::invalid_argument for a
	//! name or type that has a mistake.
	UploadBody(const std::string &name, const std::string &type, const std::string &boundary,
	           std::shared_ptr<const FileContent> content);

	uint64_t Size() const;
	//! How many bytes were written to `data`; 0 at the end.
	size_t Read(uint64_t offset, char *data, size_t size) const;
	std::string ContentType() const;

private:
	std::string head, tail, boundary;
	std::shared_ptr<const FileContent> content;
};

} // namespace jira
} // namespace duckdb
