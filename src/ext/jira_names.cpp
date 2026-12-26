// The lists of names and the verdicts of /jql/parse, kept per login. Only one request is under way for the same thing:
// who asks meanwhile waits for it and gets its answer or its error. No lock is held while a request runs.
#include "jira_names.hpp"

#include "jira_ids.hpp"
#include "jira_json.hpp"
#include "jira_metadata.hpp"

#include "datazoo/http_duckdb/query.hpp"
#include "duckdb_compat.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace jira {

//! For test/duckdb/test_names.cpp, which must not wait a minute.
std::atomic<int64_t> names_seconds_ahead {0};
std::atomic<size_t> names_verdicts_kept {0};

namespace {

constexpr int64_t LISTS_KEPT_SECONDS = 60; // a status created meanwhile can share a name

using Ids = std::map<std::string, std::vector<std::string>>; // name shown to all ids that show it
using Keys = std::map<std::string, std::string>;             // project key to id

std::chrono::steady_clock::time_point Now() {
	return std::chrono::steady_clock::now() + std::chrono::seconds(names_seconds_ahead.load());
}

int64_t AgeInSeconds(std::chrono::steady_clock::time_point at) {
	return std::chrono::duration_cast<std::chrono::seconds>(Now() - at).count();
}

//! A request that is under way. Landed with neither value nor error: its query was interrupted.
template <class T>
struct Flight {
	std::mutex lock;
	std::condition_variable landed;
	bool done = false;
	uint64_t number = 0; // of all flights of its Cache, in the order they began
	std::shared_ptr<const T> value;
	std::shared_ptr<const ErrorData> error;
};

//! One thing that is remembered. Guarded by the lock of its Cache.
template <class T>
struct Slot {
	std::shared_ptr<const T> value;
	uint64_t number = 0; // of the flight that brought the value
	std::chrono::steady_clock::time_point at;
	std::shared_ptr<Flight<T>> flight;
};

//! Replaced as a whole by Clear: what is under way then lands in the old one.
struct Cache {
	std::mutex lock; // for all that follows
	uint64_t flights = 0;
	Slot<Ids> statuses, issue_types, priorities, resolutions;
	Slot<Keys> projects;
	std::map<std::string, Slot<bool>> verdicts; // by term
};

//! What a slot has for one who asks now: a value, or a flight that is his to make or to wait for.
template <class T>
struct Claim {
	std::shared_ptr<const T> value;
	std::shared_ptr<Flight<T>> flight;
	bool mine = false;
};

//! The caller holds the lock of the cache. A value of a flight up to `after` does not count.
template <class T>
Claim<T> Take(Cache &cache, Slot<T> &slot, int64_t kept_seconds, uint64_t after = 0) {
	Claim<T> claim;
	if (slot.value && slot.number > after && AgeInSeconds(slot.at) < kept_seconds) {
		claim.value = slot.value;
		return claim;
	}
	claim.mine = !slot.flight;
	if (claim.mine) {
		slot.flight = std::make_shared<Flight<T>>();
		slot.flight->number = ++cache.flights;
	}
	claim.flight = slot.flight;
	return claim;
}

//! Ends the flight of a slot, under the lock of the cache. asked_at: a value is as old as the question. Then Publish.
template <class T>
std::shared_ptr<Flight<T>> Store(Slot<T> &slot, std::chrono::steady_clock::time_point asked_at,
                                 const std::shared_ptr<const T> &value) {
	auto flight = std::move(slot.flight);
	slot.flight.reset();
	if (value) {
		slot.value = value;
		slot.number = flight->number;
		slot.at = asked_at;
	}
	return flight;
}

//! Tells those who wait.
template <class T>
void Publish(Flight<T> &flight, std::shared_ptr<const T> value, std::shared_ptr<const ErrorData> error) {
	std::lock_guard<std::mutex> guard(flight.lock);
	flight.done = true;
	flight.value = std::move(value);
	flight.error = std::move(error);
	flight.landed.notify_all();
}

//! The end of a flight of one's own.
template <class T>
void Land(Cache &cache, Slot<T> &slot, std::chrono::steady_clock::time_point asked_at, std::shared_ptr<const T> value,
          std::shared_ptr<const ErrorData> error = nullptr) {
	std::shared_ptr<Flight<T>> flight;
	{
		std::lock_guard<std::mutex> guard(cache.lock);
		flight = Store(slot, asked_at, value);
	}
	Publish(*flight, std::move(value), std::move(error));
}

//! What those who wait get of a failure: a copy, so that no two threads hold one exception. Nothing if the query was
//! interrupted, which is its own affair.
std::shared_ptr<const ErrorData> Shareable(const std::exception &e) {
	auto error = std::make_shared<ErrorData>(e);
	if (error->Type() == ExceptionType::INTERRUPT) {
		return nullptr;
	}
	return error;
}

//! Another query's answer or error; nullptr if that query was interrupted, so that one has to ask again.
template <class T>
std::shared_ptr<const T> Await(ClientContext &context, Flight<T> &flight) {
	const datazoo::http::QueryCanceller canceller(context);
	std::unique_lock<std::mutex> guard(flight.lock);
	while (!flight.done) {
		canceller.Check();
		flight.landed.wait_for(guard, std::chrono::milliseconds(50));
	}
	if (flight.error) {
		flight.error->Throw(); // an exception of one's own
	}
	return flight.value;
}

//! The value of a slot, asked for if there is none that is young and of a flight after `after`.
template <class T, class LOAD>
std::shared_ptr<const T> Remembered(ClientContext &context, Cache &cache, Slot<T> &slot, LOAD load,
                                    uint64_t after = 0) {
	while (true) {
		Claim<T> claim;
		{
			std::lock_guard<std::mutex> guard(cache.lock);
			claim = Take(cache, slot, LISTS_KEPT_SECONDS, after);
		}
		if (claim.value) {
			return claim.value;
		}
		if (!claim.mine) {
			auto value = Await(context, *claim.flight);
			if (value && claim.flight->number > after) {
				return value;
			}
			continue;
		}
		const auto asked_at = Now();
		try {
			std::shared_ptr<const T> value = std::make_shared<T>(load());
			Land(cache, slot, asked_at, value);
			return value;
		} catch (const std::exception &e) {
			Land<T>(cache, slot, asked_at, nullptr, Shareable(e));
			throw;
		} catch (...) {
			Land<T>(cache, slot, asked_at, nullptr);
			throw;
		}
	}
}

//! "GET /rest/api/3/status", for error texts.
std::string Named(const Site &site, const Request &request) {
	return request.method + " " + site.Base().Shown(request.target);
}

//! Calls `add` for each entry of a list, once per id; it says whether the entry has what is needed. A list of pages
//! ends only at an empty one. Throws rather than bring a part.
void ReadList(ClientContext &context, Site &site, SiteList what,
              const std::function<bool(yyjson_val *entry, const std::string &id)> &add) {
	const bool whole = what == SiteList::STATUSES || what == SiteList::ISSUE_TYPES; // a plain list, without pages
	std::set<std::string> seen;
	for (size_t start = 0;;) {
		const auto request = site.Api().List(what, start);
		const auto answer = site.Send(context, request);
		if (!site.Proven(answer)) { // a list for nobody can lack entries
			site.ProveLogin(context, answer.Header("x-aaccountid"));
		}
		const auto doc = ReadJson(answer.body);
		const auto values = whole ? JsonRoot(doc) : JsonMember(JsonRoot(doc), "values");
		if (!yyjson_is_arr(values)) {
			throw IOException("Jira answered " + Named(site, request) + " without a list");
		}
		const auto before = seen.size();
		size_t i, n;
		yyjson_val *entry;
		yyjson_arr_foreach(values, i, n, entry) {
			const auto id = JsonText(entry, "id");
			uint64_t number;
			if (!ParseIssueId(id, number) || (seen.insert(id).second && !add(entry, id))) {
				throw IOException("Jira answered " + Named(site, request) + " with an entry without an id or a name");
			}
		}
		if (whole || yyjson_arr_size(values) == 0) {
			return;
		}
		if (seen.size() == before) {
			throw IOException("Jira brought the same entries twice for " + Named(site, request));
		}
		start += yyjson_arr_size(values);
	}
}

Ids ReadNames(ClientContext &context, Site &site, SiteList what) {
	Ids ids;
	ReadList(context, site, what, [&](yyjson_val *entry, const std::string &id) {
		const auto name = JsonText(entry, "name");
		if (!name.empty()) {
			ids[name].push_back(id);
		}
		return !name.empty();
	});
	return ids;
}

Keys ReadProjects(ClientContext &context, Site &site) {
	Keys projects;
	ReadList(context, site, SiteList::PROJECTS, [&](yyjson_val *entry, const std::string &id) {
		const auto key = JsonText(entry, "key");
		if (!key.empty()) {
			projects[key] = id;
		}
		return !key.empty();
	});
	return projects;
}

//! The lists that the filters need: of names by field id, and the projects if there are keys to look up.
void Needed(const Pred &pred, std::set<std::string> &names, std::set<std::string> &project_keys) {
	for (auto &child : pred.children) {
		Needed(child, names, project_keys);
	}
	if (pred.op != PredOp::EQ && pred.op != PredOp::IN) {
		return; // nothing else compares a name or a key that is sent
	}
	// an id too: whether it is the name of another entry is asked of ids_of, as JQL could take it for that
	if ((pred.part == FieldPart::NAME || pred.part == FieldPart::ID) &&
	    (pred.field_id == "status" || pred.field_id == "issuetype" || pred.field_id == "priority" ||
	     pred.field_id == "resolution")) {
		names.insert(pred.field_id);
	}
	if (pred.part == FieldPart::KEY && pred.field_id == "project") {
		project_keys.insert(pred.values.begin(), pred.values.end());
	}
}

std::shared_ptr<const Ids> NamesOf(ClientContext &context, Site &site, Cache &cache, const std::string &field_id) {
	const auto read = [&](Slot<Ids> &slot, SiteList what) {
		return Remembered(context, cache, slot, [&]() { return ReadNames(context, site, what); });
	};
	if (field_id == "status") {
		return read(cache.statuses, SiteList::STATUSES);
	}
	if (field_id == "issuetype") {
		return read(cache.issue_types, SiteList::ISSUE_TYPES);
	}
	if (field_id == "priority") {
		return read(cache.priorities, SiteList::PRIORITIES);
	}
	return read(cache.resolutions, SiteList::RESOLUTIONS);
}

bool IsEmptyList(yyjson_val *value) {
	return !value || (yyjson_is_arr(value) && yyjson_arr_size(value) == 0);
}

//! One request for all the terms. A term is good if Jira read it and has nothing to say about it.
std::vector<bool> Parse(ClientContext &context, Site &site, const std::vector<std::string> &terms,
                        bool &unknown_field) {
	const auto request = site.Api().CheckJql(terms);
	const auto answer = site.Send(context, request);
	const auto doc = ReadJson(answer.body);
	const auto queries = JsonMember(JsonRoot(doc), "queries");
	std::vector<bool> good;
	for (size_t i = 0; i < terms.size(); i++) {
		const auto query = yyjson_arr_get(queries, i);
		if (yyjson_arr_size(queries) != terms.size() || JsonText(query, "query") != terms[i]) {
			throw IOException("Jira answered " + Named(site, request) + " without a verdict for each query");
		}
		const auto errors = JsonMember(query, "errors");
		good.push_back(yyjson_is_obj(JsonMember(query, "structure")) && IsEmptyList(errors) &&
		               IsEmptyList(JsonMember(query, "warnings")));
		size_t e, n;
		yyjson_val *error;
		yyjson_arr_foreach(errors, e, n, error) {
			const auto text = JsonText(error);
			unknown_field =
			    unknown_field || (text.rfind("Field '", 0) == 0 && text.find("' does not exist") != std::string::npos);
		}
	}
	return good;
}

//! Stores the verdicts of one request, and drops those that are too old: a long session must not keep them all. Terms
//! with a flight stay. `good`: null if the request failed.
void LandVerdicts(Cache &cache, const std::vector<std::string> &terms, const std::vector<bool> *good,
                  std::shared_ptr<const ErrorData> error, std::chrono::steady_clock::time_point asked_at,
                  int64_t kept_seconds) {
	std::vector<std::shared_ptr<const bool>> values(terms.size());
	std::vector<std::shared_ptr<Flight<bool>>> flights;
	{
		std::lock_guard<std::mutex> guard(cache.lock);
		for (size_t i = 0; i < terms.size(); i++) {
			if (good) {
				values[i] = std::make_shared<bool>((*good)[i]);
			}
			flights.push_back(Store(cache.verdicts[terms[i]], asked_at, values[i]));
		}
		for (auto it = cache.verdicts.begin(); it != cache.verdicts.end();) {
			const auto &slot = it->second;
			const bool dead = !slot.flight && (!slot.value || AgeInSeconds(slot.at) >= kept_seconds);
			it = dead ? cache.verdicts.erase(it) : std::next(it);
		}
		names_verdicts_kept = cache.verdicts.size();
	}
	for (size_t i = 0; i < terms.size(); i++) {
		Publish(*flights[i], values[i], error);
	}
}

} // namespace

struct SiteNames::State {
	std::mutex lock; // for `cache`
	std::shared_ptr<Cache> cache = std::make_shared<Cache>();

	std::shared_ptr<Cache> Current() {
		std::lock_guard<std::mutex> guard(lock);
		return cache;
	}
};

// Does not throw: a Site makes one before anybody asks for names.
SiteNames::SiteNames() : state(new State()) {
}

SiteNames::~SiteNames() = default;

SiteFacts SiteNames::Facts(ClientContext &context, Site &site, const vector<Pred> &filters) {
	std::set<std::string> fields, wanted_keys;
	for (auto &filter : filters) {
		Needed(filter, fields, wanted_keys);
	}
	const auto cache = state->Current();
	uint64_t before; // flights up to this one began before this call
	{
		std::lock_guard<std::mutex> guard(cache->lock);
		before = cache->flights;
	}
	SiteFacts facts;
	facts.empty_resolution = true; // measured (M-4); what sprint functions find is not (M-16)
	if (!wanted_keys.empty()) {
		const auto read = [&]() {
			return ReadProjects(context, site);
		};
		auto keys = Remembered(context, *cache, cache->projects, read);
		// A key that the list lacks may be a new project's, and Jira would not be asked for its issues. So the list
		// must be one that was read during this call.
		const auto lacking = [&](const std::string &key) {
			return !keys->count(key);
		};
		if (std::any_of(wanted_keys.begin(), wanted_keys.end(), lacking)) {
			keys = Remembered(context, *cache, cache->projects, read, before);
		}
		// no project at all is taken for unknown, not for a site where every key finds nothing
		if (!keys->empty()) {
			facts.project_id = [keys](const std::string &key, std::string &id) {
				const auto found = keys->find(key);
				if (found == keys->end()) {
					return false;
				}
				id = found->second;
				return true;
			};
		}
	}
	// In another language a name of a list may not be the one an issue shows (M-21 is open).
	if (!fields.empty() && site.Me(context).locale.rfind("en", 0) == 0) {
		std::map<std::string, std::shared_ptr<const Ids>> lists;
		bool complete = true;
		for (auto &field : fields) {
			lists[field] = NamesOf(context, site, *cache, field);
			complete = complete && !lists[field]->empty();
		}
		// false from ids_of also means "no entry has this name", which an empty list cannot say
		if (!complete) {
			return facts;
		}
		facts.ids_of = [lists](const std::string &field_id, const std::string &name, std::vector<std::string> &ids) {
			const auto list = lists.find(field_id);
			if (list == lists.end()) {
				return false;
			}
			const auto found = list->second->find(name);
			if (found == list->second->end()) {
				return false;
			}
			ids = found->second;
			return true;
		};
	}
	return facts;
}

vector<bool> SiteNames::Check(ClientContext &context, Site &site, const vector<string> &terms) {
	Value ttl;
	duckdb_compat::TryGetContextSetting(context, "jira_metadata_ttl", ttl);
	const auto kept = ttl.GetValue<int64_t>(); // the setting refuses NULL
	const auto cache = state->Current();
	vector<bool> verdicts(terms.size());
	std::vector<size_t> open;
	for (size_t i = 0; i < terms.size(); i++) {
		open.push_back(i);
	}
	// again for what another query was to ask and was interrupted
	while (!open.empty()) {
		std::vector<Claim<bool>> claims;
		std::vector<std::string> mine;
		{
			std::lock_guard<std::mutex> guard(cache->lock);
			for (auto i : open) {
				claims.push_back(Take(*cache, cache->verdicts[terms[i]], kept));
				if (claims.back().mine) {
					mine.push_back(terms[i]);
				}
			}
		}
		bool unknown_field = false;
		if (!mine.empty()) {
			const auto asked_at = Now();
			const auto land_all = [&](const std::vector<bool> *good, std::shared_ptr<const ErrorData> error) {
				LandVerdicts(*cache, mine, good, error, asked_at, kept);
			};
			try {
				const auto good = Parse(context, site, mine, unknown_field);
				land_all(&good, nullptr);
			} catch (const std::exception &e) {
				land_all(nullptr, Shareable(e));
				throw;
			} catch (...) {
				land_all(nullptr, nullptr);
				throw;
			}
		}
		std::vector<size_t> again;
		for (size_t n = 0; n < open.size(); n++) {
			auto value = claims[n].value ? claims[n].value : Await(context, *claims[n].flight);
			if (value) {
				verdicts[open[n]] = *value;
			} else {
				again.push_back(open[n]);
			}
		}
		open = std::move(again);
		if (unknown_field) { // it may have been renamed
			MetadataOf(context, site, RichText::TEXT, true);
		}
	}
	return verdicts;
}

void SiteNames::Clear() {
	auto fresh = std::make_shared<Cache>();
	std::lock_guard<std::mutex> guard(state->lock);
	state->cache = std::move(fresh);
}

// ------------------------------------------------------------------ users

namespace {

//! False: this login may not list them.
bool ReadActiveUsers(ClientContext &context, Site &site, std::map<string, vector<string>> &active) {
	std::set<std::string> seen;
	for (size_t start = 0;;) {
		const auto request = site.Api().List(SiteList::USERS, start);
		auto answer = site.Ask(context, request);
		if (answer.status == 403) {
			site.CheckAnswer(answer); // a login that failed is another matter
			return false;
		}
		site.CheckAnswer(request, answer);
		if (!site.Proven(answer)) {
			site.ProveLogin(context, answer.Header("x-aaccountid"));
		}
		const auto doc = ReadJson(answer.body);
		const auto users = JsonRoot(doc);
		if (!yyjson_is_arr(users)) {
			throw IOException("Jira answered " + Named(site, request) + " without a list");
		}
		if (yyjson_arr_size(users) == 0) { // only an empty page ends it
			return true;
		}
		const auto before = seen.size();
		size_t i, n;
		yyjson_val *user;
		yyjson_arr_foreach(users, i, n, user) {
			const auto id = JsonText(user, "accountId");
			if (id.empty()) {
				throw IOException("Jira answered " + Named(site, request) + " with a user without an id");
			}
			if (seen.insert(id).second && yyjson_is_true(JsonMember(user, "active"))) {
				active[JsonText(user, "displayName")].push_back(id);
			}
		}
		if (seen.size() == before) {
			throw IOException("Jira brought the same users twice for " + Named(site, request));
		}
		start += yyjson_arr_size(users);
	}
}

} // namespace

bool UserNames::Find(ClientContext &context, Site &site, const string &name, WrittenValue::Part &id, string &mistake) {
	if (!read) {
		forbidden = !ReadActiveUsers(context, site, active);
		read = true;
	}
	if (forbidden) {
		mistake = "secret '" + site.Login().secret_name + "' may not list the users, so '" + name +
		          "' cannot be looked up. Write {'id': '<account id>'}; it is in assignee.id and reporter.id of the "
		          "issues of that user";
		return false;
	}
	const auto found = active.find(name);
	const auto count = found == active.end() ? 0 : found->second.size();
	if (count != 1) {
		mistake = (count == 0 ? "no active user is" : to_string(count) + " active users are") + " named '" + name +
		          "'. Write {'id': '<account id>'}; the ids are in the table users";
		return false;
	}
	id.null = false;
	id.text = found->second[0];
	return true;
}

bool UserNames::Resolve(ClientContext &context, Site &site, const FieldColumn &column, WrittenValue &value,
                        string &mistake) {
	const auto is_name = [](const WrittenValue::Part &part) {
		return !part.null && !part.text.empty();
	};
	if (column.kind == FieldKind::USER) {
		return !value.id.null || !is_name(value.name) || Find(context, site, value.name.text, value.id, mistake);
	}
	if (column.kind != FieldKind::USER_LIST || !value.ids_null || value.names_null ||
	    !std::all_of(value.names.begin(), value.names.end(), is_name)) {
		return true; // nothing to look up, or something that EncodeField refuses
	}
	std::vector<WrittenValue::Part> ids(value.names.size());
	for (size_t i = 0; i < ids.size(); i++) {
		if (!Find(context, site, value.names[i].text, ids[i], mistake)) {
			return false;
		}
	}
	value.ids = std::move(ids);
	value.ids_null = false;
	return true;
}

} // namespace jira
} // namespace duckdb
