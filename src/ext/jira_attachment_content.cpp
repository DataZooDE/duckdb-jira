// jira_attachment_content(catalog, issue or [issues], filename := pattern, ids := [...]): the files of issues with
// their bytes. Asked by issue, as a file does not say its own (J-196): so PROJECTS holds and issue_key is known. The
// issues bring their lists first, then each file is a range of its own, so that no more are held than requests are out.
#include "jira_attachments.hpp"
#include "jira_register.hpp"

#include "jira_decode.hpp"
#include "jira_error.hpp"
#include "jira_expression.hpp"
#include "jira_issue_fetch.hpp"
#include "jira_issue_scan.hpp"
#include "jira_json.hpp"
#include "jira_utf8.hpp"

#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/scalar/string_common.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb_compat.hpp"

#include <unordered_map>
#include <unordered_set>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

namespace http = datazoo::http;

std::vector<yyjson_val *> ReadFiles(yyjson_val *fields, const string &issue_id, const string &issue_key,
                                    const string &project_key, const string &way_on) {
	const auto fail = [&](const string &what) {
		throw IOException("Jira's attachments of issue " + issue_id + " " + what);
	};
	const auto list = JsonMember(fields, "attachment");
	// missing is not empty: a field configuration may hide the field in one project
	if (!list || yyjson_is_null(list)) {
		throw IOException("Jira's issue " + issue_key +
		                  " came without its list of attachments (the field may be hidden in project " + project_key +
		                  ")" + way_on);
	}
	if (!yyjson_is_arr(list)) {
		fail("came without a list, so some could be missing");
	}
	std::vector<yyjson_val *> out;
	std::unordered_set<string> known;
	size_t i, n;
	yyjson_val *file;
	yyjson_arr_foreach(list, i, n, file) {
		const auto id = JsonText(file, "id");
		uint64_t number;
		if (!ParseIssueId(id, number)) { // their ids look the same
			fail("came with one that has no usable id");
		}
		if (!known.insert(id).second) {
			fail("came with " + id + " twice, so another could be missing");
		}
		out.push_back(file);
	}
	return out;
}

namespace {

using http::PageSource;
using http::PageStep;

const char *const NAME = "jira_attachment_content";

constexpr size_t ISSUES_AT_A_TIME = 100;
//! A refusal is longer than a small file, and has to arrive all the same.
constexpr size_t ROOM_FOR_A_REFUSAL = 64 * 1024;
constexpr int64_t MOST_BYTES = 4294967295; // what a BLOB holds

enum : idx_t { ID, ISSUE_ID, ISSUE_KEY, PROJECT_KEY, FILENAME, MIME_TYPE, SIZE, AUTHOR, CREATED, CONTENT, COLUMNS };

const vector<string> &Names() {
	static const vector<string> names {"id",        "issue_id", "issue_key", "project_key", "filename",
	                                   "mime_type", "size",     "author",    "created",     "content"};
	return names;
}

vector<LogicalType> Types() {
	const auto text = LogicalType::VARCHAR;
	return {text,
	        text,
	        text,
	        text,
	        text,
	        text,
	        LogicalType::BIGINT,
	        TypeOf(FieldKind::USER, RichText::TEXT),
	        TypeOf(FieldKind::TIMESTAMP, RichText::TEXT),
	        LogicalType::BLOB};
}

[[noreturn]] void Refuse(const string &text) {
	throw BinderException(string(NAME) + ": " + text);
}

//! A file's name, which whoever attached it chose, as it may stand in an error text: without control characters and
//! those that turn the text around, and cut short.
string Shown(const string &name) {
	string out;
	size_t at = 0, kept = 0;
	while (at < name.size()) {
		const auto from = at;
		uint32_t code;
		if (!NextCodePoint(name, at, code)) {
			break;
		}
		const bool control = code < 0x20 || (code >= 0x7f && code <= 0x9f) || (code >= 0x2028 && code <= 0x202e) ||
		                     (code >= 0x2066 && code <= 0x2069);
		if (control) {
			continue;
		}
		if (kept++ == 100) {
			return "'" + out + "...'";
		}
		out += name.substr(from, at - from);
	}
	return "'" + out + "'";
}

struct File {
	vector<Value> values; //!< the columns but content
	string id, issue_id, issue_key, filename;
	int64_t size = 0;

	string Text() const {
		return Shown(filename) + " (attachment " + id + " of " + issue_key + ")";
	}
};

// ------------------------------------------------------------------ bind

struct ContentBind : public TableFunctionData {
	Attached attached;
	vector<string> issues; //!< keys and ids as given, each once
	bool with_pattern = false, with_ids = false;
	string pattern;
	vector<string> ids;
	//! Parts of the WHERE that say nothing about the bytes, each column in them as its place in Types(). DuckDB checks
	//! them again.
	vector<unique_ptr<Expression>> filters;
};

//! Each once.
vector<string> Texts(const Value &list, const char *null_in_it) {
	vector<string> out;
	std::unordered_set<string> known;
	for (auto &value : ListValue::GetChildren(list)) {
		if (value.IsNull()) {
			Refuse(null_in_it);
		}
		auto text = value.ToString();
		if (known.insert(text).second) {
			out.push_back(std::move(text));
		}
	}
	return out;
}

unique_ptr<FunctionData> Bind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                              duckdb_compat::BindNames &names) {
	if (input.inputs[0].IsNull()) {
		Refuse("the catalog is NULL");
	}
	auto &issues = input.inputs[1];
	if (issues.IsNull()) {
		Refuse("issue is NULL: did the lookup find nothing? Use coalesce(..., []) for no rows");
	}
	auto bind = make_uniq<ContentBind>();
	bind->attached = AttachedAs(context, input.inputs[0].ToString());
	bind->issues =
	    Texts(issues.type().id() == LogicalTypeId::LIST ? issues : Value::LIST(LogicalType::VARCHAR, {issues}),
		      "the list of issues holds a NULL");
	if (const auto pattern = duckdb_compat::FindNamedParameter(input.named_parameters, "filename")) {
		if (pattern->IsNull()) {
			Refuse("filename is NULL; leave it out to read all files");
		}
		bind->with_pattern = true;
		bind->pattern = pattern->ToString();
	}
	if (const auto ids = duckdb_compat::FindNamedParameter(input.named_parameters, "ids")) {
		if (ids->IsNull()) {
			Refuse("ids is NULL: did the lookup in attachments find nothing? Use coalesce(..., []) for no rows");
		}
		bind->with_ids = true;
		bind->ids = Texts(*ids, "the list of ids holds a NULL");
	}
	types = Types();
	duckdb_compat::AssignBindNames(names, std::vector<std::string>(Names().begin(), Names().end()));
	return std::move(bind);
}

// ------------------------------------------------------------------ the WHERE clause

//! Puts the place of its column into each reference. False: the filter reads the bytes, or something else.
bool OverColumns(unique_ptr<Expression> &e, const LogicalGet &get) {
	if (e->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		const auto &binding = shape::Binding(e->Cast<BoundColumnRefExpression>(), 0);
		const auto place = shape::Number(binding.column_index);
		auto &ids = get.GetColumnIds();
		if (!(binding.table_index == get.table_index) || place >= ids.size() || ids[place].IsVirtualColumn() ||
		    ids[place].HasChildren() || ids[place].GetPrimaryIndex() >= CONTENT) {
			return false;
		}
		const auto column = ids[place].GetPrimaryIndex();
		e = make_uniq<BoundReferenceExpression>(duckdb_compat::ReturnType(*e), column);
		return true;
	}
	bool fits = true;
	ExpressionIterator::EnumerateChildren(
	    *e, [&](unique_ptr<Expression> &child) { fits = fits && OverColumns(child, get); });
	return fits;
}

void PushFilters(ClientContext &, LogicalGet &get, FunctionData *bind_data, vector<unique_ptr<Expression>> &filters) {
	auto &bind = bind_data->Cast<ContentBind>();
	bind.filters.clear(); // DuckDB can hand over the same ones again
	for (auto &filter : filters) {
		auto copy = filter->Copy();
		// a volatile one, as with random(), would be decided twice
		if (!copy->IsVolatile() && OverColumns(copy, get)) {
			bind.filters.push_back(std::move(copy));
		}
	}
}

void PutValues(unique_ptr<Expression> &e, const vector<Value> &values) {
	if (e->GetExpressionClass() == ExpressionClass::BOUND_REF) {
		e = make_uniq<BoundConstantExpression>(
		    values[duckdb_compat::ReferenceIndex(e->Cast<BoundReferenceExpression>())]);
		return;
	}
	ExpressionIterator::EnumerateChildren(*e, [&](unique_ptr<Expression> &child) { PutValues(child, values); });
}

//! False: DuckDB would drop the row whatever its bytes are.
bool Passes(ClientContext &context, const ContentBind &bind, const File &file) {
	for (auto &filter : bind.filters) {
		auto copy = filter->Copy();
		PutValues(copy, file.values);
		Value holds;
		// what fails here is left to DuckDB, which says why
		if (copy->IsFoldable() && ExpressionExecutor::TryEvaluateScalar(context, *copy, holds) &&
		    (holds.IsNull() || !BooleanValue::Get(holds.DefaultCastAs(LogicalType::BOOLEAN)))) {
			return false;
		}
	}
	return true;
}

// ------------------------------------------------------------------ the list

struct Issue {
	string id, key, project_id;
	vector<File> files;
};

//! Reads the issues that were named, with their files.
class Lister {
public:
	Lister(ClientContext &context, shared_ptr<Site> site_p) : context(context), site(std::move(site_p)), proof(site) {
	}

	//! Those of these that Jira has, each once, in no order.
	void Read(std::vector<std::string> names, vector<Issue> &out) {
		// a Fetching of its own: a second question about an issue brings it again
		auto fetching = make_shared_ptr<Fetching>(site, ProjectScope(), Asked::KEYS);
		fetching->fields = {"project", "attachment"};
		IssueFetch fetch(fetching, std::move(names));
		while (!fetch.IsDone()) {
			const auto request = fetch.Next();
			auto outcome = site->Try(context, request, GiveUpHeavyBlocks);
			if (!outcome.attempt.Answered()) {
				if (fetch.Failed(outcome)) {
					continue; // half as many at a time
				}
				site->NoAnswer(request, outcome);
			}
			FetchedPage page;
			if (!fetch.Accept(outcome.attempt.response, proof, page)) {
				continue;
			}
			for (auto found : page.issues) {
				out.push_back(ReadIssue(found));
			}
		}
	}

	//! Before anything is said about what did not come.
	void Prove() {
		if (proof.IsOpen()) {
			auto answer = site->Ask(context, site->Api().Myself());
			proof.Settle(answer);
		}
	}

private:
	Issue ReadIssue(yyjson_val *found) {
		const auto fields = JsonMember(found, "fields");
		const auto project = JsonMember(fields, "project");
		Issue issue {JsonText(found, "id"), JsonText(found, "key"), JsonText(project, "id"), {}};
		const auto project_key = JsonText(project, "key");
		if (project_key.empty() || issue.project_id.empty()) {
			throw IOException("Jira's issue/bulkfetch: issue " + issue.id + " came without its project");
		}
		const auto types = Types();
		DataChunk chunk;
		chunk.Initialize(Allocator::Get(context), vector<LogicalType>(types.begin(), types.begin() + CONTENT));
		for (auto value : ReadFiles(fields, issue.id, issue.key, project_key, "")) {
			chunk.Reset();
			File file;
			file.id = JsonText(value, "id");
			file.issue_id = issue.id;
			file.issue_key = issue.key;
			const auto name = JsonMember(value, "filename"), size = JsonMember(value, "size");
			if (!yyjson_is_str(name) || !yyjson_is_uint(size) || yyjson_get_uint(size) > uint64_t(INT64_MAX)) {
				throw IOException("Jira's attachments of issue " + issue.id + " came with " + file.id +
				                  " without a usable name or size");
			}
			file.filename = JsonText(name);
			file.size = static_cast<int64_t>(yyjson_get_uint(size));
			const auto decode = [&](idx_t column, const char *member, FieldKind kind) {
				const auto part = JsonMember(value, member);
				if (!DecodeField(part, kind, RichText::TEXT, chunk.data[column], 0)) {
					RecordConversionFailure(context, "attachments", Names()[column], file.id, part, types[column]);
				}
				return chunk.data[column].GetValue(0);
			};
			file.values = {Value(file.id),
			               Value(issue.id),
			               Value(issue.key),
			               Value(project_key),
			               Value(file.filename),
			               decode(MIME_TYPE, "mimeType", FieldKind::TEXT),
			               Value::BIGINT(file.size),
			               decode(AUTHOR, "author", FieldKind::USER),
			               decode(CREATED, "created", FieldKind::TIMESTAMP)};
			issue.files.push_back(std::move(file));
		}
		return issue;
	}

	ClientContext &context;
	const shared_ptr<Site> site;
	LoginProof proof;
};

string Lower(const string &text) {
	string out(LowerLength(text.c_str(), text.size()), '\0');
	if (!out.empty()) {
		LowerCase(text.c_str(), text.size(), &out[0]);
	}
	return out;
}

//! A glob without regard to case, or the name as it is, which may hold what a glob reads otherwise.
bool NameFits(const string &name, const string &lower_pattern) {
	const auto lower = Lower(name);
	return lower == lower_pattern ||
	       Glob(lower.c_str(), lower.size(), lower_pattern.c_str(), lower_pattern.size(), true);
}

//! The files that the call names, in the order of its issues. Errors before any file is asked for.
vector<File> ListFiles(ClientContext &context, const shared_ptr<Site> &site, const ContentBind &bind) {
	const auto unknown = [&](const string &name) {
		Refuse("issue '" + name + "' does not exist, or secret '" + site->Login().secret_name + "' may not see it");
	};
	vector<string> askable;
	for (auto &name : bind.issues) {
		uint64_t number;
		if (!ParseIssueId(name, number) && !IsIssueKey(name)) {
			unknown(name); // no issue has such a text
		}
		askable.push_back(name);
	}

	Lister lister(context, site);
	vector<Issue> found;
	for (size_t start = 0; start < askable.size(); start += ISSUES_AT_A_TIME) {
		const auto end = MinValue<size_t>(askable.size(), start + ISSUES_AT_A_TIME);
		lister.Read(std::vector<std::string>(askable.begin() + start, askable.begin() + end), found);
	}
	std::unordered_map<string, size_t> by_name; // id and key
	const auto index = [&](size_t from) {
		for (auto i = from; i < found.size(); i++) {
			by_name.emplace(found[i].id, i);
			by_name.emplace(found[i].key, i);
		}
	};
	index(0);
	vector<size_t> wanted;
	std::unordered_set<string> taken; // two names can lead to one issue
	const string *missing = nullptr;
	for (auto &name : askable) {
		auto at = by_name.find(StringUtil::Upper(name));
		size_t place;
		if (at != by_name.end()) {
			place = at->second;
		} else { // a moved issue answers to its old key: alone, nobody can mistake it
			const auto before = found.size();
			lister.Read({name}, found);
			if (found.size() == before) {
				missing = &name;
				break;
			}
			place = before;
			index(before);
		}
		if (taken.insert(found[place].id).second) {
			wanted.push_back(place);
		}
	}
	lister.Prove();
	if (missing) {
		unknown(*missing);
	}

	auto &scope = bind.attached.options.projects;
	std::unordered_set<string> ids;
	for (auto place : wanted) {
		auto &issue = found[place];
		if (IsLimited(scope) && !scope.Allows(issue.project_id)) {
			string list;
			for (auto &project : scope.keys) {
				list += (list.empty() ? "'" : ", '") + project + "'";
			}
			Refuse("this catalog is attached with PROJECTS [" + list + "], and " + issue.key + " is not in them");
		}
		for (auto &file : issue.files) {
			ids.insert(file.id);
		}
	}
	for (auto &id : bind.ids) {
		if (!ids.count(id)) {
			Refuse("no attachment " + id + " in the issues given: it was deleted, or belongs to another issue");
		}
	}

	const std::unordered_set<string> named(bind.ids.begin(), bind.ids.end());
	const auto pattern = Lower(bind.pattern);
	vector<File> files;
	for (auto place : wanted) {
		for (auto &file : found[place].files) {
			if ((!bind.with_ids || named.count(file.id)) && (!bind.with_pattern || NameFits(file.filename, pattern)) &&
			    Passes(context, bind, file)) {
				files.push_back(std::move(file));
			}
		}
	}
	return files;
}

//! Before the first file is asked for. The largest is named, so that one SET reads them all.
void CheckSizes(ClientContext &context, const vector<File> &files) {
	const File *largest = nullptr;
	for (auto &file : files) {
		if (!largest || file.size > largest->size) {
			largest = &file;
		}
	}
	Value setting;
	duckdb_compat::TryGetContextSetting(context, "jira_max_attachment_bytes", setting);
	const auto most = setting.GetValue<int64_t>(); // validated when set
	if (!largest || largest->size <= most) {
		return;
	}
	const auto size = std::to_string(largest->size);
	if (largest->size > MOST_BYTES) {
		throw InvalidInputException(string(NAME) + ": " + largest->Text() + " has " + size +
		                            " bytes, and a value of DuckDB holds at most " + std::to_string(MOST_BYTES) +
		                            ": download it in Jira");
	}
	throw InvalidInputException(string(NAME) + ": " + largest->Text() + " has " + size +
	                            " bytes, more than jira_max_attachment_bytes (" + std::to_string(most) +
	                            "): SET jira_max_attachment_bytes = " + size + " to read it");
}

// ------------------------------------------------------------------ the scan

//! The rows, and which of their columns are read.
struct Listed {
	shared_ptr<Site> site;
	vector<File> files;
	vector<idx_t> columns;
	shared_ptr<Fetching> projects; //!< with PROJECTS: for a second look at an issue

	void Put(const File &file, const string *content, DataChunk &output, idx_t row) const {
		for (idx_t i = 0; i < columns.size(); i++) {
			auto &vector = output.data[i];
			if (columns[i] == CONTENT) {
				duckdb_compat::FlatData<string_t>(vector)[row] =
				    StringVector::AddStringOrBlob(vector, content->data(), content->size());
			} else {
				vector.SetValue(row, columns[i] < CONTENT ? file.values[columns[i]] : Value(vector.GetType()));
			}
		}
	}
};

//! One file: its bytes; then, with PROJECTS, a look whether its issue is still in them; at last the proof of the login,
//! if an answer lacked it. A refusal is judged after /myself, as Jira refuses a wrong login like a missing right.
class Download : public PageSource {
public:
	Download(shared_ptr<Listed> scan_p, const File &file) : scan(std::move(scan_p)), file(file), proof(scan->site) {
	}

	Request Next() override {
		if (step == Step::BYTES) {
			request = scan->site->Api().AttachmentContent(file.id);
			request.max_body_bytes = MaxValue<size_t>(static_cast<size_t>(file.size), ROOM_FOR_A_REFUSAL);
		} else if (step == Step::ISSUE) {
			request = look->Next();
		} else {
			request = scan->site->Api().Myself();
		}
		return request;
	}

	PageStep Accept(Response &answer) override {
		if (step == Step::BYTES) {
			AcceptBytes(answer);
		} else if (step == Step::ISSUE) {
			FetchedPage page;
			if (!look->Accept(answer, proof, page)) {
				return PageStep::SMALLER_PAGE;
			}
			shown = shown || !page.issues.empty();
			step = look->IsDone() ? Step::PROOF : Step::ISSUE;
		} else {
			proof.Settle(answer);
			if (refused) {
				Explain();
			}
			return PageStep::DONE;
		}
		if (step == Step::PROOF && !refused && !proof.IsOpen()) {
			return PageStep::DONE;
		}
		return PageStep::MORE;
	}

	PageStep Failed(const Outcome &outcome) override {
		if (step == Step::BYTES && outcome.attempt.failure == http::Failure::TOO_LARGE) {
			Fail(" is longer than the " + std::to_string(file.size) +
			     " bytes that its list says. Run the statement again");
		}
		if (step == Step::ISSUE && look->Failed(outcome)) {
			return PageStep::SMALLER_PAGE;
		}
		scan->site->NoAnswer(request, outcome);
	}

	void Decode(DataChunk &output) override {
		// nothing before the last answer: a row that was handed out cannot be taken back
		const bool ready = step == Step::PROOF && !proof.IsOpen() && !refused && !done && shown;
		if (!ready) {
			duckdb_compat::SetChildCardinality(output, 0);
			return;
		}
		scan->Put(file, &bytes, output, 0);
		duckdb_compat::SetChildCardinality(output, 1);
		done = true;
		string().swap(bytes);
	}

private:
	enum class Step { BYTES, ISSUE, PROOF };

	[[noreturn]] void Fail(const string &what) const {
		throw IOException(string(NAME) + ": " + file.Text() + what);
	}

	void AcceptBytes(Response &answer) {
		if (answer.status == 404 || answer.status == 403) {
			refused.reset(new Response(std::move(answer)));
			asked = request;
			proof.Look(*refused);
			step = Step::PROOF;
			return;
		}
		if (answer.status < 200 || answer.status >= 300) {
			scan->site->CheckAnswer(request, answer);
		}
		scan->site->CheckAnswer(answer); // its headers only: the body is the file, whatever it looks like
		if (answer.body.size() != static_cast<size_t>(file.size)) {
			Fail(" came with " + std::to_string(answer.body.size()) + " bytes, but its list says " +
			     std::to_string(file.size) + ". Run the statement again");
		}
		proof.Look(answer);
		bytes = std::move(answer.body);
		if (scan->projects) {
			look.reset(new IssueFetch(scan->projects, {file.issue_id}));
			step = Step::ISSUE;
		} else {
			shown = true;
			step = Step::PROOF;
		}
	}

	void Explain() {
		if (refused->status == 404) {
			Fail(" is not there any more: it was deleted, or its issue can no longer be seen. Run the statement again");
		}
		scan->site->CheckAnswer(asked, *refused);
	}

	const shared_ptr<Listed> scan;
	const File &file;
	LoginProof proof;
	Step step = Step::BYTES;
	Request request, asked;
	std::unique_ptr<Response> refused;
	std::unique_ptr<IssueFetch> look;
	string bytes;
	bool shown = false, done = false;
};

struct ContentState : public GlobalTableFunctionState {
	shared_ptr<Listed> listed;
	unique_ptr<http::PagedScan> pages; //!< null: the bytes are not read
	idx_t next = 0;                    //!< without pages
	idx_t MaxThreads() const override {
		return pages ? pages->MaxThreads() : 1;
	}
};

struct ContentLocal : public LocalTableFunctionState {
	http::PagedScan::Local pages;
};

unique_ptr<GlobalTableFunctionState> InitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind = input.bind_data->Cast<ContentBind>();
	auto state = make_uniq<ContentState>();
	auto listed = make_shared_ptr<Listed>();
	listed->site = PresentSite(context, *bind.attached.site); // the statement can be an old, prepared one
	auto &site = *listed->site;
	for (auto &index : input.column_indexes) {
		listed->columns.push_back(index.IsVirtualColumn() ? COLUMNS : index.GetPrimaryIndex());
	}
	const bool bytes = std::count(listed->columns.begin(), listed->columns.end(), CONTENT) > 0;
	state->listed = listed;
	if (bind.issues.empty() && bind.ids.empty()) {
		return std::move(state);
	}
	site.Me(context); // LoginProof compares with it
	listed->files = ListFiles(context, listed->site, bind);
	if (!bytes || listed->files.empty()) {
		return std::move(state);
	}
	CheckSizes(context, listed->files);
	auto &scope = bind.attached.options.projects;
	if (IsLimited(scope)) {
		listed->projects = make_shared_ptr<Fetching>(listed->site, scope, Asked::IDS);
		listed->projects->fields = {"project"};
	}
	auto options = site.ScanOptions(context);
	options.ranges = listed->files.size();
	// every download under way holds its file, and twice while it is copied, whatever room DuckDB has: fewer of them
	// then
	int64_t largest = 1;
	for (auto &file : listed->files) {
		largest = MaxValue(largest, file.size);
	}
	const auto room = BufferManager::GetBufferManager(context).GetMaxMemory() / (2 * static_cast<idx_t>(largest));
	options.streams = MaxValue<size_t>(1, MinValue<size_t>(options.streams, room));
	options.open = [listed](size_t range) {
		return std::unique_ptr<PageSource>(new Download(listed, listed->files[range]));
	};
	options.expected_page_bytes = static_cast<size_t>(largest);
	state->pages = make_uniq<http::PagedScan>(context, std::move(options), "Jira cannot be reached");
	return std::move(state);
}

unique_ptr<LocalTableFunctionState> InitLocal(ExecutionContext &, TableFunctionInitInput &,
                                              GlobalTableFunctionState *) {
	return make_uniq<ContentLocal>();
}

void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<ContentState>();
	if (state.pages) {
		state.pages->Read(context, input, input.local_state->Cast<ContentLocal>().pages, output);
		return;
	}
	idx_t count = 0;
	auto &listed = *state.listed;
	for (; state.next < listed.files.size() && count < STANDARD_VECTOR_SIZE; state.next++, count++) {
		listed.Put(listed.files[state.next], nullptr, output, count);
	}
	duckdb_compat::SetChildCardinality(output, count);
}

OperatorPartitionData Partition(ClientContext &, TableFunctionGetPartitionInput &input) {
	return http::PagedScan::Partition(input.local_state->Cast<ContentLocal>().pages);
}

InsertionOrderPreservingMap<string> ToString(TableFunctionToStringInput &input) {
	auto &bind = input.bind_data->Cast<ContentBind>();
	InsertionOrderPreservingMap<string> out;
	const auto count = bind.issues.size();
	out["Reads"] = "the lists of attachments of " + std::to_string(count) + (count == 1 ? " issue" : " issues") +
	               ", then each file that passes, if content is read";
	return out;
}

} // namespace

void RegisterAttachmentContent(ExtensionLoader &loader) {
	TableFunctionSet set(duckdb_compat::FunctionName(NAME));
	for (auto &issues : vector<LogicalType> {LogicalType::VARCHAR, LogicalType::LIST(LogicalType::VARCHAR)}) {
		TableFunction function(duckdb_compat::FunctionName(NAME), {LogicalType::VARCHAR, issues}, Scan, Bind,
		                       InitGlobal, InitLocal);
		duckdb_compat::AddNamedParameter(function, "filename", LogicalType::VARCHAR);
		duckdb_compat::AddNamedParameter(function, "ids", LogicalType::LIST(LogicalType::VARCHAR));
		duckdb_compat::NameParameters(function, {"catalog", "issue"});
		function.projection_pushdown = true;
		function.pushdown_complex_filter = PushFilters;
		function.to_string = ToString;
		function.get_partition_data = Partition; // the order of the issues given
		RefuseCopies(function);
		set.AddFunction(function);
	}
	CreateTableFunctionInfo info(set);
	FunctionDescription description;
	description.parameter_names = {"catalog", "issue"};
	description.description =
	    "The files of one issue or of a list of issues, given by key or id, with their bytes in content. filename: a "
	    "glob without regard to case, or the exact name; ids: these files only. Columns as the table attachments.";
	description.examples = {"SELECT filename, content FROM jira_attachment_content('j', 'SUP-7', filename := '*.xml')"};
	description.categories = {"jira"};
	info.descriptions.push_back(std::move(description));
	loader.RegisterFunction(std::move(info));
}

} // namespace jira
} // namespace duckdb
