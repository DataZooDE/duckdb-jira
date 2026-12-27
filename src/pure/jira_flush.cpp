#include "jira_flush.hpp"

#include <algorithm>
#include <cstdlib>
#include <set>
#include <utility>

#include "jira_adf.hpp"
#include "jira_answers.hpp"
#include "jira_bulk_create.hpp"
#include "jira_encode.hpp"
#include "jira_error.hpp"
#include "jira_json.hpp"
#include "jira_links.hpp"
#include "jira_transitions.hpp"
#include "jira_verify.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

const char *OpName(ChangeOp op) {
	switch (op) {
	case ChangeOp::UPDATE:
		return "update";
	case ChangeOp::TRANSITION:
		return "transition";
	case ChangeOp::DELETE:
		return "delete";
	default:
		return "insert"; // the table tells an issue from a comment
	}
}

const char *StatusName(ChangeStatus status) {
	switch (status) {
	case ChangeStatus::APPLIED:
		return "applied";
	case ChangeStatus::REJECTED:
		return "rejected";
	case ChangeStatus::UNKNOWN:
		return "unknown";
	case ChangeStatus::SKIPPED:
		return "skipped";
	default:
		return "";
	}
}

const char *VerificationName(Verification checked) {
	switch (checked) {
	case Verification::MATCHED:
		return "matched";
	case Verification::DIFFERENT:
		return "different";
	case Verification::UNVERIFIABLE:
		return "unverifiable";
	default:
		return "";
	}
}

namespace {

const size_t MAX_ISSUES = 100;   //!< of one bulkfetch
const int MAX_PAGES = 50;        //!< of one search for what was lost
const int MAX_ROUNDS = 100;      //!< of such searches, for a clock that stands still
const Millis LONGEST_NAP = 5000; //!< between two of them
const char *const NOT_SENT = "not sent: ";
const char *const SEE = ". See jira_last_commit()";
const char *const NO_ROLLBACK = " (Jira has no rollback)";
const int MAX_UNCOUNTED = 2; //!< rounds of one change that only a new token made necessary

std::string Write(yyjson_val *value) {
	size_t size = 0;
	std::unique_ptr<char, void (*)(void *)> written(yyjson_val_write(value, 0, &size), std::free);
	return written ? std::string(written.get(), size) : std::string("null");
}

//! {"<name>": "<text>"}
std::string Object(const char *name, const std::string &text) {
	std::unique_ptr<yyjson_mut_doc, void (*)(yyjson_mut_doc *)> doc(yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free);
	auto root = yyjson_mut_obj(doc.get());
	yyjson_mut_doc_set_root(doc.get(), root);
	yyjson_mut_obj_add_strn(doc.get(), root, name, text.data(), text.size());
	size_t size = 0;
	std::unique_ptr<char, void (*)(void *)> written(yyjson_mut_write(doc.get(), 0, &size), std::free);
	return written ? std::string(written.get(), size) : std::string("null");
}

std::string Quoted(const std::string &text) {
	std::unique_ptr<yyjson_mut_doc, void (*)(yyjson_mut_doc *)> doc(yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free);
	yyjson_mut_doc_set_root(doc.get(), yyjson_mut_strn(doc.get(), text.data(), text.size()));
	size_t size = 0;
	std::unique_ptr<char, void (*)(void *)> written(yyjson_mut_write(doc.get(), 0, &size), std::free);
	return written ? std::string(written.get(), size) : std::string("null");
}

//! Two documents of which one can stand for the other. Without formatting only their text counts: Jira stores no text
//! as nothing or as an empty document (J-131).
bool SameText(const std::string &a, const std::string &b) {
	if (a == b) {
		return true;
	}
	if (SameJson(a, b)) {
		return true;
	}
	const auto one = ReadJson(a), other = ReadJson(b);
	const auto text_of = [](yyjson_val *value, const std::string &json, std::string &text) {
		return yyjson_is_null(value) || AdfToText(json, text);
	};
	std::string text_a, text_b;
	return JsonRoot(one) && JsonRoot(other) && IsPlainText(a) && IsPlainText(b) && text_of(JsonRoot(one), a, text_a) &&
	       text_of(JsonRoot(other), b, text_b) && text_a == text_b;
}

//! Our texts end without a full stop, Jira's often with one.
std::string WithoutStop(std::string text) {
	while (!text.empty() && (text.back() == '.' || text.back() == ' ' || text.back() == '\n')) {
		text.pop_back();
	}
	return text;
}

std::string WithoutPrefix(const std::string &text) {
	const std::string prefix = NOT_SENT;
	return text.compare(0, prefix.size(), prefix) == 0 ? text.substr(prefix.size()) : text;
}

std::string Were(size_t n) {
	return std::to_string(n) + (n == 1 ? " was " : " were ");
}

std::string Applied(size_t n) {
	return Were(n) + (n == 1 ? "applied and stays applied" : "applied and stay applied");
}

std::string Listed(const std::vector<std::string> &parts) {
	std::string out;
	for (size_t i = 0; i < parts.size(); i++) {
		out += (i == 0 ? "" : i + 1 == parts.size() ? " and " : ", ") + parts[i];
	}
	return out;
}

std::string KeyOf(const StagedChange &c) {
	return c.key.empty() ? "issue " + c.issue_id : c.key;
}

std::string Name(const StagedChange &c) {
	switch (c.op) {
	case ChangeOp::INSERT:
		return "insert of row " + std::to_string(c.seq) + " (" + Shown(c.summary) + ")";
	case ChangeOp::UPDATE:
		return "update of " + KeyOf(c);
	case ChangeOp::TRANSITION:
		return "transition of " + KeyOf(c);
	case ChangeOp::DELETE:
		return "delete of " + KeyOf(c);
	case ChangeOp::COMMENT:
		return "comment on " + KeyOf(c);
	case ChangeOp::WORKLOG:
		return "worklog on " + KeyOf(c);
	case ChangeOp::UPLOAD:
		return "upload of " + Shown(c.filename) + " to " + KeyOf(c);
	default:
		return "link of " + KeyOf(c);
	}
}

FieldLabels LabelsOf(const StagedChange &c) {
	FieldLabels labels;
	for (auto &field : c.fields) {
		labels[field.id] = field.label.empty() ? field.id : field.label;
	}
	return labels;
}

bool IsText(const SentField &field) {
	return field.kind == FieldKind::RICH_TEXT;
}

//! What was read of the issue right before must still be so when this is sent.
bool MustLook(const StagedChange &c) {
	// a comment or file: its issue may have moved to where customers see it; a link: whether it is there already; a
	// file: which ones are there before it
	return c.op == ChangeOp::DELETE || c.op == ChangeOp::TRANSITION || c.op == ChangeOp::COMMENT ||
	       c.op == ChangeOp::LINK || c.op == ChangeOp::UPLOAD ||
	       (c.op == ChangeOp::UPDATE && std::any_of(c.fields.begin(), c.fields.end(), IsText));
}

bool CanBeSilent(const StagedChange &c) {
	return c.op == ChangeOp::UPDATE || c.op == ChangeOp::WORKLOG;
}

//! What a transition has to be compared with: the status is not among its fields.
std::vector<SentField> Wanted(const StagedChange &c) {
	std::vector<SentField> fields;
	if (c.op == ChangeOp::TRANSITION) {
		SentField status;
		status.id = "status";
		status.label = "Status";
		status.kind = FieldKind::STATUS;
		status.json = c.to_status_id.empty() ? Object("name", c.to_status_name) : Object("id", c.to_status_id);
		fields.push_back(status);
	}
	fields.insert(fields.end(), c.fields.begin(), c.fields.end());
	return fields;
}

void AddOnce(std::vector<std::string> &list, const std::string &text) {
	if (std::find(list.begin(), list.end(), text) == list.end()) {
		list.push_back(text);
	}
}

std::string Statused(const std::string &id, const std::string &name) {
	return name.empty() ? "status " + id : "'" + name + "'";
}

//! The marker among the properties: of an issue an object, of a comment or worklog a list. False without one of ours.
bool RowOf(yyjson_val *entry, const std::string &commit_id, size_t &seq) {
	auto properties = JsonMember(entry, "properties");
	auto marker = JsonMember(properties, MARKER_KEY);
	size_t i, n;
	yyjson_val *property;
	yyjson_arr_foreach(properties, i, n, property) {
		if (JsonText(property, "key") == MARKER_KEY) {
			marker = JsonMember(property, "value");
		}
	}
	std::string commit;
	return marker && ReadMarker(Write(marker), commit, seq) && commit == commit_id;
}

//! The id of the link that the change makes, among those of its issue; empty: not there. False: unreadable.
bool FindLink(yyjson_val *issue, const StagedChange &c, std::string &id) {
	std::vector<IssueLink> links;
	std::string error;
	id.clear();
	if (!ReadIssueLinks(JsonMember(JsonMember(issue, "fields"), "issuelinks"), c.issue_id, links, error)) {
		return false;
	}
	const auto direction = c.link_outward ? LinkDirection::OUTWARD : LinkDirection::INWARD;
	for (auto &link : links) {
		if (link.direction == direction && link.linked_id == c.linked_id &&
		    JsonText(link.type, "name") == c.link_type) {
			id = link.id;
		}
	}
	return true;
}

//! The files of an issue. False if their list is missing or malformed, which does not mean that there are none.
bool ReadFiles(yyjson_val *issue, std::vector<yyjson_val *> &files) {
	auto list = JsonMember(JsonMember(issue, "fields"), "attachment");
	files.clear();
	size_t i, n;
	yyjson_val *file;
	yyjson_arr_foreach(list, i, n, file) {
		if (JsonText(file, "id").empty()) {
			return false;
		}
		files.push_back(file);
	}
	return yyjson_is_arr(list);
}

//! What an answer or a list says of the file that was sent. Without our account nobody can say whose it is.
std::vector<SentField> SentFile(const StagedChange &c, const std::string &account_id) {
	std::vector<SentField> fields(3);
	fields[0].id = "filename";
	fields[0].kind = FieldKind::TEXT;
	fields[0].json = Quoted(c.filename);
	fields[1].id = "size";
	fields[1].kind = FieldKind::NUMBER;
	fields[1].json = std::to_string(c.content->bytes.size());
	fields[2].id = "author";
	fields[2].kind = FieldKind::USER;
	fields[2].json = account_id.empty() ? "" : Object("accountId", account_id);
	return fields;
}

//! The answer to an upload: a list of the one file that was sent. Null if it is not.
yyjson_val *NewFile(const JsonDoc &doc) {
	auto file = yyjson_arr_get_first(JsonRoot(doc));
	return yyjson_arr_size(JsonRoot(doc)) == 1 && !JsonText(file, "id").empty() ? file : nullptr;
}

//! What an answer to a change says, before it is known whose login it was for (P-8).
enum class Meaning { MADE, REFUSED, PUT_OFF, UNCLEAR };

//! Why a step was asked for.
enum class Purpose {
	START,          //!< LOGIN at the beginning
	PROVE,          //!< LOGIN for an answer that does not name our account
	RIGHTS,         //
	WAYS,           //
	COMPARE,        //!< READ of what is to be deleted, before the first change
	LOOK,           //!< READ before a change
	SEND,           //
	CHECK_BEFORE,   //!< a transition, before the next change of its issue
	CHECK_UPDATED,  //!< an edit after which nothing is as sent
	SETTLE_VALUES,  //!< a lost edit or transition
	SETTLE_GONE,    //!< a lost delete
	SETTLE_PROJECT, //
	SETTLE_CREATED, //
	SETTLE_CHILD,   //
	SETTLE_FILES,   //!< a lost upload: the files of its issue
	SETTLE_BYTES,   //!< and the content of the one that can be it
	CHECK_MOVED,    //!< transitions, at the end
	CHECK_LINKS,    //
	CHECK_CREATED   //
};

bool IsSettling(Purpose purpose) {
	return purpose == Purpose::SETTLE_VALUES || purpose == Purpose::SETTLE_GONE || purpose == Purpose::SETTLE_PROJECT ||
	       purpose == Purpose::SETTLE_CREATED || purpose == Purpose::SETTLE_CHILD || purpose == Purpose::SETTLE_FILES ||
	       purpose == Purpose::SETTLE_BYTES;
}

struct Question {
	Purpose purpose = Purpose::START;
	Step step;
};

//! What the flush knows of an issue, and what it expects of it.
struct IssueState {
	bool here = false;    //!< READ brought it: the project is known
	bool current = false; //!< and this COMMIT has not changed it since: `updated` counts
	bool gone = false;
	bool deleted = false; //!< by us
	bool broken = false;  //!< a change of it did not end `applied`
	std::string project_key;
	SeenIssue present;
	std::map<std::string, std::string> own_texts; //!< as they are stored after our changes
	std::set<std::string> files;                  //!< their ids, right before our upload
	bool own_status = false;
	std::string status_id, status_name; //!< after our transition
	bool unchecked = false;             //!< this transition was made and not read back
	size_t transition = 0;
};

//! The change that is next.
struct Head {
	bool looked = false;
	bool asked_ways = false;
	std::string no_ways; //!< they could not be read
	std::string mistake; //!< none can be taken
	int tries = 0;
	int uncounted = 0;
};

struct Settling {
	bool on = false, over = false;
	Millis until = 0;
	Millis nap = 0; //!< before the next request
	int rounds = 0, pages = 0;
	bool ask_project = false;
	std::string token;
	std::string file;                                  //!< the id of the only one that can be the lost upload
	std::string uncompared = "there was no time left"; //!< why its content is not known
	size_t start_at = 0;
	std::set<std::string> tokens;                               //!< of this round
	std::map<size_t, std::map<std::string, std::string>> found; //!< of this round: seq to ids and keys
	std::set<size_t> doubled;                                   //!< positions that several markers name
};

} // namespace

struct Flush::State {
	State(std::vector<StagedChange> changes_p, FlushOptions options_p)
	    : changes(std::move(changes_p)), options(std::move(options_p)), sent(changes.size(), false),
	      silent(changes.size(), false), request(changes.size(), 0), before(changes.size()), causes(changes.size()) {
	}

	std::vector<StagedChange> changes;
	FlushOptions options;

	std::vector<bool> sent, silent;
	std::vector<size_t> request;     //!< which one carried it: the created issues of one are read together
	std::vector<std::string> before; //!< `updated` before an edit
	std::vector<std::string> causes; //!< why it is unknown
	std::map<std::string, IssueState> issues;
	std::map<std::string, bool> rights; //!< project id: may be silent
	std::vector<std::string> created;   //!< ids, also those that could not be given to a row
	size_t requests = 0;

	size_t compared = 0;                //!< the changes before it have been through COMPARE, or need none
	std::set<size_t> changed_meanwhile; //!< deletes of issues that are not as their statement read them
	size_t next = 0;
	Head head;
	Millis wait = 0;
	bool to_check = false; //!< CHECK_UPDATED of this one is next
	size_t check = 0;
	Settling settling;
	std::string unread; //!< why nothing is read back any more

	bool started = false, stopped = false, finished = false;
	bool cancelled = false, login_dead = false, dead_at_start = false;
	Millis began = 0;
	std::string not_started, unknown_cause;
	std::string halted;          //!< Reply::stop, as texts say it: nothing more can be sent, why, and how to mend it
	NextStep after_halt;         //!< Reply::next
	bool change_reached = false; //!< Jira can have seen a change

	bool out = false; //!< `asked` has no answer yet
	Question asked;
	bool holding = false; //!< an answer waits until the login is proven
	Question held;
	Reply held_reply;

	// ---- texts

	std::string Redacted(const std::string &text) const {
		return options.redact ? options.redact(text) : text;
	}

	//! Cleaned before it is cut, and again after its JSON was decoded.
	std::string Words(const Reply &reply, const FieldLabels &labels = {}) const {
		return Redacted(DescribeError(ParseError(reply.http_status, Redacted(reply.body)), labels));
	}

	//! Why there is no usable answer.
	std::string Why(const Reply &reply, const FieldLabels &labels = {}) const {
		if (reply.kind == Reply::Kind::ANSWERED) {
			return "Jira answered " + std::to_string(reply.http_status) + ": " + Words(reply, labels);
		}
		return Redacted(reply.cause.empty() ? "no answer arrived" : reply.cause);
	}

	std::string Login() const {
		return "the login of secret '" + options.secret + "'";
	}

	std::string RowInJira(const StagedChange &c) const {
		return "row " + std::to_string(c.seq) + " of commit " + options.commit_id;
	}

	static std::string LookForFile(const StagedChange &c) {
		return "look for " + Shown(c.filename) + " among the attachments of " + KeyOf(c) + " before you run it again";
	}

	// ---- outcomes

	void Say(size_t i, const std::string &message) {
		changes[i].error_message = Redacted(message);
	}

	void Note(size_t i, const std::string &message) {
		auto &text = changes[i].error_message;
		text = Redacted(text.empty() ? message : text + "; " + message);
	}

	void End(size_t i, ChangeStatus status, int http_status) {
		auto &c = changes[i];
		c.status = status;
		c.http_status = http_status;
		c.mailed = status == ChangeStatus::UNKNOWN                            ? Mailed::NOT_KNOWN
		           : status == ChangeStatus::APPLIED && sent[i] && !silent[i] ? Mailed::YES
		                                                                      : Mailed::NO;
		if (c.op == ChangeOp::INSERT || c.issue_id.empty()) {
			return; // a new issue has no later changes, and one failed create must not skip the others
		}
		if (status != ChangeStatus::APPLIED) {
			issues[c.issue_id].broken = true;
		} else if (sent[i]) {
			issues[c.issue_id].current = false;
		}
		if (c.op == ChangeOp::LINK && sent[i] && status == ChangeStatus::APPLIED) {
			issues[c.linked_id].current = false;
		}
	}

	//! Jira was not asked: the change was wrong when its turn came.
	void HoldBack(size_t i, const std::string &why) {
		Say(i, NOT_SENT + why);
		changes[i].held_back = true;
		End(i, ChangeStatus::REJECTED, 0);
	}

	void Skip(size_t i, const std::string &why, int http_status = 0) {
		Say(i, NOT_SENT + why);
		End(i, ChangeStatus::SKIPPED, http_status);
	}

	void Unknown(size_t i, const std::string &cause, int http_status) {
		auto &c = changes[i];
		causes[i] = Redacted(cause);
		Say(i, c.op == ChangeOp::INSERT
		           ? cause + "; it may exist in Jira: look for " + RowInJira(c) + " before you run it again"
			   : c.op == ChangeOp::UPLOAD ? cause + "; it may be in Jira: " + LookForFile(c)
				                          : cause);
		End(i, ChangeStatus::UNKNOWN, http_status);
		if (unknown_cause.empty()) {
			unknown_cause = causes[i];
		}
	}

	//! A lost change was found.
	void Found(size_t i, const std::string &how) {
		Say(i, causes[i] + "; " + how);
		End(i, ChangeStatus::APPLIED, changes[i].http_status);
	}

	bool IsOut(size_t i) const {
		const auto among = [i](const Question &a) {
			return a.purpose == Purpose::SEND &&
			       std::find(a.step.changes.begin(), a.step.changes.end(), i) != a.step.changes.end();
		};
		return (out && among(asked)) || (holding && among(held));
	}

	//! Nothing more is sent. Without a token or a scope that is the reason for every change that is left.
	void Stop(const std::string &why) {
		stopped = true;
		wait = 0;
		for (size_t i = 0; i < changes.size(); i++) {
			if (changes[i].status == ChangeStatus::PENDING && !IsOut(i)) {
				Skip(i, halted.empty() ? why : halted);
			}
		}
	}

	//! Reply::stop: nothing more is sent, not even to look for what was lost or to read back what was made.
	void Halt() {
		for (auto i : ToSettle()) {
			if (causes[i].find(halted) != std::string::npos) {
				continue;
			}
			const auto why = "; it could not be looked for: " + halted;
			Note(i, why.substr(2));
			if (unknown_cause == causes[i]) {
				unknown_cause = Redacted(unknown_cause + why);
			}
		}
		settling.over = true;
		unread = halted;
		Stop(halted);
		Finish();
	}

	void Cancel() {
		if (!finished) {
			cancelled = true;
			unread = "COMMIT was cancelled";
			Stop(unread);
		}
	}

	void LoginDied() {
		login_dead = true;
		unread = "Jira no longer accepts " + Login();
		Stop(unread);
	}

	void GiveUp(const std::string &why_p) {
		if (finished) {
			return;
		}
		const auto why = why_p.empty() ? std::string("the COMMIT was given up") : why_p;
		for (size_t i = 0; i < changes.size(); i++) {
			if (changes[i].status == ChangeStatus::PENDING && IsOut(i)) {
				Unknown(i, why, 0);
			}
		}
		out = holding = false;
		if (unread.empty()) {
			unread = why;
		}
		Stop(why);
		Finish();
	}

	void Finish() {
		for (size_t i = 0; i < changes.size(); i++) {
			auto &c = changes[i];
			if (c.status == ChangeStatus::APPLIED && c.op != ChangeOp::DELETE && c.verification == Verification::NONE) {
				NotReadBack(i, unread.empty() ? "no answer arrived" : unread);
			}
		}
		finished = true;
	}

	void NotReadBack(size_t i, const std::string &why) {
		auto &c = changes[i];
		c.verification = Verification::UNVERIFIABLE;
		if (c.op != ChangeOp::INSERT) {
			Note(i, "not read back: " + why);
			return;
		}
		const auto same_request = [&](size_t j) {
			return j != i && request[j] == request[i] && changes[j].op == ChangeOp::INSERT;
		};
		bool alone = !causes[i].empty(); // found by its marker
		if (!alone) {
			alone = true;
			for (size_t j = 0; j < changes.size(); j++) {
				alone = alone && !same_request(j);
			}
		}
		Note(i, "created, but not read back (" + why + ")" +
		            (alone ? "" : ": that " + c.key + " is this row rests on the order of its answer"));
	}

	//! `json`: the issue as it is stored.
	void Compare(size_t i, const std::vector<SentField> &fields, const std::string &json) {
		auto &c = changes[i];
		const auto result = CompareStored(fields, json);
		c.verification = result.verification;
		if (result.verification != Verification::DIFFERENT) {
			return;
		}
		std::string names;
		for (auto &name : result.different) {
			names += (names.empty() ? "" : ", ") + name;
		}
		Note(i, "Jira stored something else than was sent for " + names);
		// long values are cut there, and nobody knows half a token: so it is made from cleaned ones
		auto clean = fields;
		for (auto &field : clean) {
			field.label = Redacted(field.label);
			field.json = Redacted(field.json);
			field.names = Redacted(field.names);
		}
		c.error_detail = Redacted(CompareStored(clean, Redacted(json)).detail);
	}

	// ---- the next step

	Step Give(Purpose purpose, Step step) {
		step.wait = wait;
		wait = 0;
		step.until = IsSettling(purpose) ? settling.until : -1;
		asked.purpose = purpose;
		asked.step = step;
		out = true;
		return step;
	}

	static Step Ask(Step::Kind kind, std::vector<size_t> positions = {}) {
		Step step;
		step.kind = kind;
		step.changes = std::move(positions);
		return step;
	}

	bool IsPending() const {
		return std::any_of(changes.begin(), changes.end(),
		                   [](const StagedChange &c) { return c.status == ChangeStatus::PENDING; });
	}

	Step Next(Millis now) {
		if (out) { // nobody said what became of it
			Reply reply;
			reply.cause = "no answer was reported";
			Done(reply, now);
		}
		if (finished) {
			return Step();
		}
		if (holding) {
			return Give(Purpose::PROVE, Ask(Step::Kind::LOGIN));
		}
		if (!started && IsPending()) {
			started = true;
			began = now;
			return Give(Purpose::START, Ask(Step::Kind::LOGIN));
		}
		if (to_check) {
			auto step = Ask(Step::Kind::READ_BACK, {check});
			step.fields = {"updated"};
			return Give(Purpose::CHECK_UPDATED, step);
		}
		if (NextToCompare() || NextChange() || NextOfSettling(now) || NextCheck()) {
			return asked.step;
		}
		Finish();
		return Step();
	}

	//! A deleted issue cannot be brought back, so one that somebody changed since the statement read it stays. This is
	//! asked before anything is sent: deleting an issue can touch its parent and those it is linked to.
	bool NextToCompare() {
		auto step = Ask(Step::Kind::READ);
		step.fields = {"project", "updated"};
		for (; !stopped && compared < changes.size() && step.changes.size() < MAX_ISSUES; compared++) {
			auto &c = changes[compared];
			if (c.op == ChangeOp::DELETE && c.status == ChangeStatus::PENDING && !c.seen.updated.empty()) {
				step.changes.push_back(compared);
			}
		}
		if (step.changes.empty()) {
			return false;
		}
		Give(Purpose::COMPARE, step);
		return true;
	}

	void Compared(const Step &step, const Reply &reply, const std::string &unproven) {
		FetchedPage page;
		auto error = unproven;
		if (!error.empty() || !Fetch(step, reply, page, error) || !page.again.empty()) {
			Stop("Jira could not read the issues to delete: " + (error.empty() ? Redacted(page.why) : error));
			return;
		}
		for (auto i : step.changes) {
			for (auto entry : page.issues) { // one that is missing is found out when it is its turn
				if (JsonText(entry, "id") == changes[i].issue_id &&
				    JsonText(JsonMember(entry, "fields"), "updated") != changes[i].seen.updated) {
					changed_meanwhile.insert(i);
				}
			}
		}
	}

	bool NextChange() {
		while (!stopped && next < changes.size()) {
			if (changes[next].status == ChangeStatus::PENDING && Prepare(next)) {
				return true;
			}
			if (changes[next].status != ChangeStatus::PENDING) {
				next++;
				head = Head();
			}
		}
		return false;
	}

	//! True: a step was given. Otherwise the change has its outcome now.
	bool Prepare(size_t i) {
		auto &c = changes[i];
		if (c.op == ChangeOp::INSERT) {
			std::vector<size_t> together;
			for (size_t j = i; j < changes.size() && together.size() < MAX_BULK_CREATE; j++) {
				if (changes[j].op != ChangeOp::INSERT || changes[j].statement != c.statement) {
					break;
				}
				together.push_back(j);
			}
			return Send(together);
		}
		auto &issue = issues[c.issue_id];
		if (issue.broken) {
			Skip(i, "an earlier change of " + KeyOf(c) + " was not applied");
			return false;
		}
		if (issue.deleted) {
			HoldBack(i, "this COMMIT has deleted " + KeyOf(c) + " already");
			return false;
		}
		if (issue.unchecked) {
			auto step = Ask(Step::Kind::READ_BACK, {issue.transition});
			for (auto &field : Wanted(changes[issue.transition])) {
				AddOnce(step.fields, field.id);
			}
			Give(Purpose::CHECK_BEFORE, step);
			return true;
		}
		if (changed_meanwhile.count(i)) {
			HoldBack(i, "since this statement read " + KeyOf(c) + ", it was changed");
			return false;
		}
		const bool look = MustLook(c);
		// what else is asked comes before the look where it can, so that the look is right before the change
		const auto project = issue.here ? issue.present.project_id : look ? c.seen.project_id : std::string();
		if (CanBeSilent(c) && !options.notify_users && !project.empty() && !rights.count(project)) {
			auto step = Ask(Step::Kind::RIGHTS);
			step.project_id = project;
			Give(Purpose::RIGHTS, step);
			return true;
		}
		if (c.op == ChangeOp::TRANSITION && c.transition_id.empty() && !head.asked_ways &&
		    !IsWanted(c, ExpectedStatus(c), ExpectedName(c))) {
			Give(Purpose::WAYS, Ask(Step::Kind::WAYS, {i}));
			return true;
		}
		if (issue.gone) {
			HoldBack(i, KeyOf(c) + " is gone, or this login may no longer see it");
			return false;
		}
		const bool known = issue.here && (issue.current || c.op != ChangeOp::UPDATE);
		if (look ? !head.looked : !known) {
			Give(Purpose::LOOK, LookAt(i));
			return true;
		}
		if (!options.projects.Allows(issue.present.project_id)) {
			HoldBack(i, KeyOf(c) + " is now in project " + ProjectName(issue));
			return false;
		}
		if (c.op == ChangeOp::COMMENT && issue.present.project_id != c.seen.project_id) {
			HoldBack(i,
			         KeyOf(c) + " is now in project " + ProjectName(issue) +
			             ", where a new comment may be shown to a customer. If it may, send only this comment again");
			return false;
		}
		if (c.op == ChangeOp::UPLOAD && issue.present.project_id != c.seen.project_id) {
			HoldBack(i, KeyOf(c) + " is now in project " + ProjectName(issue) +
			                ", where a new file may be shown to a customer. If it may, send only this file again");
			return false;
		}
		if (c.op == ChangeOp::LINK && !OtherEndAllows(i)) {
			return false;
		}
		const auto changed = look ? ChangedByOthers(c, issue) : std::string();
		if (!changed.empty()) {
			HoldBack(i, changed);
			return false;
		}
		if (c.op == ChangeOp::TRANSITION && !CanGo(i, issue)) {
			return false;
		}
		return Send({i});
	}

	static std::string ProjectName(const IssueState &issue) {
		return issue.project_key.empty() ? issue.present.project_id : issue.project_key;
	}

	//! A link changes both of its issues.
	bool OtherEndAllows(size_t i) {
		auto &c = changes[i];
		auto &other = issues[c.linked_id];
		const auto key = c.linked_key.empty() ? "issue " + c.linked_id : c.linked_key;
		if (other.deleted) {
			HoldBack(i, "this COMMIT has deleted " + key + " already");
		} else if (other.gone) {
			HoldBack(i, key + " is gone, or this login may no longer see it");
		} else if (!options.projects.Allows(other.present.project_id)) {
			HoldBack(i, key + " is now in project " + ProjectName(other));
		} else {
			return true;
		}
		return false;
	}

	std::string ExpectedStatus(const StagedChange &c) {
		auto &issue = issues[c.issue_id];
		return issue.own_status ? issue.status_id : c.seen.status_id;
	}

	std::string ExpectedName(const StagedChange &c) {
		auto &issue = issues[c.issue_id];
		return issue.own_status ? issue.status_name : c.seen.status_name;
	}

	static bool IsWanted(const StagedChange &c, const std::string &id, const std::string &name) {
		return c.to_status_id.empty() ? name == c.to_status_name : id == c.to_status_id;
	}

	//! Error 19; empty if everything is as this change expects it.
	std::string ChangedByOthers(const StagedChange &c, const IssueState &issue) {
		const auto key = KeyOf(c);
		if (c.op == ChangeOp::TRANSITION) {
			const auto id = ExpectedStatus(c), name = ExpectedName(c);
			if (id.empty() || issue.present.status_id.empty() ? name != issue.present.status_name
			                                                  : id != issue.present.status_id) {
				const auto change = " changed from " + Statused(id, name) + " to " +
				                    Statused(issue.present.status_id, issue.present.status_name);
				return issue.own_status ? "since an earlier change of this COMMIT, the status of " + key + change
				                        : "since this statement read " + key + ", its status" + change;
			}
		}
		for (auto &field : c.fields) {
			if (!IsText(field)) {
				continue;
			}
			const auto own = issue.own_texts.find(field.id), seen = c.seen.rich_text.find(field.id),
			           present = issue.present.rich_text.find(field.id);
			const bool ours = own != issue.own_texts.end();
			if (!ours && seen == c.seen.rich_text.end()) {
				continue; // the statement did not ask for it
			}
			// an issue without a text can come without the member
			if (!SameText(ours ? own->second : seen->second,
			              present == issue.present.rich_text.end() ? "null" : present->second)) {
				const bool custom = field.id.compare(0, 12, "customfield_") == 0;
				const auto name = custom && !field.label.empty() ? field.label : field.id;
				return ours ? "since an earlier change of this COMMIT, the " + name + " of " + key +
				                  " was changed by somebody else"
				            : "since this statement read " + key + ", its " + name + " was changed";
			}
		}
		return std::string();
	}

	//! False: the transition has its outcome already.
	bool CanGo(size_t i, IssueState &issue) {
		auto &c = changes[i];
		if (IsWanted(c, issue.present.status_id, issue.present.status_name)) {
			if (c.fields.empty()) {
				End(i, ChangeStatus::APPLIED, 0);
				c.verification = Verification::MATCHED;
				return false;
			}
			std::string names;
			for (auto &field : c.fields) {
				names += (names.empty() ? "" : ", ") + (field.label.empty() ? field.id : field.label);
			}
			HoldBack(i, KeyOf(c) + " is in status " + Statused(issue.present.status_id, issue.present.status_name) +
			                " already, so no transition can take " + names + " along");
			return false;
		}
		if (!head.mistake.empty()) {
			HoldBack(i, head.mistake);
			return false;
		}
		if (c.transition_id.empty()) {
			Skip(i, "Jira could not name the transitions of " + KeyOf(c) + ": " + head.no_ways);
			Stop("the COMMIT stopped, as the transitions of " + KeyOf(c) + " could not be read");
			return false;
		}
		return true;
	}

	//! READ for this change; a plain one brings the issues of the plain ones that follow along.
	Step LookAt(size_t i) {
		auto step = Ask(Step::Kind::READ, {i});
		auto &c = changes[i];
		step.fields = {"project"};
		if (c.op == ChangeOp::TRANSITION) {
			step.fields.push_back("status");
		} else if (c.op == ChangeOp::UPLOAD) {
			step.fields.push_back("attachment");
		} else if (c.op != ChangeOp::DELETE) {
			step.fields.push_back("updated");
		}
		if (MustLook(c)) {
			if (c.op == ChangeOp::LINK) {
				step.fields.push_back("issuelinks");
			}
			for (auto &field : c.fields) {
				if (IsText(field) && c.op != ChangeOp::COMMENT) { // a new text overwrites nothing
					AddOnce(step.fields, field.id);
				}
			}
			return step;
		}
		std::set<std::string> met = {c.issue_id};
		for (size_t j = i + 1; j < changes.size() && step.changes.size() < MAX_ISSUES; j++) {
			auto &other = changes[j];
			if (other.op == ChangeOp::INSERT || other.op == ChangeOp::LINK || other.status != ChangeStatus::PENDING ||
			    !met.insert(other.issue_id).second || MustLook(other)) {
				continue;
			}
			const auto known = issues.find(other.issue_id);
			if (known == issues.end() || !(known->second.here || known->second.gone || known->second.broken)) {
				step.changes.push_back(j);
			}
		}
		return step;
	}

	bool Send(const std::vector<size_t> &positions) {
		auto step = Ask(Step::Kind::SEND, positions);
		auto &c = changes[positions[0]];
		if (c.op != ChangeOp::INSERT) {
			auto &issue = issues[c.issue_id];
			const auto right = rights.find(issue.present.project_id);
			step.silent = CanBeSilent(c) && !options.notify_users && right != rights.end() && right->second;
			step.look_again = MustLook(c);
			before[positions[0]] = issue.current ? issue.present.updated : std::string();
		}
		requests++;
		for (auto i : positions) {
			sent[i] = true;
			silent[i] = step.silent;
			request[i] = requests;
		}
		Give(Purpose::SEND, step);
		return true;
	}

	// ---- answers

	static LoginVerdict VerdictOf(const Reply &reply) {
		if (reply.kind != Reply::Kind::ANSWERED) {
			return LoginVerdict::NOT_KNOWN;
		}
		return reply.http_status == 401 ? LoginVerdict::DEAD : reply.login;
	}

	static bool IsReadable(const Reply &reply) {
		return reply.kind == Reply::Kind::ANSWERED && reply.http_status == 200 && reply.json;
	}

	//! An answer that would mean something else if it were not for our login.
	bool NeedsProof(const Question &what, const Reply &reply) const {
		if (VerdictOf(reply) != LoginVerdict::NOT_KNOWN || reply.kind != Reply::Kind::ANSWERED) {
			return false;
		}
		switch (what.purpose) {
		case Purpose::SEND: {
			const auto meaning = MeaningOf(what.step, reply);
			return meaning == Meaning::MADE || meaning == Meaning::REFUSED;
		}
		case Purpose::RIGHTS:
		case Purpose::COMPARE:
		case Purpose::LOOK:
		case Purpose::SETTLE_GONE:
		case Purpose::SETTLE_PROJECT:
			return IsReadable(reply);
		case Purpose::WAYS:
			return IsReadable(reply) || IsRefusal(reply.http_status, reply.body);
		default:
			return false; // a value or a marker that was found is there, whoever asked
		}
	}

	void Done(const Reply &reply, Millis now) {
		if (!out) {
			return;
		}
		out = false;
		// what the user stopped is cancelled, whatever else went wrong with it
		if (!reply.stop.empty() && !reply.cancelled && halted.empty()) {
			auto why = WithoutStop(Redacted(reply.stop));
			const std::string ours = "jira: ";
			why = why.compare(0, ours.size(), ours) == 0 ? why.substr(ours.size()) : why;
			after_halt = reply.next;
			halted =
			    (why.empty() ? "no reason was given" : why) + (after_halt.fix.empty() ? "" : ". " + after_halt.fix);
		}
		change_reached = change_reached || (asked.purpose == Purpose::SEND && reply.kind != Reply::Kind::NOT_SENT);
		if (reply.cancelled) {
			if (cancelled && IsSettling(asked.purpose)) {
				GiveUp("COMMIT was cancelled");
				return;
			}
			if (asked.purpose == Purpose::SEND && reply.kind == Reply::Kind::NOT_SENT) {
				for (auto i : asked.step.changes) {
					sent[i] = false;
				}
			}
			const bool lost = asked.purpose == Purpose::SEND && reply.kind != Reply::Kind::NOT_SENT;
			out = lost; // so that it is not skipped
			Cancel();
			out = false;
			if (!lost && !IsSettling(asked.purpose) && asked.purpose != Purpose::PROVE) {
				to_check = false;
				return;
			}
		}
		const bool proof = asked.purpose != Purpose::PROVE && NeedsProof(asked, reply);
		if (proof && halted.empty()) {
			held = asked;
			held_reply = reply;
			holding = true;
			return;
		}
		if (asked.purpose == Purpose::PROVE) {
			Proven(reply, now);
		} else {
			const auto unproven =
			    proof ? "the answer does not say whose login it was for, and /myself cannot be asked: " + halted
				      : std::string();
			Take(asked, reply, VerdictOf(reply), unproven, now);
		}
		if (!halted.empty()) {
			Halt();
		}
	}

	void Proven(const Reply &login, Millis now) {
		auto verdict = VerdictOf(login);
		// a 401 for a scope, or one that no new token could be had for, says nothing about the login
		if (verdict == LoginVerdict::DEAD && !halted.empty()) {
			verdict = LoginVerdict::NOT_KNOWN;
		}
		std::string why;
		if (verdict == LoginVerdict::NOT_KNOWN) {
			why = "the answer does not say whose login it was for, and /myself did not prove it: " +
			      (!halted.empty()     ? halted
			       : IsReadable(login) ? "it is for another account now"
			                           : Why(login));
		}
		holding = false;
		const auto what = held;
		const auto reply = std::move(held_reply);
		held_reply = Reply();
		Take(what, reply, verdict, why, now);
	}

	//! `unproven`: why the login is not known, although it was asked for.
	void Take(const Question &what, const Reply &reply, LoginVerdict login, const std::string &unproven, Millis now) {
		const auto &step = what.step;
		// without a token or a scope only what was read is of use: the reason is told by Halt
		if (!halted.empty() && what.purpose != Purpose::SEND && !(IsReadable(reply) && unproven.empty())) {
			return;
		}
		switch (what.purpose) {
		case Purpose::START:
			Start(reply, login);
			return;
		case Purpose::SEND:
			Sent(step, reply, login, unproven);
			return;
		case Purpose::RIGHTS:
			rights[step.project_id] = login == LoginVerdict::PROVEN && IsReadable(reply) && GivesRight(reply.body);
			break;
		case Purpose::COMPARE:
			if (login != LoginVerdict::DEAD) {
				Compared(step, reply, unproven);
			}
			break;
		case Purpose::LOOK:
		case Purpose::WAYS:
			if (login != LoginVerdict::DEAD) {
				if (what.purpose == Purpose::LOOK) {
					Looked(step, reply, unproven);
				} else {
					ReadWaysOf(step.changes[0], reply, unproven);
				}
			}
			break;
		case Purpose::CHECK_BEFORE:
		case Purpose::CHECK_MOVED:
			Moved(step, reply, what.purpose == Purpose::CHECK_MOVED);
			break;
		case Purpose::CHECK_LINKS:
			CheckLinks(step, reply);
			break;
		case Purpose::CHECK_UPDATED:
			CheckUpdated(reply);
			break;
		case Purpose::CHECK_CREATED:
			CheckCreated(step, reply);
			break;
		default:
			Settle(what, reply, login, now);
			break;
		}
		if (login == LoginVerdict::DEAD && !login_dead) {
			LoginDied();
		}
	}

	void Start(const Reply &reply, LoginVerdict login) {
		if (login == LoginVerdict::PROVEN) {
			return;
		}
		if (login == LoginVerdict::DEAD) {
			login_dead = dead_at_start = true;
			Stop("Jira did not accept " + Login());
			return;
		}
		NotStarted(IsReadable(reply) ? Login() + " is for another account now" : Why(reply));
	}

	void NotStarted(const std::string &why) {
		not_started = WithoutStop(Redacted(why));
		not_started = not_started.empty() ? "no reason was given" : not_started;
		Stop(not_started);
	}

	static bool GivesRight(const std::string &body) {
		auto doc = ReadJson(body);
		size_t i, n;
		yyjson_val *key, *right;
		yyjson_obj_foreach(JsonMember(JsonRoot(doc), "permissions"), i, n, key, right) {
			if (yyjson_is_true(JsonMember(right, "havePermission"))) {
				return true;
			}
		}
		return false;
	}

	//! An issue as READ brought it.
	static void Remember(yyjson_val *entry, IssueState &issue) {
		auto fields = JsonMember(entry, "fields");
		auto project = JsonMember(fields, "project"), status = JsonMember(fields, "status");
		issue.present = SeenIssue();
		issue.present.project_id = JsonText(project, "id");
		issue.project_key = JsonText(project, "key");
		issue.present.status_id = JsonText(status, "id");
		issue.present.status_name = JsonText(status, "name");
		issue.present.updated = JsonText(fields, "updated");
		issue.here = issue.current = true;
		issue.gone = false;
	}

	void Looked(const Step &step, const Reply &reply, const std::string &unproven) {
		const auto first = step.changes[0];
		const auto key = KeyOf(changes[first]);
		const auto fail = [&](const std::string &why) {
			Skip(first, "Jira could not read " + key + ": " + why, HttpStatusOf(reply));
			Stop("the COMMIT stopped, as " + key + " could not be read");
		};
		if (!IsReadable(reply) || !unproven.empty()) {
			fail(unproven.empty() ? Why(reply) : unproven);
			return;
		}
		FetchedPage page;
		std::string error;
		if (!Fetch(step, reply, page, error)) {
			fail(error);
			return;
		}
		std::map<std::string, yyjson_val *> brought;
		for (auto entry : page.issues) {
			brought[JsonText(entry, "id")] = entry;
		}
		for (auto i : step.changes) {
			auto &c = changes[i];
			const auto entry = brought.find(c.issue_id);
			if (entry != brought.end()) {
				auto &issue = issues[c.issue_id];
				Remember(entry->second, issue);
				if (issue.present.project_id.empty()) {
					issue.here = false;
					if (i == first) {
						fail("the answer does not say in which project it is");
						return;
					}
				}
				for (auto &field : c.fields) {
					auto text =
					    IsText(field) ? JsonMember(JsonMember(entry->second, "fields"), field.id.c_str()) : nullptr;
					if (text) {
						issue.present.rich_text[field.id] = Write(text);
					}
				}
			} else if (std::find(page.again.begin(), page.again.end(), c.issue_id) == page.again.end()) {
				issues[c.issue_id].gone = true;
			} else if (i == first) {
				fail(Redacted(page.why));
				return;
			}
		}
		if (changes[first].op == ChangeOp::LINK && !LookedAtLink(first, brought, page, fail)) {
			return;
		}
		const auto uploaded_to = brought.find(changes[first].issue_id);
		if (changes[first].op == ChangeOp::UPLOAD && uploaded_to != brought.end()) {
			std::vector<yyjson_val *> files;
			if (!ReadFiles(uploaded_to->second, files)) {
				// something about this issue, not about the site: the others get their files
				HoldBack(first, "Jira could not read " + key + ": its attachments cannot be read");
				return;
			}
			auto &before_it = issues[changes[first].issue_id].files;
			before_it.clear();
			for (auto file : files) {
				before_it.insert(JsonText(file, "id"));
			}
		}
		head.looked = true;
	}

	template <class FAIL>
	bool LookedAtLink(size_t i, const std::map<std::string, yyjson_val *> &brought, const FetchedPage &page,
	                  const FAIL &fail) {
		auto &c = changes[i];
		const auto own = brought.find(c.issue_id), other = brought.find(c.linked_id);
		if (own != brought.end()) {
			std::string id;
			if (!FindLink(own->second, c, id)) {
				fail("its links cannot be read");
				return false;
			}
		}
		if (other != brought.end()) {
			Remember(other->second, issues[c.linked_id]);
			if (issues[c.linked_id].present.project_id.empty()) {
				issues[c.linked_id].here = false;
				fail("the answer does not say in which project " +
				     (c.linked_key.empty() ? "issue " + c.linked_id : c.linked_key) + " is");
				return false;
			}
		} else if (std::find(page.again.begin(), page.again.end(), c.linked_id) == page.again.end()) {
			issues[c.linked_id].gone = true;
		} else {
			fail(Redacted(page.why));
			return false;
		}
		return true;
	}

	static int HttpStatusOf(const Reply &reply) {
		return reply.kind == Reply::Kind::ANSWERED && reply.http_status != 200 ? reply.http_status : 0;
	}

	//! What bulkfetch brought of the issues of a step.
	bool Fetch(const Step &step, const Reply &reply, FetchedPage &page, std::string &error) const {
		if (!IsReadable(reply)) {
			error = Why(reply);
			return false;
		}
		std::vector<std::string> ids;
		for (auto i : step.changes) {
			ids.push_back(changes[i].issue_id);
			if (step.kind == Step::Kind::READ && changes[i].op == ChangeOp::LINK) {
				ids.push_back(changes[i].linked_id);
			}
		}
		auto body = reply.body;
		if (!ReadFetchedPage(std::move(body), ids, jira::Asked::IDS, ProjectScope(), page, error)) {
			error = Redacted(error);
			return false;
		}
		return true;
	}

	void ReadWaysOf(size_t i, const Reply &reply, const std::string &unproven) {
		auto &c = changes[i];
		head.asked_ways = true;
		if (unproven.empty() && IsRefusal(reply.http_status, reply.body)) {
			head.no_ways = Why(reply); // READ says whether the issue is gone
			return;
		}
		std::vector<TransitionWay> ways;
		std::string error = unproven.empty() ? Why(reply) : unproven;
		if (!unproven.empty() || !IsReadable(reply) || !ReadWays(reply.body, ways, error)) {
			Skip(i, "Jira could not name the transitions of " + KeyOf(c) + ": " + error, HttpStatusOf(reply));
			Stop("the COMMIT stopped, as the transitions of " + KeyOf(c) + " could not be read");
			return;
		}
		Wish wish;
		wish.key = KeyOf(c);
		wish.from_name = ExpectedName(c);
		wish.to_id = c.to_status_id;
		wish.to_name = c.to_status_name;
		wish.preferred = c.preferred_transition;
		// the way was not known while staging, so what its screen requires is still in the edits beside it
		std::map<std::string, SentField> beside;
		for (auto &other : changes) {
			if (other.op == ChangeOp::UPDATE && other.issue_id == c.issue_id && other.statement == c.statement) {
				for (auto &field : other.fields) {
					beside[field.id] = field;
				}
			}
		}
		for (auto &field : c.fields) {
			beside[field.id] = field;
		}
		for (auto &field : beside) {
			const auto doc = ReadJson(field.second.json);
			(IsNothing(JsonRoot(doc)) ? wish.no_value : wish.sent).insert(field.first);
		}
		const auto choice = ChooseWay(ways, wish);
		if (!choice.way) {
			head.mistake = choice.mistake + (choice.advice.empty() ? "" : ". " + choice.advice);
			return;
		}
		c.transition_id = choice.way->id;
		c.to_status_id = choice.way->to_id;
		c.to_status_name = choice.way->to_name;
		for (auto &id : choice.way->required) {
			const bool there =
			    std::any_of(c.fields.begin(), c.fields.end(), [&](const SentField &field) { return field.id == id; });
			if (!there && wish.sent.count(id)) {
				c.fields.push_back(beside[id]);
			}
		}
	}

	//! 2xx: whether the answer shows the change.
	bool ShowsChange(const Step &step, const Reply &reply) const {
		auto &c = changes[step.changes[0]];
		const int status = reply.http_status;
		if (c.op == ChangeOp::DELETE || c.op == ChangeOp::TRANSITION) {
			return status == 204;
		}
		if (c.op == ChangeOp::LINK) {
			return status == 201; // without a body
		}
		if (c.op == ChangeOp::UPLOAD) {
			return status == 200 && NewFile(ReadJson(reply.body));
		}
		if (status != (c.op == ChangeOp::UPDATE ? 200 : 201)) {
			return false;
		}
		auto doc = ReadJson(reply.body);
		const auto id = JsonText(JsonRoot(doc), "id");
		return c.op == ChangeOp::UPDATE ? id == c.issue_id : !id.empty();
	}

	//! Jira refuses a file also in plain text or as problem+json (J-199). That it was Jira is known by our account in
	//! the answer; a page is a proxy's all the same.
	static bool RefusesFile(const Reply &reply) {
		const int status = reply.http_status;
		return (status == 400 || status == 404 || status == 413) && reply.login == LoginVerdict::PROVEN &&
		       ParseError(status, reply.body).kind != ErrorKind::NOT_JSON;
	}

	Meaning MeaningOf(const Step &step, const Reply &reply) const {
		const int status = reply.http_status;
		if (reply.kind == Reply::Kind::NOT_SENT) {
			return Meaning::PUT_OFF;
		}
		if (reply.kind == Reply::Kind::ANSWERED && changes[step.changes[0]].op == ChangeOp::UPLOAD &&
		    RefusesFile(reply)) {
			return Meaning::REFUSED;
		}
		if (reply.kind != Reply::Kind::ANSWERED || status < 200 || (status >= 300 && status < 400) || status >= 500 ||
		    (!reply.json && status != 204 &&
		     !(status == 201 && reply.body.empty() && changes[step.changes[0]].op == ChangeOp::LINK))) {
			return Meaning::UNCLEAR;
		}
		if (status == 429) {
			return Meaning::PUT_OFF;
		}
		if (status == 401) {
			return Meaning::REFUSED;
		}
		if (changes[step.changes[0]].op == ChangeOp::INSERT) {
			for (auto &row : ParseBulkCreate(step.changes.size(), status, reply.body)) {
				if (row.outcome != CreateOutcome::UNKNOWN) {
					return status < 300 ? Meaning::MADE : Meaning::REFUSED;
				}
			}
			return Meaning::UNCLEAR;
		}
		if (status < 300) {
			return ShowsChange(step, reply) ? Meaning::MADE : Meaning::UNCLEAR;
		}
		return IsRefusal(status, reply.body) ? Meaning::REFUSED : Meaning::UNCLEAR;
	}

	void StopAfter(size_t i) {
		Stop("the COMMIT stopped, as the answer to " + Name(changes[i]) + " was not clear");
	}

	void Sent(const Step &step, const Reply &reply, LoginVerdict login, const std::string &unproven) {
		const auto first = step.changes[0];
		const auto meaning = MeaningOf(step, reply);
		const int status = reply.kind == Reply::Kind::ANSWERED ? reply.http_status : 0;
		const auto labels = LabelsOf(changes[first]);
		if (meaning == Meaning::PUT_OFF) {
			PutOff(step, reply, status);
			return;
		}
		if (meaning == Meaning::UNCLEAR || !unproven.empty()) {
			auto cause = unproven;
			if (cause.empty()) {
				cause = status >= 200 && status < 300 && (reply.json || status == 204 || reply.body.empty())
				            ? "Jira's answer " + std::to_string(status) + " does not show the change"
				            : Why(reply, labels);
			}
			for (auto i : step.changes) {
				Unknown(i, cause, status);
			}
			StopAfter(first);
			return;
		}
		// a 401 means that the request did not run (RFC 9110, 15.5.2), and here no new token or scope is to be had
		if (status == 401 && !halted.empty()) {
			for (auto i : step.changes) {
				Skip(i, halted, status);
			}
			return;
		}
		const bool dead = login == LoginVerdict::DEAD;
		if (status == 401 && changes[first].op == ChangeOp::INSERT) { // the login, not the rows
			for (auto i : step.changes) {
				Skip(i, "Jira no longer accepts " + Login(), status);
			}
		} else if (changes[first].op == ChangeOp::INSERT) { // each row has its own answer, also in a 400
			CreatedRows(step, reply, dead);
		} else if (dead && meaning == Meaning::REFUSED) { // the login, not the row
			Skip(first, "Jira no longer accepts " + Login(), status);
		} else if (meaning == Meaning::REFUSED) {
			const auto words = Words(reply, labels);
			// what is not JSON is cut already
			Say(first, changes[first].op == ChangeOp::UPLOAD && reply.json ? OneLine(words) : words);
			End(first, ChangeStatus::REJECTED, status);
		} else {
			End(first, ChangeStatus::APPLIED, status);
			if (dead) {
				FromNobody(first);
			}
			Made(first, reply);
		}
		if (dead) {
			LoginDied();
		}
	}

	void FromNobody(size_t i) {
		Say(i, "Jira took this change from nobody: it no longer accepts " + Login());
	}

	//! It surely did not run.
	void PutOff(const Step &step, const Reply &reply, int status) {
		const auto first = step.changes[0];
		for (auto i : step.changes) {
			sent[i] = false;
		}
		const bool again = step.look_again && !stopped && halted.empty();
		if (again && reply.uncounted && reply.kind == Reply::Kind::NOT_SENT && head.uncounted < MAX_UNCOUNTED) {
			head.uncounted++;
			head.looked = false;
			return;
		}
		const auto pause = reply.retry_after >= 0 ? reply.retry_after : Millis(1000) << std::min(head.tries, 5);
		if (again && head.tries < options.max_retries && pause <= options.max_wait) {
			head.tries++;
			head.looked = false;
			wait = pause;
			return;
		}
		const auto why = stopped && cancelled ? std::string("COMMIT was cancelled")
		                 : halted.empty()     ? Why(reply)
		                                      : halted;
		for (auto i : step.changes) {
			Skip(i, why, status);
		}
		Stop("the COMMIT stopped, as Jira did not take " + Name(changes[first]));
	}

	void CreatedRows(const Step &step, const Reply &reply, bool dead) {
		FieldLabels labels;
		for (auto i : step.changes) {
			const auto own = LabelsOf(changes[i]);
			labels.insert(own.begin(), own.end());
		}
		const auto rows = ParseBulkCreate(step.changes.size(), reply.http_status, Redacted(reply.body), labels);
		bool unclear = false;
		for (size_t row = 0; row < rows.size(); row++) {
			const auto i = step.changes[row];
			auto &c = changes[i];
			switch (rows[row].outcome) {
			case CreateOutcome::CREATED:
				c.issue_id = rows[row].id;
				c.key = rows[row].key;
				created.push_back(c.issue_id);
				End(i, ChangeStatus::APPLIED, reply.http_status);
				if (dead) {
					FromNobody(i);
				}
				break;
			case CreateOutcome::REJECTED:
				if (dead) {
					Skip(i, "Jira no longer accepts " + Login(), rows[row].http_status);
				} else {
					Say(i, rows[row].message);
					End(i, ChangeStatus::REJECTED, rows[row].http_status);
				}
				break;
			default:
				Unknown(i, rows[row].message, reply.http_status);
				unclear = true;
				break;
			}
		}
		if (unclear) {
			StopAfter(step.changes[0]);
		}
	}

	void Made(size_t i, const Reply &reply) {
		auto &c = changes[i];
		auto &issue = issues[c.issue_id];
		if (c.op == ChangeOp::LINK) {
			return; // read back at the end
		}
		if (c.op == ChangeOp::DELETE) {
			issue.deleted = true;
		} else if (c.op == ChangeOp::TRANSITION) {
			issue.unchecked = true;
			issue.transition = i;
			// known without a look: what differs from it afterwards somebody else did, or a rule of the workflow
			issue.own_status = true;
			issue.status_id = c.to_status_id;
			issue.status_name = c.to_status_name;
			OwnTexts(c, nullptr);
		} else if (c.op == ChangeOp::UPDATE) {
			auto doc = ReadJson(reply.body);
			OwnTexts(c, JsonMember(JsonRoot(doc), "fields"));
			Compare(i, c.fields, reply.body);
			if (c.verification == Verification::DIFFERENT && !before[i].empty() &&
			    CompareStored(c.fields, reply.body).none_stored && VerdictOf(reply) != LoginVerdict::DEAD) {
				to_check = true;
				check = i;
			}
		} else if (c.op == ChangeOp::UPLOAD) {
			const auto doc = ReadJson(reply.body);
			c.child_id = JsonText(NewFile(doc), "id");
			Compare(i, SentFile(c, options.account_id), "{\"fields\":" + Write(NewFile(doc)) + "}");
		} else { // the fields are members of the answer itself
			auto doc = ReadJson(reply.body);
			c.child_id = JsonText(JsonRoot(doc), "id");
			Compare(i, c.fields, "{\"fields\":" + reply.body + "}");
		}
	}

	//! What this change's texts are from now on: as stored, or as sent where the answer does not say.
	void OwnTexts(const StagedChange &c, yyjson_val *stored) {
		for (auto &field : c.fields) {
			if (IsText(field)) {
				auto text = JsonMember(stored, field.id.c_str());
				issues[c.issue_id].own_texts[field.id] = text ? Write(text) : field.json;
			}
		}
	}

	void CheckUpdated(const Reply &reply) {
		to_check = false;
		FetchedPage page;
		std::string error;
		Step step;
		step.changes = {check};
		if (!Fetch(step, reply, page, error) || page.issues.empty() ||
		    JsonText(JsonMember(page.issues[0], "fields"), "updated") != before[check]) {
			return;
		}
		auto &c = changes[check];
		c.verification = Verification::NONE;
		sent[check] = false;
		Say(check, "Jira accepted the edit but changed nothing");
		End(check, ChangeStatus::REJECTED, c.http_status);
	}

	//! Transitions that were read back.
	void Moved(const Step &step, const Reply &reply, bool at_the_end) {
		FetchedPage page;
		std::string error;
		const bool usable = Fetch(step, reply, page, error);
		if (at_the_end && reply.kind != Reply::Kind::ANSWERED) {
			unread = error; // the others would wait for nothing too
		}
		for (auto i : step.changes) {
			auto &c = changes[i];
			auto &issue = issues[c.issue_id];
			issue.unchecked = false;
			yyjson_val *stored = nullptr;
			for (auto entry : page.issues) {
				stored = JsonText(entry, "id") == c.issue_id ? entry : stored;
			}
			if (!stored) {
				NotReadBack(i, usable ? "Jira did not bring " + KeyOf(c) : error);
				continue;
			}
			OwnTexts(c, JsonMember(stored, "fields"));
			Compare(i, Wanted(c), Write(stored));
		}
	}

	// ---- after the last change

	//! The changes of the same kind that were made and not read back, at most 100.
	std::vector<size_t> Unchecked(ChangeOp op) const {
		std::vector<size_t> positions;
		size_t whole = 0; // where the last request begins
		for (size_t i = 0; i < changes.size(); i++) {
			auto &c = changes[i];
			if (c.op != op || c.status != ChangeStatus::APPLIED || c.verification != Verification::NONE) {
				continue;
			}
			if (positions.empty() || request[positions.back()] != request[i]) {
				whole = positions.size();
			}
			positions.push_back(i);
			if (positions.size() > MAX_ISSUES) { // the keys of one request are sorted out together
				positions.resize(whole);
				break;
			}
		}
		return positions;
	}

	static bool IsUnchecked(const StagedChange &c, ChangeOp op) {
		return c.op == op && c.status == ChangeStatus::APPLIED && c.verification == Verification::NONE;
	}

	//! One link for each issue with links to read back: an issue is asked for once.
	std::vector<size_t> UncheckedLinks() const {
		std::vector<size_t> positions;
		std::set<std::string> met;
		for (size_t i = 0; i < changes.size() && positions.size() < MAX_ISSUES; i++) {
			if (IsUnchecked(changes[i], ChangeOp::LINK) && met.insert(changes[i].issue_id).second) {
				positions.push_back(i);
			}
		}
		return positions;
	}

	//! A link goes with the issue at either end. If this COMMIT deleted one later, its absence says nothing.
	void SkipLinksOfDeleted() {
		for (size_t i = 0; i < changes.size(); i++) {
			for (size_t j = i + 1; j < changes.size() && IsUnchecked(changes[i], ChangeOp::LINK); j++) {
				auto &later = changes[j];
				if (later.op != ChangeOp::DELETE ||
				    (later.issue_id != changes[i].issue_id && later.issue_id != changes[i].linked_id)) {
					continue;
				}
				if (later.status == ChangeStatus::APPLIED) {
					NotReadBack(i, "this COMMIT has deleted " + KeyOf(later));
				} else if (later.status == ChangeStatus::UNKNOWN) {
					NotReadBack(i, "it is not known whether this COMMIT has deleted " + KeyOf(later));
				}
			}
		}
	}

	void CheckLinks(const Step &step, const Reply &reply) {
		FetchedPage page;
		std::string error;
		const bool usable = Fetch(step, reply, page, error);
		if (reply.kind != Reply::Kind::ANSWERED) {
			unread = error;
		}
		for (auto asked_for : step.changes) {
			const auto id = changes[asked_for].issue_id;
			yyjson_val *stored = nullptr;
			for (auto entry : page.issues) {
				stored = JsonText(entry, "id") == id ? entry : stored;
			}
			for (size_t i = 0; i < changes.size(); i++) {
				auto &c = changes[i];
				if (!IsUnchecked(c, ChangeOp::LINK) || c.issue_id != id) {
					continue;
				}
				std::string link;
				if (!stored || !FindLink(stored, c, link)) {
					NotReadBack(i, usable ? "Jira did not bring the links of " + KeyOf(c) : error);
				} else if (link.empty()) {
					c.verification = Verification::DIFFERENT;
					Note(i, "Jira does not show the link on " + KeyOf(c));
				} else {
					c.verification = Verification::MATCHED;
					c.child_id = link;
				}
			}
		}
	}

	bool NextCheck() {
		if (!unread.empty()) {
			return false;
		}
		auto step = Ask(Step::Kind::READ_BACK, Unchecked(ChangeOp::TRANSITION));
		auto purpose = Purpose::CHECK_MOVED;
		if (step.changes.empty()) {
			SkipLinksOfDeleted();
			step = Ask(Step::Kind::READ_BACK, UncheckedLinks());
			step.fields = {"issuelinks"};
			purpose = Purpose::CHECK_LINKS;
		}
		if (step.changes.empty()) {
			step = Ask(Step::Kind::READ_MARKERS, Unchecked(ChangeOp::INSERT));
			step.fields = {"summary"};
			purpose = Purpose::CHECK_CREATED;
		}
		if (step.changes.empty()) {
			return false;
		}
		for (auto i : step.changes) {
			for (auto &field : Wanted(changes[i])) {
				AddOnce(step.fields, field.id);
			}
		}
		Give(purpose, step);
		return true;
	}

	//! The marker says which row a new issue is; without one, their order and an equal summary.
	void CheckCreated(const Step &step, const Reply &reply) {
		FetchedPage page;
		std::string error;
		if (!Fetch(step, reply, page, error)) {
			if (reply.kind != Reply::Kind::ANSWERED) {
				unread = error;
			}
			for (auto i : step.changes) {
				NotReadBack(i, error);
			}
			return;
		}
		std::map<size_t, std::vector<yyjson_val *>> marked;
		std::map<std::string, std::pair<yyjson_val *, bool>> by_id; // and whether it has a marker of ours
		for (auto entry : page.issues) {
			size_t row = 0;
			const bool ours = RowOf(entry, options.commit_id, row);
			by_id[JsonText(entry, "id")] = {entry, ours};
			if (ours) {
				marked[row].push_back(entry);
			}
		}
		for (auto i : step.changes) {
			auto &c = changes[i];
			const auto own = marked.find(c.seq);
			const auto given = by_id.find(c.issue_id);
			if (own != marked.end() && own->second.size() == 1) {
				c.issue_id = JsonText(own->second[0], "id");
				c.key = JsonText(own->second[0], "key");
				Compare(i, c.fields, Write(own->second[0]));
				continue;
			}
			const bool claimed = given != by_id.end() && given->second.second; // by another row, or twice
			if (given != by_id.end() && !claimed && HasSummary(c, given->second.first)) {
				Compare(i, c.fields, Write(given->second.first));
				continue;
			}
			c.verification = Verification::UNVERIFIABLE;
			Note(i, "created, but Jira does not show which of the new issues this row is: " +
			            (claimed ? "look for " + RowInJira(c) : c.key + " by the order of its answer"));
			if (claimed) { // a wrong key would be worse than none
				c.issue_id.clear();
				c.key.clear();
			}
		}
	}

	static bool HasSummary(const StagedChange &c, yyjson_val *issue) {
		std::vector<SentField> summary;
		for (auto &field : c.fields) {
			if (field.id == "summary") {
				summary.push_back(field);
			}
		}
		return !summary.empty() && CompareStored(summary, Write(issue)).verification == Verification::MATCHED;
	}

	// ---- looking for what was lost

	std::vector<size_t> ToSettle() const {
		std::vector<size_t> positions;
		for (size_t i = 0; i < changes.size(); i++) {
			if (changes[i].status == ChangeStatus::UNKNOWN && !settling.doubled.count(i) &&
			    (changes[i].op != ChangeOp::INSERT || !changes[i].seen.project_id.empty())) {
				positions.push_back(i);
			}
		}
		return positions;
	}

	void NewRound(Millis now) {
		settling.rounds++;
		settling.pages = 0;
		settling.start_at = 0;
		settling.token.clear();
		settling.file.clear();
		settling.tokens.clear();
		settling.found.clear();
		settling.ask_project = false;
		const auto nap = std::min(Millis(1000) << std::min(settling.rounds - 1, 5), LONGEST_NAP);
		settling.nap = std::max(Millis(0), std::min(nap, settling.until - now));
	}

	//! There is only one request whose answer is not clear: the flush stops after it.
	bool NextOfSettling(Millis now) {
		const auto positions = ToSettle();
		if (positions.empty() || settling.over || login_dead || options.settle <= 0) {
			return false;
		}
		const auto first = positions[0];
		auto &c = changes[first];
		if (c.op == ChangeOp::UPLOAD && options.account_id.empty()) {
			Note(first, "it could not be looked for: the account of the login is not known");
			settling.over = true;
			return false;
		}
		if (!settling.on) {
			settling.on = true;
			settling.until = now + options.settle;
			NewRound(now);
			if (c.op != ChangeOp::INSERT) { // only the search is behind
				settling.nap = 0;
			}
		}
		if (now >= settling.until || settling.rounds > MAX_ROUNDS) {
			settling.over = true;
			return false;
		}
		wait = settling.nap;
		settling.nap = 0;
		if (c.op == ChangeOp::INSERT) {
			auto step = Ask(Step::Kind::FIND_CREATED, positions);
			for (auto i : positions) {
				AddOnce(step.project_ids, changes[i].seen.project_id);
			}
			step.changes.clear();
			step.minutes = static_cast<int>((now - began) / 60000) + 2; // a started one, and one for the clocks
			step.page_token = settling.token;
			Give(Purpose::SETTLE_CREATED, step);
		} else if (c.op == ChangeOp::COMMENT || c.op == ChangeOp::WORKLOG) {
			auto step = Ask(Step::Kind::FIND_CHILD, {first});
			step.start_at = settling.start_at;
			Give(Purpose::SETTLE_CHILD, step);
		} else if (c.op == ChangeOp::UPLOAD && !settling.file.empty()) {
			auto step = Ask(Step::Kind::DOWNLOAD, {first});
			step.attachment_id = settling.file;
			step.max_bytes = c.content->bytes.size();
			Give(Purpose::SETTLE_BYTES, step);
		} else if (c.op == ChangeOp::UPLOAD) {
			auto step = Ask(Step::Kind::READ_BACK, {first});
			step.fields = {"attachment"};
			Give(Purpose::SETTLE_FILES, step);
		} else if (settling.ask_project) {
			auto step = Ask(Step::Kind::PROJECT);
			step.project_id = issues[c.issue_id].present.project_id;
			Give(Purpose::SETTLE_PROJECT, step);
		} else {
			auto step = Ask(Step::Kind::READ_BACK, {first});
			for (auto &field : Wanted(c)) {
				AddOnce(step.fields, field.id);
			}
			if (c.op == ChangeOp::DELETE) {
				step.fields = {"project"};
			} else if (c.op == ChangeOp::LINK) {
				step.fields = {"issuelinks"};
			}
			Give(c.op == ChangeOp::DELETE ? Purpose::SETTLE_GONE : Purpose::SETTLE_VALUES, step);
		}
		return true;
	}

	void Settle(const Question &what, const Reply &reply, LoginVerdict login, Millis now) {
		if (what.purpose == Purpose::SETTLE_CREATED || what.purpose == Purpose::SETTLE_CHILD) {
			const bool created_ones = what.purpose == Purpose::SETTLE_CREATED;
			bool more = false;
			if (IsReadable(reply) && (created_ones ? Search(reply, more) : Children(what.step, reply, more))) {
				if (more && ++settling.pages < MAX_PAGES) {
					return;
				}
				if (!more) {
					Assign(created_ones);
				}
			}
			NewRound(now);
			return;
		}
		if (what.purpose == Purpose::SETTLE_PROJECT) {
			const auto i = ToSettle()[0];
			auto doc = ReadJson(reply.body);
			if (login == LoginVerdict::PROVEN && IsReadable(reply) &&
			    JsonText(JsonRoot(doc), "id") == what.step.project_id) {
				Found(i, KeyOf(changes[i]) + " is gone");
				return;
			}
			NewRound(now);
			return;
		}
		const auto i = what.step.changes[0];
		if (what.purpose == Purpose::SETTLE_BYTES) {
			CompareBytes(i, reply, now);
			return;
		}
		auto &c = changes[i];
		FetchedPage page;
		std::string error;
		if (what.purpose == Purpose::SETTLE_FILES) {
			if (!Fetch(what.step, reply, page, error) || page.issues.empty() || !FindFile(i, page.issues[0])) {
				NewRound(now);
			}
			return;
		}
		if (Fetch(what.step, reply, page, error)) {
			if (what.purpose == Purpose::SETTLE_GONE) {
				if (login == LoginVerdict::PROVEN && page.gone == 1) {
					settling.ask_project = true;
					return;
				}
			} else if (c.op == ChangeOp::LINK) {
				std::string link;
				// also one that was there before: Jira makes no second one (J-160)
				if (!page.issues.empty() && FindLink(page.issues[0], c, link) && !link.empty()) {
					Found(i, "reading " + KeyOf(c) + " showed the link");
					c.verification = Verification::MATCHED;
					c.child_id = link;
					return;
				}
			} else if (!page.issues.empty() &&
			           CompareStored(Wanted(c), Write(page.issues[0])).verification == Verification::MATCHED) {
				Found(i, "reading " + KeyOf(c) + " showed that the change was made");
				c.verification = Verification::MATCHED;
				return;
			}
		}
		NewRound(now);
	}

	//! A file carries no marker: it is new, by our account, and has our name and size. False: there is none yet.
	bool FindFile(size_t i, yyjson_val *issue) {
		auto &c = changes[i];
		std::vector<yyjson_val *> files;
		if (!ReadFiles(issue, files)) {
			return false;
		}
		auto known = issues[c.issue_id].files;
		for (auto &other : changes) {
			if (other.op == ChangeOp::UPLOAD) {
				known.insert(other.child_id);
			}
		}
		const auto sent_file = SentFile(c, options.account_id);
		std::set<std::string> found;
		for (auto file : files) {
			const auto id = JsonText(file, "id");
			if (!known.count(id) &&
			    CompareStored(sent_file, "{\"fields\":" + Write(file) + "}").verification == Verification::MATCHED) {
				found.insert(id);
			}
		}
		if (found.size() > 1) {
			settling.doubled.insert(i);
			Say(i, causes[i] + "; " + std::to_string(found.size()) + " new files on " + KeyOf(c) +
			           " have its name and size: look at them before you run it again");
		} else if (!found.empty()) {
			settling.file = *found.begin();
			NotCompared(i);
		}
		return !found.empty();
	}

	static std::string NewFileOn(const StagedChange &c) {
		return "a new file on " + KeyOf(c) + " has its name";
	}

	//! Stays, unless a later round finds out more.
	void NotCompared(size_t i) {
		Say(i, causes[i] + "; " + NewFileOn(changes[i]) + " and size, but it could not be compared (" +
		           settling.uncompared + "): look at it before you run it again");
	}

	void CompareBytes(size_t i, const Reply &reply, Millis now) {
		auto &c = changes[i];
		const bool whole = reply.kind == Reply::Kind::ANSWERED && reply.http_status == 200 &&
		                   reply.body.size() == c.content->bytes.size();
		if (!whole) {
			// the body of a 2xx is the content of the file: not for a text
			settling.uncompared =
			    reply.kind == Reply::Kind::ANSWERED && reply.http_status < 400
			        ? "Jira's answer " + std::to_string(reply.http_status) + " does not bring all of it"
			        : Why(reply);
			NotCompared(i);
			NewRound(now);
			return;
		}
		if (reply.body != c.content->bytes) {
			settling.over = true;
			Say(i, causes[i] + "; " + NewFileOn(c) + " and size, but another content: look at the attachments of " +
			           KeyOf(c) + " before you run it again");
			return;
		}
		Found(i, NewFileOn(c) + ", size and content");
		c.verification = Verification::MATCHED;
		c.child_id = settling.file;
	}

	//! One page of the search. False if it cannot be used.
	bool Search(const Reply &reply, bool &more) {
		ListedPage listed;
		std::string error;
		if (!ReadListedPage(reply.body, listed, error)) {
			return false;
		}
		for (auto entry : listed.issues) {
			size_t row = 0;
			if (RowOf(entry, options.commit_id, row)) {
				settling.found[row][JsonText(entry, "id")] = JsonText(entry, "key");
			}
		}
		settling.token = listed.page.next_token;
		more = !listed.page.is_last && !settling.token.empty();
		return !more || settling.tokens.insert(settling.token).second;
	}

	//! One page of the comments or worklogs of the issue.
	bool Children(const Step &step, const Reply &reply, bool &more) {
		auto &c = changes[step.changes[0]];
		auto doc = ReadJson(reply.body);
		auto list = JsonMember(JsonRoot(doc), c.op == ChangeOp::COMMENT ? "comments" : "worklogs");
		auto total = JsonMember(JsonRoot(doc), "total");
		if (!yyjson_is_arr(list) || !yyjson_is_uint(total)) {
			return false;
		}
		size_t i, n;
		yyjson_val *child;
		yyjson_arr_foreach(list, i, n, child) {
			size_t row = 0;
			const auto id = JsonText(child, "id");
			if (!id.empty() && RowOf(child, options.commit_id, row)) {
				settling.found[row][id] = Write(child);
			}
		}
		settling.start_at = step.start_at + yyjson_arr_size(list);
		more = yyjson_arr_size(list) > 0 && settling.start_at < yyjson_get_uint(total);
		return true;
	}

	//! After the last page: only then it is known that there is no second one.
	void Assign(bool created_ones) {
		for (auto i : ToSettle()) {
			auto &c = changes[i];
			const auto found = settling.found.find(c.seq);
			if (found == settling.found.end()) {
				continue;
			}
			if (found->second.size() > 1) {
				settling.doubled.insert(i);
				for (auto &one : found->second) {
					if (created_ones) {
						created.push_back(one.first);
					}
				}
				Say(i, causes[i] + "; " + std::to_string(found->second.size()) +
				           (created_ones                ? " issues"
				            : c.op == ChangeOp::COMMENT ? " comments"
				                                        : " worklogs") +
				           " carry its marker, " + RowInJira(c) + ": look at them before you run it again");
				continue;
			}
			const auto &one = *found->second.begin();
			Found(i, "its marker showed that it was made");
			if (created_ones) {
				c.issue_id = one.first;
				c.key = one.second;
				created.push_back(c.issue_id);
			} else {
				c.child_id = one.first;
				Compare(i, c.fields, "{\"fields\":" + one.second + "}");
			}
		}
	}

	// ---- what COMMIT says

	std::string ErrorText(bool strict) const {
		size_t applied = 0, rejected = 0, held_back = 0, unknown = 0, skipped = 0, different = 0;
		size_t lost_creates = 0;
		const StagedChange *lost_file = nullptr;
		const StagedChange *first_rejected = nullptr, *first_held = nullptr, *first_skipped = nullptr;
		for (auto &c : changes) {
			switch (c.status) {
			case ChangeStatus::APPLIED:
				applied++;
				different += c.verification == Verification::DIFFERENT;
				break;
			case ChangeStatus::UNKNOWN:
				unknown++;
				lost_creates += c.op == ChangeOp::INSERT;
				lost_file = c.op == ChangeOp::UPLOAD ? &c : lost_file;
				break;
			case ChangeStatus::REJECTED:
				(c.held_back ? held_back : rejected)++;
				(c.held_back ? first_held : first_rejected) =
				    (c.held_back ? first_held : first_rejected) ? (c.held_back ? first_held : first_rejected) : &c;
				break;
			default:
				skipped++;
				first_skipped = first_skipped ? first_skipped : &c;
				break;
			}
		}
		const auto total = changes.size();
		const auto changes_of = [](size_t n) {
			return std::to_string(n) + (n == 1 ? " change" : " changes");
		};
		//! Every count that is not zero, but the one that the text began with.
		const auto parts = [&](bool with_rejected, bool with_held, bool with_skipped) {
			std::vector<std::string> out;
			if (with_rejected && rejected) {
				out.push_back(Were(rejected) + "rejected");
			}
			if (with_held && held_back) {
				out.push_back(Were(held_back) + "not sent");
			}
			if (with_skipped && skipped) {
				out.push_back(Were(skipped) + "skipped (not sent)");
			}
			return out;
		};
		const auto first = [](const char *what, const StagedChange &c) {
			return std::string(". First") + what + ": " + Name(c) + ": " + WithoutStop(WithoutPrefix(c.error_message));
		};
		if (unknown) {
			auto others = parts(true, true, true);
			if (applied) {
				others.insert(others.begin(), Applied(applied));
			}
			const bool one = unknown == 1;
			std::string text =
			    "The outcome of " + changes_of(unknown) + " is unknown (" + WithoutStop(unknown_cause) + ")";
			text += lost_creates ? std::string(one ? ". It may exist in Jira: do not run it"
			                                       : ". They may exist in Jira: do not run them") +
			                           " again before you have looked for commit " + options.commit_id
			        : lost_file  ? ": " + LookForFile(*lost_file) + ", as that would attach it a second time"
			                     : std::string(one ? ": check the issue before you run it again"
			                                       : ": check the issues before you run them again");
			return Redacted(text + (others.empty() ? "" : ". Of the others, " + Listed(others)) + SEE);
		}
		const auto of_all = [&] {
			auto all = parts(true, true, true);
			if (applied) {
				all.insert(all.begin(), Applied(applied) + NO_ROLLBACK);
			}
			return ". Of " + changes_of(total) + ", " + Listed(all) + SEE;
		};
		//! "3 were applied and stay applied (...), 1 was not sent and 1 was skipped (not sent)"
		const auto rest = [&](std::vector<std::string> others) {
			others.insert(others.begin(), applied ? Applied(applied) + NO_ROLLBACK : std::string("none was applied"));
			return "; " + Listed(others);
		};
		//! Goes on after `next.fix`, if there is one. Never the whole transaction if something of it was applied.
		const auto then = [&](const NextStep &next) {
			if (applied && !skipped) {
				return std::string();
			}
			std::string again = applied ? "send only the skipped changes again" : "run the transaction again";
			if (next.fix.empty()) {
				again[0] = applied ? 'S' : 'R';
			}
			return (next.fix.empty() ? ". " : ", then ") + again + next.when;
		};
		if (applied < total) {
			const auto mend = ". " + options.refused_login.fix + then(options.refused_login);
			if (dead_at_start) {
				return Redacted("Jira did not accept " + Login() + ", so nothing was sent" + mend + of_all());
			}
			if (login_dead) {
				return Redacted("Jira no longer accepts " + Login() + mend + of_all());
			}
			if (!halted.empty() && skipped) {
				const bool nothing = !change_reached && !applied;
				return Redacted((nothing ? "Nothing was sent to Jira: " : "The COMMIT stopped: ") + halted +
				                then(after_halt) + of_all());
			}
			if (!not_started.empty()) {
				return Redacted("COMMIT could not reach Jira, so nothing was sent: " + not_started + of_all());
			}
			if (cancelled) {
				return Redacted("COMMIT was cancelled" + of_all());
			}
		}
		const auto of = " of " + std::to_string(total) + " changes";
		if (rejected) {
			return Redacted("Jira rejected " + std::to_string(rejected) + of + rest(parts(false, true, true)) +
			                first(" rejected", *first_rejected) + SEE);
		}
		if (held_back) {
			return Redacted(std::to_string(held_back) + of + (held_back == 1 ? " was" : " were") + " not sent" +
			                rest(parts(false, false, true)) + first("", *first_held) + SEE);
		}
		if (skipped) {
			return Redacted(std::to_string(skipped) + of + (skipped == 1 ? " was" : " were") + " skipped (not sent)" +
			                rest({}) + first(" skipped", *first_skipped) + SEE);
		}
		if (strict && different) {
			return Redacted("Jira stored " + std::to_string(different) + of + " differently than sent; " +
			                (total == 1 ? "it stays applied, do not run it again"
			                            : "all " + std::to_string(total) + " stay applied, do not run them again") +
			                SEE);
		}
		return std::string();
	}
};

Flush::Flush(std::vector<StagedChange> changes, FlushOptions options)
    : state(new State(std::move(changes), std::move(options))) {
}

Flush::~Flush() = default;

Step Flush::Next(Millis now) {
	return state->Next(now);
}

void Flush::Done(const Step &, const Reply &reply, Millis now) {
	state->Done(reply, now);
}

void Flush::NotStarted(const std::string &why) {
	state->NotStarted(why);
	state->Finish();
}

void Flush::Cancel() {
	state->Cancel();
}

void Flush::GiveUp(const std::string &why) {
	state->GiveUp(why);
}

const std::vector<StagedChange> &Flush::Changes() const {
	return state->changes;
}

std::vector<std::string> Flush::TouchedIssues() const {
	std::vector<std::string> ids;
	for (size_t i = 0; i < state->changes.size(); i++) {
		auto &c = state->changes[i];
		const bool changed = c.status == ChangeStatus::UNKNOWN || (c.status == ChangeStatus::APPLIED && state->sent[i]);
		if (changed && c.op != ChangeOp::INSERT && !c.issue_id.empty()) {
			AddOnce(ids, c.issue_id);
			if (c.op == ChangeOp::LINK) {
				AddOnce(ids, c.linked_id);
			}
		}
	}
	for (auto &id : state->created) {
		AddOnce(ids, id);
	}
	return ids;
}

std::string Flush::ErrorText(bool strict) const {
	return state->ErrorText(strict);
}

} // namespace jira
} // namespace duckdb
