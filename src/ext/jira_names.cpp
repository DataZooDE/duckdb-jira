// The lists of names and the verdicts of /jql/parse, kept per login. Only one request is under way for the same thing:
// who asks meanwhile waits for it and gets its answer or its error. No lock is held while a request runs.
#include "jira_names.hpp"

#include "jira_ids.hpp"
#include "jira_json.hpp"
#include "jira_metadata.hpp"

#include "datazoo/http_duckdb/query.hpp"
#include "duckdb_compat.hpp"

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

namespace {

constexpr int64_t LISTS_KEPT_SECONDS = 60; // a status created meanwhile can share a name

using Ids = std::map<std::string, std::vector<std::string>>; // name shown to all ids that show it
using Keys = std::map<std::string, std::string>;             // project key to id

std::chrono::steady_clock::time_point Now() {
	return std::chrono::steady_clock::now() + std::chrono::seconds(names_seconds_ahead.load());
}

//! A request that is under way. Landed with neither value nor error: its query was interrupted.
template <class T>
struct Flight {
	std::mutex lock;
	std::condition_variable landed;
	bool done = false;
	std::shared_ptr<const T> value;
	std::exception_ptr error;
};

//! One thing that is remembered. Guarded by the lock of its Cache.
template <class T>
struct Slot {
	std::shared_ptr<const T> value;
	std::chrono::steady_clock::time_point at;
	std::shared_ptr<Flight<T>> flight;
};

//! Replaced as a whole by Clear: what is under way then lands in the old one.
struct Cache {
	std::mutex lock;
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

template <class T>
Claim<T> Take(Cache &cache, Slot<T> &slot, int64_t kept_seconds) {
	std::lock_guard<std::mutex> guard(cache.lock);
	const auto age = std::chrono::duration_cast<std::chrono::seconds>(Now() - slot.at).count();
	Claim<T> claim;
	if (slot.value && age < kept_seconds) {
		claim.value = slot.value;
		return claim;
	}
	claim.mine = !slot.flight;
	if (claim.mine) {
		slot.flight = std::make_shared<Flight<T>>();
	}
	claim.flight = slot.flight;
	return claim;
}

//! The end of a flight of one's own. asked_at: a value is as old as the question.
template <class T>
void Land(Cache &cache, Slot<T> &slot, std::chrono::steady_clock::time_point asked_at, std::shared_ptr<const T> value,
          std::exception_ptr error = nullptr) {
	std::shared_ptr<Flight<T>> flight;
	{
		std::lock_guard<std::mutex> guard(cache.lock);
		flight = std::move(slot.flight);
		slot.flight.reset();
		if (value) {
			slot.value = value;
			slot.at = asked_at;
		}
	}
	std::lock_guard<std::mutex> guard(flight->lock);
	flight->done = true;
	flight->value = std::move(value);
	flight->error = error;
	flight->landed.notify_all();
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
		std::rethrow_exception(flight.error);
	}
	return flight.value;
}

template <class T, class LOAD>
std::shared_ptr<const T> Remembered(ClientContext &context, Cache &cache, Slot<T> &slot, LOAD load) {
	while (true) {
		const auto claim = Take(cache, slot, LISTS_KEPT_SECONDS);
		if (claim.value) {
			return claim.value;
		}
		if (!claim.mine) {
			if (auto value = Await(context, *claim.flight)) {
				return value;
			}
			continue;
		}
		const auto asked_at = Now();
		try {
			std::shared_ptr<const T> value = std::make_shared<T>(load());
			Land(cache, slot, asked_at, value);
			return value;
		} catch (const InterruptException &) { // this query's alone
			Land<T>(cache, slot, asked_at, nullptr);
			throw;
		} catch (...) {
			Land<T>(cache, slot, asked_at, nullptr, std::current_exception());
			throw;
		}
	}
}

//! "GET /rest/api/3/status", for error texts.
std::string Named(const Request &request) {
	return request.method + " " + request.target.substr(0, request.target.find('?'));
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
			throw IOException("Jira answered " + Named(request) + " without a list");
		}
		const auto before = seen.size();
		size_t i, n;
		yyjson_val *entry;
		yyjson_arr_foreach(values, i, n, entry) {
			const auto id = JsonText(entry, "id");
			uint64_t number;
			if (!ParseIssueId(id, number) || (seen.insert(id).second && !add(entry, id))) {
				throw IOException("Jira answered " + Named(request) + " with an entry without an id or a name");
			}
		}
		if (whole || yyjson_arr_size(values) == 0) {
			return;
		}
		if (seen.size() == before) {
			throw IOException("Jira brought the same entries twice for " + Named(request));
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

//! The lists that the filters need: of names by field id, and the projects.
void Needed(const Pred &pred, std::set<std::string> &names, bool &projects) {
	for (auto &child : pred.children) {
		Needed(child, names, projects);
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
	projects = projects || (pred.part == FieldPart::KEY && pred.field_id == "project");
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
			throw IOException("Jira answered " + Named(request) + " without a verdict for each query");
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
	std::set<std::string> fields;
	bool projects = false;
	for (auto &filter : filters) {
		Needed(filter, fields, projects);
	}
	const auto cache = state->Current();
	SiteFacts facts;
	facts.empty_resolution = true; // measured (M-4); what sprint functions find is not (M-16)
	if (projects) {
		const auto keys = Remembered(context, *cache, cache->projects, [&]() { return ReadProjects(context, site); });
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
	const auto slot_of = [&](const std::string &term) -> Slot<bool> & {
		std::lock_guard<std::mutex> guard(cache->lock);
		return cache->verdicts[term]; // stays where it is while others are added
	};

	vector<bool> verdicts(terms.size());
	std::vector<size_t> open;
	for (size_t i = 0; i < terms.size(); i++) {
		open.push_back(i);
	}
	// again for what another query was to ask and was interrupted
	while (!open.empty()) {
		std::vector<Claim<bool>> claims;
		std::vector<std::string> mine;
		for (auto i : open) {
			claims.push_back(Take(*cache, slot_of(terms[i]), kept));
			if (claims.back().mine) {
				mine.push_back(terms[i]);
			}
		}
		bool unknown_field = false;
		if (!mine.empty()) {
			const auto asked_at = Now();
			const auto land_all = [&](const std::vector<bool> *good, std::exception_ptr error) {
				for (size_t i = 0; i < mine.size(); i++) {
					Land<bool>(*cache, slot_of(mine[i]), asked_at, good ? std::make_shared<bool>((*good)[i]) : nullptr,
					           error);
				}
			};
			try {
				const auto good = Parse(context, site, mine, unknown_field);
				land_all(&good, nullptr);
			} catch (const InterruptException &) {
				land_all(nullptr, nullptr);
				throw;
			} catch (...) {
				land_all(nullptr, std::current_exception());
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

} // namespace jira
} // namespace duckdb
