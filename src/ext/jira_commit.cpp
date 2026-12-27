// COMMIT: does what the flush asks for, one request after the other, and tells it what came of each. It decides
// nothing.
#include "jira_write.hpp"

#include "jira_login_text.hpp"
#include "jira_site_write.hpp"
#include "jira_write_api.hpp"

#include "datazoo/http_duckdb/query.hpp"
#include "datazoo/oauth2/oauth2_url_pure.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb_compat.hpp"

#include <algorithm>
#include <thread>

namespace duckdb {
namespace jira {

namespace http = datazoo::http;

namespace {

Value Setting(ClientContext &context, const char *name) {
	Value value;
	duckdb_compat::TryGetContextSetting(context, name, value);
	return value;
}

bool IsOn(ClientContext &context, const char *name) {
	const auto value = Setting(context, name);
	return !value.IsNull() && BooleanValue::Get(value);
}

string WhatOf(std::exception &e) {
	return ErrorData(e).RawMessage();
}

//! The user's wish to stop. After the first one only another Ctrl-C counts: what was lost is still looked for, although
//! the time of max_execution_time stays over.
class Stopping {
public:
	explicit Stopping(ClientContext &context_p) : context(context_p), query(context_p) {
	}
	bool Asked() const {
		return again ? context.IsInterrupted() : query.Stopped();
	}
	bool IsKnown() const {
		return again;
	}
	void Known() {
		context.ClearInterrupt();
		again = true;
	}
	http::Canceller Until(http::TimePoint deadline) const {
		http::Canceller canceller;
		canceller.stopped = [this] {
			return Asked();
		};
		canceller.deadline = deadline;
		return canceller;
	}

private:
	ClientContext &context;
	const http::QueryCanceller query;
	bool again = false;
};

class Executor {
public:
	Executor(ClientContext &context, const Site &site_p, SiteWriter &writer_p, Flush &flush_p, string commit_id_p)
	    : site(site_p), api(CloudWriteApi(site_p.Base())), writer(writer_p), flush(flush_p),
	      commit_id(std::move(commit_id_p)), stopping(context) {
	}

	void Run() {
		while (true) {
			if (!stopping.IsKnown() && stopping.Asked()) {
				flush.Cancel();
				stopping.Known();
			}
			const auto step = flush.Next(Now());
			if (step.kind == Step::Kind::DONE) {
				return;
			}
			const auto reply = Wait(step.wait) ? Do(step) : Cancelled();
			flush.Done(step, reply, Now());
			if (reply.cancelled) {
				stopping.Known();
			}
		}
	}

private:
	Millis Now() const {
		return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
	}

	static Reply NotSent(string cause) {
		Reply reply;
		reply.kind = Reply::Kind::NOT_SENT;
		reply.cause = std::move(cause);
		return reply;
	}
	static Reply Cancelled() {
		auto reply = NotSent("cancelled");
		reply.cancelled = true;
		return reply;
	}

	//! False: stopped meanwhile.
	bool Wait(Millis time) const {
		for (const auto end = Now() + time; Now() < end;) {
			if (stopping.Asked()) {
				return false;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(std::min<Millis>(end - Now(), 50)));
		}
		return true;
	}

	Reply Do(const Step &step) {
		Request request;
		try {
			request = RequestOf(step);
		} catch (std::exception &e) { // so far nothing is out: that is known, and worth more than "unknown"
			return NotSent(WhatOf(e));
		}
		const auto deadline = step.until < 0 ? http::TimePoint::max() : start + std::chrono::milliseconds(step.until);
		const auto canceller = stopping.Until(deadline);
		switch (step.kind) {
		case Step::Kind::SEND:
			return writer.Write(request, canceller, step.look_again);
		case Step::Kind::DOWNLOAD:
			return writer.Download(request, canceller);
		default:
			return writer.Read(request, canceller);
		}
	}

	const StagedChange &First(const Step &step) const {
		return flush.Changes().at(step.changes.at(0));
	}
	std::vector<std::string> Issues(const Step &step) const {
		std::vector<std::string> ids;
		for (auto i : step.changes) {
			auto &change = flush.Changes().at(i);
			ids.push_back(change.issue_id);
			if (step.kind == Step::Kind::READ && change.op == ChangeOp::LINK) { // the other end, too
				ids.push_back(change.linked_id);
			}
		}
		return ids;
	}

	Request RequestOf(const Step &step) {
		switch (step.kind) {
		case Step::Kind::LOGIN:
			return site.Api().Myself();
		case Step::Kind::RIGHTS:
			return api->Permissions(step.project_id);
		case Step::Kind::PROJECT:
			return api->Project(step.project_id);
		case Step::Kind::READ:
		case Step::Kind::READ_BACK:
			return site.Api().Fetch(Issues(step), step.fields);
		case Step::Kind::WAYS:
			return api->Transitions(First(step).issue_id);
		case Step::Kind::READ_MARKERS:
			return api->Marked(Issues(step), step.fields);
		case Step::Kind::FIND_CREATED:
			return api->CreatedLately(step.minutes, step.project_ids, step.page_token);
		case Step::Kind::FIND_CHILD:
			return api->MarkedChildren(First(step).issue_id, First(step).op == ChangeOp::COMMENT, step.start_at);
		case Step::Kind::DOWNLOAD:
			return api->Download(step.attachment_id, step.max_bytes);
		case Step::Kind::SEND:
			return ChangeOf(step);
		default:
			throw InternalException("jira: a step without a request");
		}
	}

	Request ChangeOf(const Step &step) {
		auto &change = First(step);
		switch (change.op) {
		case ChangeOp::INSERT: {
			std::vector<const StagedChange *> rows;
			for (auto i : step.changes) {
				rows.push_back(&flush.Changes().at(i));
			}
			return api->Create(BodyOfCreates(rows, commit_id));
		}
		case ChangeOp::UPDATE:
			return api->Edit(change.issue_id, BodyOfEdit(change), step.silent);
		case ChangeOp::TRANSITION:
			return api->Transit(change.issue_id, BodyOfTransition(change));
		case ChangeOp::DELETE:
			return api->Delete(change.issue_id);
		case ChangeOp::COMMENT:
			return api->Comment(change.issue_id, BodyOfComment(change, commit_id));
		case ChangeOp::WORKLOG:
			return api->Worklog(change.issue_id, BodyOfWorklog(change, commit_id), step.silent);
		case ChangeOp::LINK:
			return api->Link(BodyOfLink(change));
		case ChangeOp::UPLOAD:
			return api->Upload(change.issue_id, BodyOfUpload(step.changes.at(0)));
		default:
			throw InternalException("jira: a change that cannot be sent");
		}
	}

	//! The same body, with the same boundary, if a file goes out again.
	std::shared_ptr<const UploadBody> BodyOfUpload(size_t i) {
		if (!body || body_of != i) {
			auto &change = flush.Changes().at(i);
			body = std::make_shared<UploadBody>(change.filename, change.media_type,
			                                    erpl_web::GenerateSecureRandomToken(16), change.content);
			body_of = i;
		}
		return body;
	}

	const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
	const Site &site;
	const std::unique_ptr<WriteApi> api;
	SiteWriter &writer;
	Flush &flush;
	const string commit_id;
	Stopping stopping;
	std::shared_ptr<const UploadBody> body; //!< of the file that was sent last
	size_t body_of = 0;
};

//! Without the values: they can be 256 MB, and the log stays as long as the connection.
StagedChange ForLog(const StagedChange &change) {
	StagedChange entry;
	entry.seq = change.seq;
	entry.op = change.op;
	entry.table = change.table;
	entry.issue_id = change.issue_id;
	entry.key = change.key;
	entry.summary = change.summary;
	entry.child_id = change.child_id;
	entry.status = change.status;
	entry.verification = change.verification;
	entry.mailed = change.mailed;
	entry.http_status = change.http_status;
	entry.error_message = change.error_message;
	entry.error_detail = change.error_detail;
	return entry;
}

//! Jira deletes an issue with sub-tasks only with its parameter deleteSubtasks, which SQL does not have, and names it
//! when it refuses (J-123): the name of a parameter is in every language.
constexpr const char *SUB_TASKS_ADVICE =
    "The extension never deletes sub-tasks by itself: name them in the same DELETE.";

bool RefusedForSubTasks(const StagedChange &change) {
	return change.op == ChangeOp::DELETE && change.status == ChangeStatus::REJECTED && !change.held_back &&
	       change.error_message.find("deleteSubtasks") != string::npos;
}

} // namespace

string FlushStaged(ClientContext &context, JiraTransaction &transaction) {
	CommitLog log;
	// whatever happens from here on, the log is not that of the COMMIT before
	RememberCommit(context, log);
	// none if no statement changed anything
	const auto site = transaction.site;
	auto options = std::move(transaction.options);
	bool strict = false;
	std::unique_ptr<SiteWriter> writer;
	string mistake;
	try {
		options.commit_id = UUID::ToString(UUID::GenerateRandomUUID());
		options.notify_users = IsOn(context, "jira_notify_users");
		options.max_retries = static_cast<int>(Setting(context, "jira_max_retries").GetValue<int64_t>());
		options.max_wait = Setting(context, "jira_max_retry_wait").GetValue<int64_t>() * 1000;
		strict = IsOn(context, "jira_strict_writes");
		if (site) {
			const auto &login = site->Login();
			options.refused_login =
			    AfterRefusedLogin({LoginKindOf(login.provider), login.secret_name, login.granted_scope});
			options.redact = site->Redactor();
			writer.reset(new SiteWriter(context, site));
			options.account_id = writer->AccountId();
		}
	} catch (std::exception &e) {
		mistake = WhatOf(e);
	}
	log.commit_id = options.commit_id;
	log.site = options.site;
	Flush flush(std::move(transaction.staged), std::move(options));
	try {
		if (writer) {
			Executor(context, *site, *writer, flush, log.commit_id).Run();
		} else {
			flush.NotStarted(mistake);
		}
	} catch (std::exception &e) {
		flush.GiveUp(WhatOf(e));
	} catch (...) { // NOLINT
		flush.GiveUp("an unknown error");
	}
	if (site) {
		site->Recent().Remember(flush.TouchedIssues(), std::chrono::steady_clock::now());
	}
	bool sub_tasks = false;
	for (auto &change : flush.Changes()) {
		log.changes.push_back(ForLog(change));
		if (RefusedForSubTasks(change)) {
			sub_tasks = true;
			auto &message = log.changes.back().error_message;
			message += string(message.back() == '.' ? " " : ". ") + SUB_TASKS_ADVICE;
		}
	}
	RememberCommit(context, std::move(log));
	auto text = flush.ErrorText(strict);
	if (sub_tasks && !text.empty()) {
		text += string(". ") + SUB_TASKS_ADVICE;
	}
	return text;
}

} // namespace jira
} // namespace duckdb
