#include "ossie/parser.hpp"

#include "ossie/dialect.hpp"
#include "ossie/names.hpp"

#include "ossie/graph.hpp"
#include "ossie/validate.hpp"
#include "ossie/yaml.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/qualified_name.hpp"

#include "yyjson.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace ossie {

namespace {

struct JSONDocument {
	explicit JSONDocument(yyjson_doc *doc_p) : doc(doc_p) {
	}
	~JSONDocument() {
		if (doc) {
			yyjson_doc_free(doc);
		}
	}
	JSONDocument(const JSONDocument &) = delete;
	JSONDocument &operator=(const JSONDocument &) = delete;

	//! yyjson_doc is a raw C handle owned by JSONDocument during its lifetime
	yyjson_doc *doc;
};

yyjson_val *Member(yyjson_val *obj, const char *key) {
	if (!obj || !yyjson_is_obj(obj)) {
		return nullptr;
	}
	return yyjson_obj_get(obj, key);
}

//! Renders a scalar as text. Every value the Ossie schema calls a string is read through here.
//!
//! Numbers and booleans are accepted rather than rejected because a model can easily arrive with
//! them by accident, and the author's intent is unambiguous. `version: 1.5` in YAML is a float --
//! quoting is what makes it a string, and nothing prompts you to quote it. The same is true of
//! `"version": 1.5` in JSON. Before this, both silently produced an empty string: the value was
//! neither used nor reported, which is the worst of the three options.
//!
//! Null and containers return false; the caller decides whether that is an error or an absent
//! optional field.
//!
//! One caveat: a float's text is normalised by the round trip, so `1.50` reads back as `1.5`. The
//! original spelling is gone by the time yyjson sees it. Quote the value to preserve it exactly.
bool ScalarText(yyjson_val *val, string &out) {
	if (!val) {
		return false;
	}
	if (yyjson_is_str(val)) {
		out = string(yyjson_get_str(val));
		return true;
	}
	if (yyjson_is_bool(val)) {
		out = yyjson_get_bool(val) ? "true" : "false";
		return true;
	}
	if (yyjson_is_int(val)) {
		out = to_string(yyjson_get_sint(val));
		return true;
	}
	if (yyjson_is_uint(val)) {
		out = to_string(yyjson_get_uint(val));
		return true;
	}
	if (yyjson_is_real(val)) {
		// %.17g round-trips a double exactly; trim the trailing zeros it can leave behind.
		auto text = StringUtil::Format("%.17g", yyjson_get_real(val));
		if (text.find('.') != string::npos && text.find('e') == string::npos && text.find('E') == string::npos) {
			while (!text.empty() && text.back() == '0') {
				text.pop_back();
			}
			if (!text.empty() && text.back() == '.') {
				text.pop_back();
			}
		}
		out = text;
		return true;
	}
	return false;
}

string RequiredString(yyjson_val *obj, const char *key, const string &context) {
	auto val = Member(obj, key);
	string text;
	if (!val || yyjson_is_null(val)) {
		throw InvalidInputException("ossie_load: %s is missing required string field '%s'", context, key);
	}
	if (!ScalarText(val, text)) {
		throw InvalidInputException("ossie_load: %s field '%s' must be a string, but is a %s", context, key,
		                            yyjson_is_arr(val) ? "list" : "nested object");
	}
	return text;
}

string RequiredNonEmptyString(yyjson_val *obj, const char *key, const string &context) {
	auto text = RequiredString(obj, key, context);
	if (text.empty()) {
		throw InvalidInputException("ossie_load: %s field '%s' must not be empty", context, key);
	}
	return text;
}

string OptionalString(yyjson_val *obj, const char *key) {
	string text;
	return ScalarText(Member(obj, key), text) ? text : string();
}

bool InEnum(const string &value, const char *const *allowed, idx_t count) {
	for (idx_t i = 0; i < count; i++) {
		if (value == allowed[i]) {
			return true;
		}
	}
	return false;
}

void ValidateDataType(const string &datatype, const string &context) {
	if (datatype.empty()) {
		return;
	}
	static const char *const DATA_TYPES[] = {"String", "Integer", "Decimal",  "Float",      "Boolean",
	                                         "Date",   "Time",    "DateTime", "DateTimeTz", "Opaque"};
	if (!InEnum(datatype, DATA_TYPES, sizeof(DATA_TYPES) / sizeof(DATA_TYPES[0]))) {
		throw InvalidInputException("ossie_load: %s has unknown datatype \"%s\" (expected one of String, Integer, "
		                            "Decimal, Float, Boolean, Date, Time, DateTime, DateTimeTz, Opaque)",
		                            context, datatype);
	}
}

bool IsTemporalDataType(const string &datatype) {
	return datatype == "Date" || datatype == "Time" || datatype == "DateTime" || datatype == "DateTimeTz";
}

void CheckNonportableExtensions(yyjson_val *obj, const string &context) {
	auto legacy = Member(obj, "custom_extensions");
	if (legacy && !yyjson_is_null(legacy)) {
		throw InvalidInputException(
		    "ossie_load: %s uses 'custom_extensions', which Ossie 0.3.0.dev0 renamed to 'nonportable_extensions' "
		    "(with an object 'data' payload, not a JSON string)",
		    context);
	}
	auto extensions = Member(obj, "nonportable_extensions");
	if (!extensions || yyjson_is_null(extensions)) {
		return;
	}
	if (!yyjson_is_arr(extensions)) {
		throw InvalidInputException("ossie_load: %s field 'nonportable_extensions' must be an array", context);
	}
	size_t idx, max;
	yyjson_val *item;
	yyjson_arr_foreach(extensions, idx, max, item) {
		if (!yyjson_is_obj(item)) {
			throw InvalidInputException("ossie_load: %s entry in 'nonportable_extensions' must be an object", context);
		}
		RequiredNonEmptyString(item, "vendor_name", context + " nonportable_extensions");
		auto data = Member(item, "data");
		if (!data || yyjson_is_null(data)) {
			throw InvalidInputException("ossie_load: %s entry in 'nonportable_extensions' is missing required object "
			                            "field 'data'",
			                            context);
		}
		if (!yyjson_is_obj(data)) {
			if (yyjson_is_str(data)) {
				throw InvalidInputException(
				    "ossie_load: %s entry in 'nonportable_extensions' has a string 'data' field; Ossie 0.3.0.dev0 "
				    "requires 'data' to be a structured object, not a JSON-encoded string",
				    context);
			}
			throw InvalidInputException("ossie_load: %s entry in 'nonportable_extensions' field 'data' must be an "
			                            "object",
			                            context);
		}
	}
}

vector<string> StringArray(yyjson_val *obj, const char *key, const string &context) {
	vector<string> result;
	auto arr = Member(obj, key);
	if (!arr || yyjson_is_null(arr)) {
		return result;
	}
	if (!yyjson_is_arr(arr)) {
		throw InvalidInputException("ossie_load: %s field '%s' must be an array of strings", context, key);
	}
	size_t idx, max;
	yyjson_val *item;
	yyjson_arr_foreach(arr, idx, max, item) {
		string text;
		if (!ScalarText(item, text)) {
			throw InvalidInputException("ossie_load: %s field '%s' must contain only strings", context, key);
		}
		result.emplace_back(std::move(text));
	}
	return result;
}

AIContext ParseAIContext(yyjson_val *parent, const string &context) {
	AIContext result;
	auto ai_context = Member(parent, "ai_context");
	if (!ai_context || yyjson_is_null(ai_context)) {
		return result;
	}
	if (yyjson_is_str(ai_context)) {
		result.instructions = string(yyjson_get_str(ai_context));
		return result;
	}
	if (!yyjson_is_obj(ai_context)) {
		throw InvalidInputException("ossie_load: %s field 'ai_context' must be a string or an object", context);
	}
	result.synonyms = StringArray(ai_context, "synonyms", context);
	result.instructions = OptionalString(ai_context, "instructions");
	result.examples = StringArray(ai_context, "examples", context);
	return result;
}

//! Executable non-portable dialects in order of preference when top-level `expression.sql` is absent.
//! Top-level `expression.sql` is always preferred and executed as OSSIE_SQL_2026. An `OSSIE_SQL_2026`
//! entry inside `nonportable_dialects` is opaque per apache/ossie#868 and is not listed here.
const char *const NONPORTABLE_EXECUTABLE_DIALECTS[] = {DUCKDB_SQL, ANSI_SQL};

ModelExpression ParseModelExpression(yyjson_val *parent, const string &context) {
	auto expression_obj = Member(parent, "expression");
	if (!expression_obj || yyjson_is_null(expression_obj)) {
		throw InvalidInputException("ossie_load: %s is missing required field 'expression'", context);
	}
	if (!yyjson_is_obj(expression_obj)) {
		throw InvalidInputException("ossie_load: %s field 'expression' must be an object", context);
	}
	if (Member(expression_obj, "dialects")) {
		throw InvalidInputException(
		    "ossie_load: %s has an 'expression' using 'dialects', which Ossie 0.3.0.dev0 replaced with top-level "
		    "'sql' (for portable OSSIE_SQL_2026) and 'nonportable_dialects' (for vendor dialects)",
		    context);
	}

	auto sql_val = Member(expression_obj, "sql");
	auto nonportable_val = Member(expression_obj, "nonportable_dialects");
	bool has_sql = sql_val && !yyjson_is_null(sql_val);
	bool has_nonportable = nonportable_val && !yyjson_is_null(nonportable_val);

	if (!has_sql && !has_nonportable) {
		throw InvalidInputException("ossie_load: %s has an 'expression' with neither 'sql' nor 'nonportable_dialects'",
		                            context);
	}

	ModelExpression result;
	string portable_sql;
	if (has_sql) {
		if (!ScalarText(sql_val, portable_sql)) {
			throw InvalidInputException("ossie_load: %s field 'expression.sql' must be a string", context);
		}
		if (portable_sql.empty()) {
			throw InvalidInputException("ossie_load: %s field 'expression.sql' must not be empty", context);
		}
		result.available_dialects.push_back(OSSIE_SQL_2026);
	}

	vector<pair<string, string>> variants;
	bool saw_opaque_ossie_dialect = false;
	if (has_nonportable) {
		if (!yyjson_is_arr(nonportable_val)) {
			throw InvalidInputException("ossie_load: %s field 'expression.nonportable_dialects' must be an array",
			                            context);
		}
		if (yyjson_arr_size(nonportable_val) == 0) {
			throw InvalidInputException("ossie_load: %s field 'expression.nonportable_dialects' must not be empty",
			                            context);
		}
		size_t idx, max;
		yyjson_val *item;
		yyjson_arr_foreach(nonportable_val, idx, max, item) {
			if (!yyjson_is_obj(item)) {
				throw InvalidInputException("ossie_load: %s entry in 'nonportable_dialects' must be an object",
				                            context);
			}
			auto dialect = RequiredNonEmptyString(item, "dialect", context);
			auto sql = RequiredNonEmptyString(item, "expression", context);
			if (StringUtil::CIEquals(dialect, OSSIE_SQL_2026)) {
				saw_opaque_ossie_dialect = true;
			}
			result.available_dialects.push_back(dialect);
			variants.emplace_back(dialect, sql);
		}
	}

	if (has_sql) {
		result.dialect = OSSIE_SQL_2026;
		result.sql = portable_sql;
	} else {
		for (auto executable : NONPORTABLE_EXECUTABLE_DIALECTS) {
			for (auto &variant : variants) {
				if (result.dialect.empty() && StringUtil::CIEquals(variant.first, executable)) {
					result.dialect = executable;
					result.sql = variant.second;
				}
			}
		}
	}

	if (result.dialect.empty()) {
		if (saw_opaque_ossie_dialect) {
			throw InvalidInputException(
			    "ossie_load: %s has no executable expression (found: %s). In Ossie 0.3.0.dev0, an OSSIE_SQL_2026 "
			    "entry in 'nonportable_dialects' is opaque; move the portable expression to top-level "
			    "'expression.sql'",
			    context, StringUtil::Join(result.available_dialects, ", "));
		}
		throw InvalidInputException(
		    "ossie_load: %s has no expression in a dialect this extension can execute (found: %s; expected "
		    "top-level 'sql', or DUCKDB / ANSI_SQL in 'nonportable_dialects').",
		    context, StringUtil::Join(result.available_dialects, ", "));
	}

	try {
		auto parsed = Parser::GetBuiltinParser().ParseExpressionList(result.sql);
		if (parsed.size() != 1) {
			throw InvalidInputException("ossie_load: %s expression '%s' parsed as %s expressions; "
			                            "expected exactly one",
			                            context, result.sql, to_string(parsed.size()));
		}
		result.tree = std::move(parsed[0]);
		if (result.dialect == OSSIE_SQL_2026) {
			LowerOssieSql2026(result.tree, "ossie_load: " + context);
		}
	} catch (const ParserException &ex) {
		throw InvalidInputException("ossie_load: %s has an unparseable expression '%s': %s", context, result.sql,
		                            ErrorData(ex).RawMessage());
	}
	return result;
}

void ParseFieldExtendedMetadata(yyjson_val *field_obj, Field &result, const string &context) {
	auto meta = Member(field_obj, "extended_metadata");
	if (!meta || yyjson_is_null(meta)) {
		return;
	}
	if (!yyjson_is_obj(meta)) {
		throw InvalidInputException("ossie_load: %s field 'extended_metadata' must be an object", context);
	}
	size_t idx, max;
	yyjson_val *key, *val;
	yyjson_obj_foreach(meta, idx, max, key, val) {
		string key_name(yyjson_get_str(key));
		if (key_name == "hidden") {
			if (yyjson_is_null(val)) {
				continue;
			}
			if (!yyjson_is_bool(val)) {
				throw InvalidInputException("ossie_load: %s 'extended_metadata.hidden' must be a boolean", context);
			}
			result.hidden = yyjson_get_bool(val);
		} else if (key_name == "group_labels") {
			if (yyjson_is_null(val)) {
				continue;
			}
			result.group_labels = StringArray(meta, "group_labels", context + " extended_metadata");
		} else if (key_name == "default_aggregation") {
			if (yyjson_is_null(val)) {
				continue;
			}
			string agg;
			if (!yyjson_is_str(val)) {
				throw InvalidInputException("ossie_load: %s 'extended_metadata.default_aggregation' must be a string",
				                            context);
			}
			agg = yyjson_get_str(val);
			static const char *const AGGS[] = {"sum",    "avg",    "min",      "max", "count", "count_distinct",
			                                   "median", "stddev", "variance", "none"};
			if (!InEnum(agg, AGGS, sizeof(AGGS) / sizeof(AGGS[0]))) {
				throw InvalidInputException("ossie_load: %s has unknown 'extended_metadata.default_aggregation' "
				                            "\"%s\" (expected one of sum, avg, min, max, count, count_distinct, "
				                            "median, stddev, variance, none)",
				                            context, agg);
			}
			result.default_aggregation = std::move(agg);
		} else if (key_name == "default_time_granularity") {
			if (yyjson_is_null(val)) {
				continue;
			}
			if (!yyjson_is_str(val)) {
				throw InvalidInputException(
				    "ossie_load: %s 'extended_metadata.default_time_granularity' must be a string", context);
			}
			string gran(yyjson_get_str(val));
			static const char *const GRANS[] = {"day", "week", "month", "quarter", "year", "auto"};
			if (!InEnum(gran, GRANS, sizeof(GRANS) / sizeof(GRANS[0]))) {
				throw InvalidInputException("ossie_load: %s has unknown 'extended_metadata.default_time_granularity' "
				                            "\"%s\" (expected one of day, week, month, quarter, year, auto)",
				                            context, gran);
			}
			result.default_time_granularity = std::move(gran);
		} else if (key_name == "desired_direction") {
			throw InvalidInputException(
			    "ossie_load: %s sets 'desired_direction' in 'extended_metadata', which is only valid on metrics, not "
			    "fields",
			    context);
		} else {
			throw InvalidInputException("ossie_load: %s has unknown key '%s' in 'extended_metadata'", context,
			                            key_name);
		}
	}
}

void ParseMetricExtendedMetadata(yyjson_val *metric_obj, Metric &result, const string &context) {
	auto meta = Member(metric_obj, "extended_metadata");
	if (!meta || yyjson_is_null(meta)) {
		return;
	}
	if (!yyjson_is_obj(meta)) {
		throw InvalidInputException("ossie_load: %s field 'extended_metadata' must be an object", context);
	}
	size_t idx, max;
	yyjson_val *key, *val;
	yyjson_obj_foreach(meta, idx, max, key, val) {
		string key_name(yyjson_get_str(key));
		if (key_name == "hidden") {
			if (yyjson_is_null(val)) {
				continue;
			}
			if (!yyjson_is_bool(val)) {
				throw InvalidInputException("ossie_load: %s 'extended_metadata.hidden' must be a boolean", context);
			}
			result.hidden = yyjson_get_bool(val);
		} else if (key_name == "group_labels") {
			if (yyjson_is_null(val)) {
				continue;
			}
			result.group_labels = StringArray(meta, "group_labels", context + " extended_metadata");
		} else if (key_name == "desired_direction") {
			if (yyjson_is_null(val)) {
				continue;
			}
			if (!yyjson_is_str(val)) {
				throw InvalidInputException("ossie_load: %s 'extended_metadata.desired_direction' must be a string",
				                            context);
			}
			string dir(yyjson_get_str(val));
			static const char *const DIRS[] = {"higher_is_better", "lower_is_better", "neutral"};
			if (!InEnum(dir, DIRS, sizeof(DIRS) / sizeof(DIRS[0]))) {
				throw InvalidInputException("ossie_load: %s has unknown 'extended_metadata.desired_direction' \"%s\" "
				                            "(expected one of higher_is_better, lower_is_better, neutral)",
				                            context, dir);
			}
			result.desired_direction = std::move(dir);
		} else if (key_name == "default_aggregation" || key_name == "default_time_granularity") {
			throw InvalidInputException(
			    "ossie_load: %s sets '%s' in 'extended_metadata', which is only valid on fields, not metrics", context,
			    key_name);
		} else {
			throw InvalidInputException("ossie_load: %s has unknown key '%s' in 'extended_metadata'", context,
			                            key_name);
		}
	}
}

//! True only when the expression is a bare reference to the field's own name
bool IsPlainReferenceTo(const ParsedExpression &expr, const string &field_name) {
	if (expr.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
		return false;
	}
	auto names = ColumnNames(expr.Cast<ColumnRefExpression>());
	if (names.empty()) {
		return false;
	}
	return StringUtil::CIEquals(names.back(), field_name);
}

Field ParseField(yyjson_val *field_obj, const string &dataset_name) {
	Field result;
	result.name = RequiredNonEmptyString(field_obj, "name", StringUtil::Format("dataset \"%s\" field", dataset_name));
	auto context = StringUtil::Format("field \"%s.%s\"", dataset_name, result.name);

	result.expression = ParseModelExpression(field_obj, context);
	result.datatype = OptionalString(field_obj, "datatype");
	ValidateDataType(result.datatype, context);
	result.label = OptionalString(field_obj, "label");
	result.display_name = OptionalString(field_obj, "display_name");
	result.description = OptionalString(field_obj, "description");
	result.ai_context = ParseAIContext(field_obj, context);
	ParseFieldExtendedMetadata(field_obj, result, context);
	CheckNonportableExtensions(field_obj, context);

	bool has_explicit_is_time = false;
	auto dimension = Member(field_obj, "dimension");
	if (dimension && !yyjson_is_null(dimension)) {
		if (!yyjson_is_obj(dimension)) {
			throw InvalidInputException("ossie_load: %s field 'dimension' must be an object", context);
		}
		auto is_time = Member(dimension, "is_time");
		if (is_time && !yyjson_is_null(is_time)) {
			if (!yyjson_is_bool(is_time)) {
				throw InvalidInputException("ossie_load: %s field 'dimension.is_time' must be a boolean", context);
			}
			result.is_time = yyjson_get_bool(is_time);
			has_explicit_is_time = true;
		}
	}
	if (!has_explicit_is_time) {
		result.is_time = IsTemporalDataType(result.datatype);
	}

	result.is_computed = !IsPlainReferenceTo(*result.expression.tree, result.name);
	return result;
}

//! `unique_keys` is a list of key lists, each entry is a (possibly composite) key.
vector<vector<string>> ParseUniqueKeys(yyjson_val *dataset_obj, const string &context) {
	vector<vector<string>> result;
	auto arr = Member(dataset_obj, "unique_keys");
	if (!arr || yyjson_is_null(arr)) {
		return result;
	}
	if (!yyjson_is_arr(arr)) {
		throw InvalidInputException("ossie_load: %s field 'unique_keys' must be a list of column lists", context);
	}
	if (yyjson_arr_size(arr) == 0) {
		throw InvalidInputException("ossie_load: %s field 'unique_keys' must not be empty", context);
	}
	size_t idx, max;
	yyjson_val *item;
	yyjson_arr_foreach(arr, idx, max, item) {
		if (!yyjson_is_arr(item)) {
			throw InvalidInputException("ossie_load: %s field 'unique_keys' must be a list of column "
			                            "lists (each entry is itself an array)",
			                            context);
		}
		vector<string> key;
		size_t col_idx, col_max;
		yyjson_val *col;
		yyjson_arr_foreach(item, col_idx, col_max, col) {
			if (!yyjson_is_str(col)) {
				throw InvalidInputException("ossie_load: %s has a non-string column in 'unique_keys'", context);
			}
			key.emplace_back(yyjson_get_str(col));
		}
		result.push_back(std::move(key));
	}
	return result;
}

//! Only accept `source` that follows "[database.][schema.]table" format (1-3 non-empty components), not a query
void ValidateSourceShape(const string &source, const string &context) {
	if (source.find_first_of(" \t\n\r(") != string::npos) {
		throw InvalidInputException("ossie_load: %s has a query source ('%s'). Only "
		                            "database.schema.table references are supported: a query source "
		                            "can neither be rebound nor bound as a table.",
		                            context, source);
	}
	QualifiedName parsed;
	string error;
	if (source.back() == '.' || !QualifiedName::TryParse(source, parsed, error) || parsed.Path().empty() ||
	    parsed.Path().size() > 3) {
		throw InvalidInputException("ossie_load: %s has an invalid 'source' ('%s'); expected a 1-to-3 part table "
		                            "reference ([database.][schema.]table)",
		                            context, source);
	}
}

//! A field expression may name another field of the same dataset. Expand those references at load
//! so that by the time the compiler substitutes a field, its tree contains only physical columns.
//!
//! This has to happen here rather than in the compiler. The compiler substitutes a field and then
//! qualifies the result, which rewrites every column reference into a two-part name -- at which
//! point a model-level field name and a physical column name are the same object, and there is no
//! way left to tell whether more expansion is needed. Expanding once at load also turns a reference
//! cycle into an ossie_load error instead of unbounded recursion at query time.
enum class ExpandState : uint8_t { PENDING, ACTIVE, DONE };

void ExpandField(Dataset &dataset, idx_t index, vector<ExpandState> &state, vector<string> &stack,
                 const string &context);

//! Replaces references to *other computed* fields with their (already expanded) expressions.
//! Three cases are deliberately left alone, because in each the reference already names a physical
//! column: a name that is not a declared field at all, a non-computed field (whose name IS its
//! column), and a field referring to itself -- `revenue` defined as `revenue * 2` means the column
//! times two, not a cycle.
void SubstituteFieldRefs(Dataset &dataset, unique_ptr<ParsedExpression> &expr, idx_t self, vector<ExpandState> &state,
                         vector<string> &stack, const string &context) {
	if (expr->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &colref = expr->Cast<ColumnRefExpression>();
		auto entry = dataset.field_index.find(ColumnNames(colref).back());
		if (entry == dataset.field_index.end()) {
			return;
		}
		auto referenced = entry->second;
		if (referenced == self || !dataset.fields[referenced].is_computed) {
			return;
		}
		ExpandField(dataset, referenced, state, stack, context);
		expr = dataset.fields[referenced].expression.tree->Copy();
		return;
	}
	ParsedExpressionIterator::EnumerateChildren(*expr, [&](unique_ptr<ParsedExpression> &child) {
		SubstituteFieldRefs(dataset, child, self, state, stack, context);
	});
}

void ExpandField(Dataset &dataset, idx_t index, vector<ExpandState> &state, vector<string> &stack,
                 const string &context) {
	if (state[index] == ExpandState::DONE) {
		return;
	}
	if (state[index] == ExpandState::ACTIVE) {
		auto cycle = stack;
		cycle.push_back(dataset.fields[index].name);
		throw InvalidInputException("ossie_load: %s has a cycle in its field definitions: %s. A field may "
		                            "not be defined, directly or indirectly, in terms of itself",
		                            context, StringUtil::Join(cycle, " -> "));
	}
	state[index] = ExpandState::ACTIVE;
	stack.push_back(dataset.fields[index].name);
	if (dataset.fields[index].expression.tree) {
		SubstituteFieldRefs(dataset, dataset.fields[index].expression.tree, index, state, stack, context);
	}
	stack.pop_back();
	state[index] = ExpandState::DONE;
}

void ExpandFieldReferences(Dataset &dataset, const string &context) {
	vector<ExpandState> state(dataset.fields.size(), ExpandState::PENDING);
	vector<string> stack;
	for (idx_t i = 0; i < dataset.fields.size(); i++) {
		ExpandField(dataset, i, state, stack, context);
	}
}

Dataset ParseDataset(yyjson_val *dataset_obj, const RebindMap &rebind) {
	Dataset result;
	result.name = RequiredNonEmptyString(dataset_obj, "name", "dataset");
	auto context = StringUtil::Format("dataset \"%s\"", result.name);

	result.source_raw = RequiredNonEmptyString(dataset_obj, "source", context);
	ValidateSourceShape(result.source_raw, context);
	result.source_bound = rebind.Apply(result.source_raw);

	auto primary_key = Member(dataset_obj, "primary_key");
	if (primary_key && !yyjson_is_null(primary_key)) {
		result.primary_key = StringArray(dataset_obj, "primary_key", context);
		if (result.primary_key.empty()) {
			throw InvalidInputException("ossie_load: %s field 'primary_key' must not be empty", context);
		}
	}
	result.unique_keys = ParseUniqueKeys(dataset_obj, context);
	result.description = OptionalString(dataset_obj, "description");
	result.ai_context = ParseAIContext(dataset_obj, context);
	CheckNonportableExtensions(dataset_obj, context);

	auto fields = Member(dataset_obj, "fields");
	if (fields && !yyjson_is_null(fields)) {
		if (!yyjson_is_arr(fields)) {
			throw InvalidInputException("ossie_load: %s field 'fields' must be an array", context);
		}
		size_t idx, max;
		yyjson_val *item;
		yyjson_arr_foreach(fields, idx, max, item) {
			auto field = ParseField(item, result.name);
			if (result.field_index.find(field.name) != result.field_index.end()) {
				throw InvalidInputException("ossie_load: %s declares field \"%s\" more than once", context, field.name);
			}
			result.field_index[field.name] = result.fields.size();
			result.fields.push_back(std::move(field));
		}
	}
	// Only safe once every field is present, since expansion resolves references between them.
	ExpandFieldReferences(result, context);
	return result;
}

Relationship ParseRelationship(yyjson_val *obj) {
	Relationship result;
	result.name = RequiredNonEmptyString(obj, "name", "relationship");
	auto context = StringUtil::Format("relationship \"%s\"", result.name);

	result.from_dataset = RequiredNonEmptyString(obj, "from", context);
	result.to_dataset = RequiredNonEmptyString(obj, "to", context);
	result.from_columns = StringArray(obj, "from_columns", context);
	result.to_columns = StringArray(obj, "to_columns", context);
	result.ai_context = ParseAIContext(obj, context);
	CheckNonportableExtensions(obj, context);

	if (result.from_columns.empty() || result.to_columns.empty()) {
		throw InvalidInputException("ossie_load: %s must declare both 'from_columns' and 'to_columns'", context);
	}
	// Refuse an unequal join key since it is not expressible as an equi-join and would produce a wrong row count.
	if (result.from_columns.size() != result.to_columns.size()) {
		throw InvalidInputException("ossie_load: %s joins %s columns to %s columns; the key widths must match", context,
		                            to_string(result.from_columns.size()), to_string(result.to_columns.size()));
	}
	return result;
}

} // namespace

string RebindMap::Apply(const string &source) const {
	const string *replacement = nullptr;
	idx_t matched_length = 0;
	for (auto &rule : rules) {
		auto &prefix = rule.first;
		// Must leave something after the prefix, and must break on a dot so that 'tpcds.pub'
		// cannot match 'tpcds.public.store_sales'.
		if (source.size() <= prefix.size() || source[prefix.size()] != '.') {
			continue;
		}
		if (!StringUtil::CIEquals(source.substr(0, prefix.size()), prefix)) {
			continue;
		}
		if (prefix.size() > matched_length) {
			matched_length = prefix.size();
			replacement = &rule.second;
		}
	}
	if (!replacement) {
		return source;
	}
	return *replacement + source.substr(matched_length);
}

Model ParseModel(const string &json_text, const RebindMap &rebind) {
	JSONDocument document(yyjson_read(json_text.c_str(), json_text.size(), 0));
	if (!document.doc) {
		throw InvalidInputException("ossie_load: file is not valid JSON");
	}
	auto root = yyjson_doc_get_root(document.doc);
	if (!yyjson_is_obj(root)) {
		throw InvalidInputException("ossie_load: the top level of the document must be a JSON object");
	}

	// Ossie 0.3.0.dev0 puts exactly one model at the root of each document. Earlier drafts wrapped
	// models in a `semantic_model` array; the spec removed it rather than deprecating it, so an old
	// file is refused with the migration spelled out instead of being read under rules that no
	// longer exist.
	if (Member(root, "semantic_model")) {
		throw InvalidInputException(
		    "ossie_load: this document wraps its model in a 'semantic_model' array, which Ossie 0.3.0.dev0 "
		    "removed. Each document now holds one model at its root: move the model's properties (name, "
		    "datasets, relationships, metrics, ...) to the top level and delete 'semantic_model'. A file "
		    "holding several models becomes one file per model.");
	}

	Model result;
	result.spec_version = RequiredNonEmptyString(root, "version", "the semantic model");
	if (result.spec_version == "0.2.0.dev0") {
		throw InvalidInputException(
		    "ossie_load: this document declares version \"0.2.0.dev0\", which Ossie 0.3.0.dev0 replaced (there is "
		    "no 0.2.0 release). Update 'version' to \"0.3.0.dev0\", move portable expressions to top-level "
		    "'expression.sql', rename 'dialects' to 'nonportable_dialects', and rename 'custom_extensions' to "
		    "'nonportable_extensions'.");
	}
	if (result.spec_version != "0.3.0.dev0") {
		throw InvalidInputException("ossie_load: unsupported Ossie specification version \"%s\" (expected "
		                            "\"0.3.0.dev0\")",
		                            result.spec_version);
	}

	auto model_obj = root;
	result.name = RequiredNonEmptyString(model_obj, "name", "the semantic model");
	auto context = StringUtil::Format("semantic model \"%s\"", result.name);
	result.description = OptionalString(model_obj, "description");
	result.ai_context = ParseAIContext(model_obj, context);
	CheckNonportableExtensions(model_obj, context);

	auto datasets = Member(model_obj, "datasets");
	if (!datasets || !yyjson_is_arr(datasets) || yyjson_arr_size(datasets) == 0) {
		throw InvalidInputException("ossie_load: %s must declare a non-empty 'datasets' array", context);
	}
	size_t idx, max;
	yyjson_val *item;
	yyjson_arr_foreach(datasets, idx, max, item) {
		auto dataset = ParseDataset(item, rebind);
		if (result.dataset_index.find(dataset.name) != result.dataset_index.end()) {
			throw InvalidInputException("ossie_load: %s declares dataset \"%s\" more than once", context, dataset.name);
		}
		result.dataset_index[dataset.name] = result.datasets.size();
		result.datasets.push_back(std::move(dataset));
	}

	auto relationships = Member(model_obj, "relationships");
	if (relationships && !yyjson_is_null(relationships)) {
		if (!yyjson_is_arr(relationships)) {
			throw InvalidInputException("ossie_load: %s field 'relationships' must be an array", context);
		}
		yyjson_arr_foreach(relationships, idx, max, item) {
			result.relationships.push_back(ParseRelationship(item));
		}
	}

	auto metrics = Member(model_obj, "metrics");
	if (metrics && !yyjson_is_null(metrics)) {
		if (!yyjson_is_arr(metrics)) {
			throw InvalidInputException("ossie_load: %s field 'metrics' must be an array", context);
		}
		yyjson_arr_foreach(metrics, idx, max, item) {
			Metric metric;
			metric.name = RequiredNonEmptyString(item, "name", "metric");
			auto metric_context = StringUtil::Format("metric \"%s\"", metric.name);
			metric.expression = ParseModelExpression(item, metric_context);
			metric.datatype = OptionalString(item, "datatype");
			ValidateDataType(metric.datatype, metric_context);
			metric.display_name = OptionalString(item, "display_name");
			metric.description = OptionalString(item, "description");
			metric.ai_context = ParseAIContext(item, metric_context);
			ParseMetricExtendedMetadata(item, metric, metric_context);
			CheckNonportableExtensions(item, metric_context);

			if (result.metric_index.find(metric.name) != result.metric_index.end()) {
				throw InvalidInputException("ossie_load: %s declares metric \"%s\" more than once", context,
				                            metric.name);
			}
			result.metric_index[metric.name] = result.metrics.size();
			result.metrics.push_back(std::move(metric));
		}
	}

	ValidateModel(result);
	ComputeCardinality(result);
	return result;
}

Model LoadModel(ClientContext &context, const string &path, const RebindMap &rebind) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	auto file_size = handle->GetFileSize();
	string contents(file_size, '\0');
	handle->Read(reinterpret_cast<void *>(&contents[0]), file_size);

	// The Ossie ecosystem publishes models as YAML. Converting to JSON here, rather than teaching
	// the parser a second syntax, keeps every validation guard and the whole compiler unaware of
	// how the file was serialized. Sniffing the content rather than the extension means a .txt or
	// extensionless model still works, and JSON stays the fast path.
	if (LooksLikeYaml(contents)) {
		contents = YamlToJson(contents, StringUtil::Format("\"%s\"", path));
	}
	return ParseModel(contents, rebind);
}

} // namespace ossie
} // namespace duckdb
