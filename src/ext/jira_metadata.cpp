// The fields of a site as the columns of the issues table, read with GET /field and kept per login.
#include "jira_metadata.hpp"

#include "datazoo/http_duckdb/query.hpp"
#include "duckdb_compat.hpp"

#include <atomic>
#include <map>
#include <mutex>

namespace duckdb {
namespace jira {

namespace {

//! What MetadataOf hands out: the columns, and for jira_describe their schema.type.
struct DescribedMetadata : public Metadata {
	vector<string> jira_types; // empty for a column that has none
};

struct Loaded {
	shared_ptr<const Metadata> plain, documents; // RichText::TEXT and ADF
	uint64_t load = 0;                           // which load brought them; 0: none yet
	std::chrono::steady_clock::time_point at;
};

shared_ptr<const Metadata> Build(const vector<FieldColumn> &columns, const vector<string> &jira_types,
                                 RichText rich_text, uint64_t generation) {
	auto metadata = make_shared_ptr<DescribedMetadata>();
	metadata->columns = columns;
	metadata->jira_types = jira_types;
	metadata->generation = generation;
	for (auto &column : columns) {
		metadata->types.push_back(TypeOf(column.kind, rich_text));
	}
	return std::move(metadata);
}

Loaded Read(ClientContext &context, Site &site, uint64_t load) {
	const auto request = site.Api().Fields();
	const auto answer = site.Send(context, request);
	if (!site.Proven(answer)) { // nobody sees fewer fields
		site.ProveLogin(context, answer.Header("x-aaccountid"));
	}
	std::vector<FieldMeta> fields;
	std::string error;
	if (!ParseFields(answer.body, fields, error)) {
		throw IOException("Jira answered GET /rest/api/3/field with what cannot be read: " + error);
	}
	std::map<std::string, std::string> types;
	for (auto &field : fields) {
		types[field.id] = field.type;
	}
	// id and key stand beside the fields of an issue, not among them
	vector<FieldColumn> columns {{"id", "id", "ID", FieldKind::TEXT}, {"key", "key", "Key", FieldKind::TEXT}};
	for (auto &column : BuildColumns(fields)) {
		columns.push_back(column);
	}
	vector<string> jira_types;
	for (auto &column : columns) {
		jira_types.push_back(types[column.field_id]);
	}
	Loaded loaded;
	loaded.plain = Build(columns, jira_types, RichText::TEXT, load);
	loaded.documents = Build(columns, jira_types, RichText::ADF, load);
	loaded.load = load;
	loaded.at = std::chrono::steady_clock::now();
	return loaded;
}

int64_t Ttl(ClientContext &context) {
	Value value;
	duckdb_compat::TryGetContextSetting(context, "jira_metadata_ttl", value);
	return value.GetValue<int64_t>(); // the setting refuses NULL
}

} // namespace

const vector<string> &JiraTypesOf(const Metadata &metadata) {
	return static_cast<const DescribedMetadata &>(metadata).jira_types;
}

struct SiteColumns::State {
	std::timed_mutex loading; // held while a request is under way, so that others wait for its answer
	std::atomic<uint64_t> started {0};
	std::mutex lock; // for `loaded`; never held while a request is under way
	Loaded loaded;
};

// Does not throw: a Site makes one before anybody asks for columns.
SiteColumns::SiteColumns() : state(new State()) {
}

SiteColumns::~SiteColumns() = default;

shared_ptr<const Metadata> MetadataOf(ClientContext &context, Site &site, RichText rich_text, bool fresh) {
	auto &state = *site.Columns().state;
	const auto ttl = Ttl(context);
	const auto before = state.started.load(); // a load that starts after this is fresh for this call
	auto usable = [&]() -> shared_ptr<const Metadata> {
		std::lock_guard<std::mutex> guard(state.lock);
		auto &loaded = state.loaded;
		const auto age = std::chrono::steady_clock::now() - loaded.at;
		const bool young = std::chrono::duration_cast<std::chrono::seconds>(age).count() < ttl;
		if (!loaded.load || (loaded.load <= before && (fresh || !young))) {
			return nullptr;
		}
		return rich_text == RichText::ADF ? loaded.documents : loaded.plain;
	};
	if (auto metadata = usable()) {
		return metadata;
	}
	const datazoo::http::QueryCanceller canceller(context);
	std::unique_lock<std::timed_mutex> loading(state.loading, std::defer_lock);
	while (!loading.try_lock_for(std::chrono::milliseconds(50))) {
		canceller.Check();
	}
	if (auto metadata = usable()) {
		return metadata;
	}
	const auto loaded = Read(context, site, ++state.started);
	std::lock_guard<std::mutex> guard(state.lock);
	state.loaded = loaded;
	return rich_text == RichText::ADF ? loaded.documents : loaded.plain;
}

} // namespace jira
} // namespace duckdb
