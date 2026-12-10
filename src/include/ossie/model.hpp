#pragma once

#include "duckdb.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/parser/parsed_expression.hpp"

namespace duckdb {
namespace ossie {

//! `ai_context` contains vocabulary for LLM consumers. An agent can discover what it can ask for by reading synonyms.
struct AIContext {
	vector<string> synonyms;
	string instructions;
	vector<string> examples;
};

struct ModelExpression {
	string dialect;
	// the sql fragment as written in the spec, used for error messages
	string sql;
	unique_ptr<ParsedExpression> tree;
	vector<string> available_dialects;

	// `tree` is a unique_ptr, which would make every enclosing type (Field, Dataset, Model)
	// move-only. That breaks MSVC: std::vector reallocation uses move_if_noexcept, and Dataset's
	// implicit move is potentially-throwing because it holds a case_insensitive_map_t (an
	// unordered_map, whose move is not noexcept in MSVC's STL). MSVC therefore falls back to the
	// copy path and fails to compile with "attempting to reference a deleted function", while
	// libc++ and libstdc++ pick move and build fine.
	//
	// Rather than hand-write noexcept moves on three structs (and have to remember to update them
	// whenever a member is added), give the one type that owns the pointer a deep-copying copy
	// constructor. Everything above it then gets correct implicit copy and move operations.
	// Copies only happen on vector reallocation, where cloning a handful of expression trees is
	// irrelevant next to parsing them in the first place.
	//
	// Do NOT "fix" this by writing `noexcept = default` on the moves: when the implicit exception
	// specification disagrees, C++17 defines the defaulted function as deleted, which reintroduces
	// the same error by a longer route.
	ModelExpression() = default;
	ModelExpression(ModelExpression &&) = default;
	ModelExpression &operator=(ModelExpression &&) = default;
	ModelExpression(const ModelExpression &other)
	    : dialect(other.dialect), sql(other.sql), tree(other.tree ? other.tree->Copy() : nullptr),
	      available_dialects(other.available_dialects) {
	}
	ModelExpression &operator=(const ModelExpression &other) {
		if (this != &other) {
			dialect = other.dialect;
			sql = other.sql;
			tree = other.tree ? other.tree->Copy() : nullptr;
			available_dialects = other.available_dialects;
		}
		return *this;
	}
};

struct Field {
	string name;
	ModelExpression expression;
	//! Ossie logical type (String/Integer/Decimal/...). May be empty. Independent of physical representation.
	string datatype;
	string label;
	string display_name;
	string description;
	//! `dimension.is_time` (defaults to true for temporal datatypes unless explicitly false)
	bool is_time = false;
	AIContext ai_context;
	//! `extended_metadata` properties (never change query results)
	bool hidden = false;
	vector<string> group_labels;
	string default_aggregation;
	string default_time_granularity;
	//! False only if the expression is exactly a reference to this field's own name
	bool is_computed;
};

struct Metric {
	string name;
	//! Empty for model-scoped metrics; declaring dataset name for dataset-scoped metrics (`datasets[].metrics`).
	string dataset;
	ModelExpression expression;
	//! Optional logical datatype
	string datatype;
	string display_name;
	string description;
	AIContext ai_context;
	//! `extended_metadata` properties (never change query results)
	bool hidden = false;
	vector<string> group_labels;
	string desired_direction;

	string QualifiedName() const {
		return dataset.empty() ? name : dataset + "." + name;
	}
};

struct Dataset {
	string name;
	//! `source` exactly as in the spec
	string source_raw;
	//! `source` after rebind mapping
	string source_bound;
	vector<string> primary_key;
	vector<vector<string>> unique_keys;
	string description;
	AIContext ai_context;
	vector<Field> fields;
	case_insensitive_map_t<idx_t> field_index;
	vector<Metric> metrics;
	case_insensitive_map_t<idx_t> metric_index;

	const Field *FindField(const string &field_name) const {
		auto entry = field_index.find(field_name);
		return entry == field_index.end() ? nullptr : &fields[entry->second];
	}

	const Metric *FindMetric(const string &metric_name) const {
		auto entry = metric_index.find(metric_name);
		return entry == metric_index.end() ? nullptr : &metrics[entry->second];
	}

	//! Appends a field and keeps field_index in sync. Use this rather than touching fields directly.
	void AddField(Field field) {
		if (field_index.find(field.name) != field_index.end()) {
			throw InvalidInputException("ossie_load: dataset \"%s\" declares field \"%s\" more than once", name,
			                            field.name);
		}
		field_index[field.name] = fields.size();
		fields.push_back(std::move(field));
	}
};

//! Effective relationship cardinality derived from declared `primary_key` / `unique_keys`
//! and verified against any explicitly declared `cardinality` on the relationship.
enum class Cardinality : uint8_t { MANY_TO_ONE, ONE_TO_MANY, ONE_TO_ONE, MANY_TO_MANY };

const char *CardinalityName(Cardinality cardinality);

struct Relationship {
	string name;
	string from_dataset;
	string to_dataset;
	vector<string> from_columns;
	vector<string> to_columns;
	AIContext ai_context;
	bool has_declared_cardinality = false;
	Cardinality cardinality = Cardinality::MANY_TO_MANY;
};

struct Model {
	//! Top-level `version:` of the Ossie document, e.g. "0.3.0.dev0".
	string spec_version;
	string name;
	string description;
	AIContext ai_context;
	vector<Dataset> datasets;
	vector<Relationship> relationships;
	vector<Metric> metrics;

	case_insensitive_map_t<idx_t> dataset_index;
	case_insensitive_map_t<idx_t> metric_index;

	const Dataset *FindDataset(const string &dataset_name) const {
		auto entry = dataset_index.find(dataset_name);
		return entry == dataset_index.end() ? nullptr : &datasets[entry->second];
	}
	const Metric *FindMetric(const string &metric_name) const {
		auto entry = metric_index.find(metric_name);
		return entry == metric_index.end() ? nullptr : &metrics[entry->second];
	}
};

//! Remaps warehouse-qualified `source` prefixes onto the local catalog,
//! e.g. 'tpcds.public' -> 'tpcds.main'.
struct RebindMap {
	vector<pair<string, string>> rules;
	string Apply(const string &source) const;
};

} // namespace ossie
} // namespace duckdb
