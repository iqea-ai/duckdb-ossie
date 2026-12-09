#include "ossie/compile.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/literal.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "ossie/catalog.hpp"
#include "ossie/dialect.hpp"
#include "ossie/names.hpp"

#include <algorithm>

namespace duckdb {
namespace ossie {

namespace {

//! Aliasing each dataset to its model name keeps emitted SQL readable, but assumes a dataset
//! appears at most once per query. Joining one twice would need aliases keyed by join path.
const string &AliasFor(const Dataset &dataset) {
	return dataset.name;
}

//! Points the column refs inside an inlined field expression at the bound alias.
void QualifyColumns(unique_ptr<ParsedExpression> &expr, const string &alias) {
	if (expr->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &colref = expr->Cast<ColumnRefExpression>();
		expr = make_uniq<ColumnRefExpression>(Identifier(ColumnNames(colref).back()), Identifier(alias));
		return;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    *expr, [&](unique_ptr<ParsedExpression> &child) { QualifyColumns(child, alias); });
}

//! Replaces `dataset.field` with the field's expression. Field names are model-level and need not
//! exist on the table: `customer_full_name` is really `c_first_name || ' ' || c_last_name`.
void InlineFields(const Model &model, unique_ptr<ParsedExpression> &expr) {
	if (expr->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &colref = expr->Cast<ColumnRefExpression>();
		if (ColumnNames(colref).size() == 2) {
			auto dataset = model.FindDataset(ColumnNames(colref)[0]);
			if (!dataset) {
				// Not a model dataset -- already a physical reference, leave it alone.
				return;
			}
			auto field = dataset->FindField(ColumnNames(colref)[1]);
			if (!field) {
				// Already qualified to a physical column (e.g. from an already-inlined field expression).
				expr =
				    make_uniq<ColumnRefExpression>(Identifier(ColumnNames(colref)[1]), Identifier(AliasFor(*dataset)));
				return;
			}
			auto replacement = field->expression.tree->Copy();
			QualifyColumns(replacement, AliasFor(*dataset));
			expr = std::move(replacement);
			return;
		}
	}
	ParsedExpressionIterator::EnumerateChildren(
	    *expr, [&](unique_ptr<ParsedExpression> &child) { InlineFields(model, child); });
}

void CollectDatasets(const ParsedExpression &expr, case_insensitive_set_t &datasets) {
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &colref = expr.Cast<ColumnRefExpression>();
		if (ColumnNames(colref).size() == 2) {
			datasets.insert(ColumnNames(colref)[0]);
		}
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { CollectDatasets(child, datasets); });
}

//! case_insensitive_set_t is an unordered_set, so its iteration order is implementation-defined and
//! differs between standard libraries. Anything that reaches emitted SQL or an error message has to
//! be ordered explicitly, or the same model and request produce different output on different
//! platforms -- which is exactly how this was found: golden SQL and a refusal message both differed
//! on MSVC while passing on libc++.
vector<string> SortedNames(const case_insensitive_set_t &names) {
	vector<string> result(names.begin(), names.end());
	// Compare case-insensitively so ordering matches how names are looked up, with the raw string as
	// a tiebreak so the result is a total order even if two names differ only in case.
	std::sort(result.begin(), result.end(), [](const string &a, const string &b) {
		auto la = StringUtil::Lower(a);
		auto lb = StringUtil::Lower(b);
		return la != lb ? la < lb : a < b;
	});
	return result;
}

//! Appends `name` unless it is the root or already present. Keeps insertion order, which is what
//! makes the emitted join order stable and intuitive: metric datasets, then dimensions in the order
//! requested, then filters.
void AddRequired(vector<string> &required, case_insensitive_set_t &seen, const string &name, const string &root) {
	if (StringUtil::CIEquals(name, root) || !seen.insert(name).second) {
		return;
	}
	required.push_back(name);
}

vector<string> MetricNames(const Model &model) {
	vector<string> names;
	for (auto &metric : model.metrics) {
		names.push_back(metric.name);
	}
	return names;
}

vector<string> DimensionNames(const Model &model) {
	vector<string> names;
	for (auto &dataset : model.datasets) {
		for (auto &field : dataset.fields) {
			names.push_back(dataset.name + "." + field.name);
		}
	}
	return names;
}

unique_ptr<TableRef> BindTable(const Dataset &dataset) {
	auto table_ref = make_uniq<BaseTableRef>();
	string catalog, schema, name;
	SplitSource(dataset.source_bound, catalog, schema, name);
	table_ref->SetQualifiedName(Identifier(catalog), Identifier(schema), Identifier(name));
	table_ref->alias = Identifier(AliasFor(dataset));
	return std::move(table_ref);
}

//! A dimension request e.g. "item.i_brand".
struct Dimension {
	const Dataset *dataset;
	unique_ptr<ParsedExpression> expr;
	string alias;
};

Dimension ResolveDimension(const Model &model, const string &request) {
	// Match exact unquoted `dataset.field` first so SQL keywords (`order.group`) and spaces in names work
	// without requiring callers to SQL-quote them; fall back to the SQL parser for quoted forms (`"order"."group"`).
	const Dataset *matched_dataset = nullptr;
	const Field *matched_field = nullptr;
	for (auto &dataset : model.datasets) {
		if (request.size() > dataset.name.size() + 1 && request[dataset.name.size()] == '.' &&
		    StringUtil::CIEquals(request.substr(0, dataset.name.size()), dataset.name)) {
			if (auto field = dataset.FindField(request.substr(dataset.name.size() + 1))) {
				if (matched_dataset) {
					matched_dataset = nullptr;
					matched_field = nullptr;
					break;
				}
				matched_dataset = &dataset;
				matched_field = field;
			}
		}
	}
	if (matched_dataset && matched_field) {
		Dimension result;
		result.dataset = matched_dataset;
		result.expr = matched_field->expression.tree->Copy();
		QualifyColumns(result.expr, AliasFor(*matched_dataset));
		result.alias = request;
		return result;
	}

	vector<unique_ptr<ParsedExpression>> parsed;
	try {
		parsed = Parser::GetBuiltinParser().ParseExpressionList(request);
	} catch (const ParserException &) {
		throw InvalidInputException("ossie: dimension \"%s\" is not a valid name", request);
	}
	if (parsed.size() != 1 || parsed[0]->GetExpressionClass() != ExpressionClass::COLUMN_REF) {
		throw InvalidInputException("ossie: dimension \"%s\" must be a dataset.field name", request);
	}
	auto &colref = parsed[0]->Cast<ColumnRefExpression>();
	if (ColumnNames(colref).size() != 2) {
		throw InvalidInputException("ossie: dimension \"%s\" must be qualified as dataset.field", request);
	}

	auto dataset = model.FindDataset(ColumnNames(colref)[0]);
	if (!dataset) {
		throw InvalidInputException("ossie: dimension \"%s\" names dataset \"%s\", which the model does not "
		                            "declare",
		                            request, ColumnNames(colref)[0]);
	}
	if (!dataset->FindField(ColumnNames(colref)[1])) {
		throw InvalidInputException("ossie: dataset \"%s\" has no field \"%s\".%s", dataset->name,
		                            ColumnNames(colref)[1],
		                            StringUtil::CandidatesErrorMessage(DimensionNames(model), request, "Did you mean"));
	}

	Dimension result;
	result.dataset = dataset;
	result.expr = std::move(parsed[0]);
	InlineFields(model, result.expr);
	result.alias = request;
	return result;
}

//! Whether joining across this edge repeats rows of the side we started from. Travelling toward the
//! unique side matches at most one row; travelling away from it matches many.
bool FansOut(const Relationship &relationship, bool moving_to_target) {
	switch (relationship.cardinality) {
	case Cardinality::ONE_TO_ONE:
		return false;
	case Cardinality::MANY_TO_ONE:
		return !moving_to_target;
	case Cardinality::ONE_TO_MANY:
		return moving_to_target;
	}
	return true;
}

//! Datasets joinable to `root` by cardinality-preserving edges, root included. The property
//! composes: if no hop repeats rows, neither does the whole path.
case_insensitive_set_t SafelyReachable(const Model &model, const string &root) {
	case_insensitive_set_t visited {root};
	vector<string> queue {root};
	for (idx_t head = 0; head < queue.size(); head++) {
		for (auto &relationship : model.relationships) {
			if (StringUtil::CIEquals(relationship.from_dataset, relationship.to_dataset)) {
				continue;
			}
			string other;
			bool moving_to_target;
			if (StringUtil::CIEquals(relationship.from_dataset, queue[head])) {
				other = relationship.to_dataset;
				moving_to_target = true;
			} else if (StringUtil::CIEquals(relationship.to_dataset, queue[head])) {
				other = relationship.from_dataset;
				moving_to_target = false;
			} else {
				continue;
			}
			if (FansOut(relationship, moving_to_target)) {
				continue;
			}
			if (visited.insert(other).second) {
				queue.push_back(other);
			}
		}
	}
	return visited;
}

//! Named aggregates recognised in a filter, which routes the predicate to HAVING. Not exhaustive:
//! anything missed lands in WHERE and DuckDB rejects it with its own message.
bool IsAggregateName(const string &name) {
	static const case_insensitive_set_t AGGREGATES {
	    "sum",     "count",    "avg",        "min",      "max",        "stddev",  "median",
	    "mode",    "variance", "string_agg", "list",     "first",      "last",    "bool_and",
	    "bool_or", "arg_max",  "arg_min",    "quantile", "count_star", "product", "histogram"};
	return AGGREGATES.find(name) != AGGREGATES.end();
}

//! Filters come from the caller, so they are allowlisted: operators always, named calls on request,
//! subqueries never.
void CheckFilterNode(const ParsedExpression &expr, const string &request, const CompileOptions &options) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF:
	case ExpressionClass::CONSTANT:
	case ExpressionClass::COMPARISON:
	case ExpressionClass::CONJUNCTION:
	case ExpressionClass::OPERATOR:
	case ExpressionClass::BETWEEN:
	case ExpressionClass::CASE:
	case ExpressionClass::CAST:
		return;
	case ExpressionClass::FUNCTION: {
		auto &function = expr.Cast<FunctionExpression>();
		// Arithmetic, || and LIKE all arrive here with is_operator set.
		auto &name = function.FunctionName().GetIdentifierName();
		if (function.IsOperator() || IsAggregateName(name) || options.allow_filter_functions) {
			return;
		}
		throw InvalidInputException("ossie: filter \"%s\" calls function \"%s\". Load the model with "
		                            "allow_filter_functions => true to permit function calls in filters",
		                            request, name);
	}
	case ExpressionClass::SUBQUERY:
		throw InvalidInputException("ossie: filter \"%s\" contains a subquery, which could read tables the "
		                            "model does not declare",
		                            request);
	default:
		throw InvalidInputException("ossie: filter \"%s\" uses an expression that is not allowed in a filter", request);
	}
}

//! An aggregate's grain is the dataset that functionally determines the others it touches: their
//! values are replicated onto its rows, so each of its rows is still counted exactly once.
string AggregateGrain(const Model &model, const case_insensitive_set_t &datasets, const string &metric_name) {
	vector<string> candidates;
	for (auto &candidate : datasets) {
		auto reachable = SafelyReachable(model, candidate);
		bool covers_all = true;
		for (auto &other : datasets) {
			if (reachable.find(other) == reachable.end()) {
				covers_all = false;
				break;
			}
		}
		if (covers_all) {
			candidates.push_back(candidate);
		}
	}
	if (candidates.size() != 1) {
		auto names = SortedNames(datasets);
		throw InvalidInputException("ossie: an aggregate in metric \"%s\" spans datasets %s, and none of them "
		                            "is the grain the others hang off, so there is no single set of rows to aggregate",
		                            metric_name, StringUtil::Join(names, ", "));
	}
	return candidates[0];
}

//! The first window function in `expr`, or nullptr. A window's frame and partition are written into the
//! metric, but the rows it runs over are decided by the request's dimensions, which the model cannot know.
const WindowExpression *FindWindow(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::WINDOW) {
		return &expr.Cast<WindowExpression>();
	}
	const WindowExpression *found = nullptr;
	ParsedExpressionIterator::EnumerateChildren(expr, [&](const ParsedExpression &child) {
		if (!found) {
			found = FindWindow(child);
		}
	});
	return found;
}

//! Collects the grain of every aggregate in a metric. An aggregate with no column reference, such
//! as COUNT(*), names no dataset and is recorded separately.
void CollectGrains(const Model &model, const ParsedExpression &expr, const string &metric_name,
                   case_insensitive_set_t &grains, bool &has_grainless) {
	if (expr.GetExpressionClass() == ExpressionClass::FUNCTION &&
	    IsAggregateName(expr.Cast<FunctionExpression>().FunctionName().GetIdentifierName())) {
		case_insensitive_set_t datasets;
		CollectDatasets(expr, datasets);
		if (datasets.empty()) {
			has_grainless = true;
		} else {
			grains.insert(AggregateGrain(model, datasets, metric_name));
		}
		return;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { CollectGrains(model, child, metric_name, grains, has_grainless); });
}

struct Filter {
	unique_ptr<ParsedExpression> expr;
	//! Aggregates cannot appear in WHERE, so such a predicate goes to HAVING whole rather than
	//! being split -- HAVING may also reference grouped columns, so the halves stay valid together.
	bool is_aggregate = false;
};

//! Resolves the names inside a filter: `dataset.field` inlines to the field's expression, and a
//! bare metric name inlines to the metric's, which makes the predicate an aggregate.
void ResolveFilterNames(const Model &model, unique_ptr<ParsedExpression> &expr, const string &request,
                        bool &is_aggregate) {
	if (expr->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &colref = expr->Cast<ColumnRefExpression>();
		if (ColumnNames(colref).size() == 1) {
			auto metric = model.FindMetric(ColumnNames(colref)[0]);
			if (!metric) {
				throw InvalidInputException(
				    "ossie: filter \"%s\" references \"%s\", which is neither a "
				    "metric nor a dataset.field name.%s",
				    request, ColumnNames(colref)[0],
				    StringUtil::CandidatesErrorMessage(MetricNames(model), ColumnNames(colref)[0], "Did you mean"));
			}
			auto replacement = metric->expression.tree->Copy();
			InlineFields(model, replacement);
			expr = std::move(replacement);
			is_aggregate = true;
			return;
		}
		if (ColumnNames(colref).size() != 2) {
			throw InvalidInputException("ossie: filter \"%s\" references \"%s\"; columns must be qualified "
			                            "as dataset.field",
			                            request, StringUtil::Join(ColumnNames(colref), "."));
		}
		auto dataset = model.FindDataset(ColumnNames(colref)[0]);
		if (!dataset) {
			throw InvalidInputException("ossie: filter \"%s\" references dataset \"%s\", which the model does "
			                            "not declare",
			                            request, ColumnNames(colref)[0]);
		}
		if (!dataset->FindField(ColumnNames(colref)[1])) {
			throw InvalidInputException(
			    "ossie: filter \"%s\" references \"%s.%s\", which the model does not declare.%s", request,
			    ColumnNames(colref)[0], ColumnNames(colref)[1],
			    StringUtil::CandidatesErrorMessage(
			        DimensionNames(model), ColumnNames(colref)[0] + "." + ColumnNames(colref)[1], "Did you mean"));
		}
		auto replacement = dataset->FindField(ColumnNames(colref)[1])->expression.tree->Copy();
		QualifyColumns(replacement, AliasFor(*dataset));
		expr = std::move(replacement);
		return;
	}

	if (expr->GetExpressionClass() == ExpressionClass::FUNCTION &&
	    IsAggregateName(expr->Cast<FunctionExpression>().FunctionName().GetIdentifierName())) {
		is_aggregate = true;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    *expr, [&](unique_ptr<ParsedExpression> &child) { ResolveFilterNames(model, child, request, is_aggregate); });
}

void CheckFilterTree(const ParsedExpression &expr, const string &request, const CompileOptions &options) {
	CheckFilterNode(expr, request, options);
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { CheckFilterTree(child, request, options); });
}

Filter ResolveFilter(const Model &model, const string &request, const CompileOptions &options) {
	vector<unique_ptr<ParsedExpression>> parsed;
	try {
		parsed = Parser::GetBuiltinParser().ParseExpressionList(request);
	} catch (const ParserException &ex) {
		throw InvalidInputException("ossie: filter \"%s\" does not parse: %s", request, ErrorData(ex).RawMessage());
	}
	if (parsed.size() != 1) {
		throw InvalidInputException("ossie: filter \"%s\" must be a single predicate", request);
	}

	// Policy is checked before names are resolved, so the message names what the caller wrote.
	CheckFilterTree(*parsed[0], request, options);

	Filter result;
	result.expr = std::move(parsed[0]);
	// A filter is written in the model's own expression language, so it is lowered the way an OSSIE_SQL_2026
	// field is: NVL and DATEADD(day, ...) work, and CONCAT means what it means in a field. This comes after the
	// policy check, which judges what the caller wrote, and before names are resolved, since the bare date part
	// in DATEADD(day, ...) is not a name.
	LowerOssieSql2026(result.expr, StringUtil::Format("ossie: filter \"%s\"", request));
	ResolveFilterNames(model, result.expr, request, result.is_aggregate);
	return result;
}

struct PlannedJoin {
	const Relationship *relationship;
	const Dataset *dataset;
};

//! True if `target` is still reachable from `root` when `skip` is removed from the relationship graph.
//! An undirected simple path from `root` to `target` is unique iff every edge on it is a bridge between them.
bool ReachableWithout(const Model &model, const string &root, const string &target, const Relationship *skip) {
	case_insensitive_set_t visited {root};
	vector<string> queue {root};
	for (idx_t head = 0; head < queue.size(); head++) {
		auto current = queue[head];
		for (auto &relationship : model.relationships) {
			if (&relationship == skip || StringUtil::CIEquals(relationship.from_dataset, relationship.to_dataset)) {
				continue;
			}
			string other;
			if (StringUtil::CIEquals(relationship.from_dataset, current)) {
				other = relationship.to_dataset;
			} else if (StringUtil::CIEquals(relationship.to_dataset, current)) {
				other = relationship.from_dataset;
			} else {
				continue;
			}
			if (StringUtil::CIEquals(other, target)) {
				return true;
			}
			if (visited.insert(other).second) {
				queue.push_back(other);
			}
		}
	}
	return false;
}

//! Executes BFS through the relationship graph outward from the metric's dataset, returning the joins needed to
//! reach every required dataset. Refuses ambiguous joins (when more than one simple path connects root to a
//! required dataset, including diamonds through intermediate datasets, without false positives from unused cycles).
vector<PlannedJoin> PlanJoins(const Model &model, const Dataset &root, const vector<string> &required) {
	case_insensitive_map_t<const Relationship *> parent_edge;
	case_insensitive_map_t<string> parent;
	case_insensitive_set_t visited {root.name};
	vector<string> queue {root.name};

	for (idx_t head = 0; head < queue.size(); head++) {
		auto current = queue[head];
		for (auto &relationship : model.relationships) {
			if (StringUtil::CIEquals(relationship.from_dataset, relationship.to_dataset)) {
				continue;
			}
			string other;
			if (StringUtil::CIEquals(relationship.from_dataset, current)) {
				other = relationship.to_dataset;
			} else if (StringUtil::CIEquals(relationship.to_dataset, current)) {
				other = relationship.from_dataset;
			} else {
				continue;
			}
			if (visited.insert(other).second) {
				parent_edge[other] = &relationship;
				parent[other] = current;
				queue.push_back(other);
			}
		}
	}

	// Collect the tree edges on the path from each required dataset back to the root, verifying uniqueness.
	vector<PlannedJoin> joins;
	case_insensitive_set_t added;
	for (auto &name : required) {
		if (visited.find(name) == visited.end()) {
			throw InvalidInputException("ossie: no relationship connects \"%s\" to \"%s\"", root.name, name);
		}
		vector<string> path;
		for (auto node = name; !StringUtil::CIEquals(node, root.name); node = parent[node]) {
			path.push_back(node);
		}
		for (auto &node : path) {
			if (ReachableWithout(model, root.name, name, parent_edge[node])) {
				throw InvalidInputException("ossie: more than one join path connects \"%s\" to \"%s\"; "
				                            "the model must disambiguate before this can be answered",
				                            root.name, name);
			}
		}
		// Root-first, so every join attaches to a dataset already in the tree.
		for (auto entry = path.rbegin(); entry != path.rend(); ++entry) {
			if (added.insert(*entry).second) {
				joins.push_back({parent_edge[*entry], model.FindDataset(*entry)});
			}
		}
	}
	return joins;
}

unique_ptr<ParsedExpression> JoinCondition(const Model &model, const Relationship &relationship) {
	unique_ptr<ParsedExpression> condition;
	for (idx_t i = 0; i < relationship.from_columns.size(); i++) {
		unique_ptr<ParsedExpression> left = make_uniq<ColumnRefExpression>(Identifier(relationship.from_columns[i]),
		                                                                   Identifier(relationship.from_dataset));
		unique_ptr<ParsedExpression> right =
		    make_uniq<ColumnRefExpression>(Identifier(relationship.to_columns[i]), Identifier(relationship.to_dataset));
		// Ossie 0.3.0.dev0 relationship from_columns / to_columns name dataset fields, not source columns,
		// so each side must be expanded to its field expression against the bound source alias.
		InlineFields(model, left);
		InlineFields(model, right);
		auto equality =
		    make_uniq<ComparisonExpression>(ExpressionType::COMPARE_EQUAL, std::move(left), std::move(right));
		if (!condition) {
			condition = std::move(equality);
		} else {
			condition = make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(condition),
			                                             std::move(equality));
		}
	}
	return condition;
}

} // namespace

unique_ptr<SelectStatement> Compile(const Model &model, const vector<string> &metrics, const vector<string> &dimensions,
                                    const vector<string> &filters, const CompileOptions &options) {
	if (metrics.empty()) {
		throw InvalidInputException("ossie: at least one metric is required");
	}

	auto select = make_uniq<SelectNode>();
	case_insensitive_set_t grains;
	case_insensitive_set_t metric_datasets;
	bool has_grainless = false;
	string grainless_metric;
	vector<unique_ptr<ParsedExpression>> metric_expressions;

	for (auto &metric_name : metrics) {
		auto metric = model.FindMetric(metric_name);
		if (!metric) {
			throw InvalidInputException(
			    "ossie: model \"%s\" has no metric named \"%s\".%s", model.name, metric_name,
			    StringUtil::CandidatesErrorMessage(MetricNames(model), metric_name, "Did you mean"));
		}
		// Refused rather than computed: grouped by date and category, a running total ordered by date
		// alone runs across categories, and ties on date make the order, and so the number, arbitrary.
		auto window = FindWindow(*metric->expression.tree);
		if (window) {
			throw InvalidInputException(
			    "ossie: metric \"%s\" uses the window function %s, whose result changes with the dimensions "
			    "requested in a way the model does not define: the rows it runs over depend on the request, but "
			    "its partition and order are fixed in the metric. Window metrics are not supported yet",
			    metric->name, StringUtil::Upper(window->FunctionName().GetIdentifierName()));
		}

		bool metric_grainless = false;
		CollectGrains(model, *metric->expression.tree, metric->name, grains, metric_grainless);
		CollectDatasets(*metric->expression.tree, metric_datasets);
		if (metric_grainless) {
			has_grainless = true;
			grainless_metric = metric->name;
		}

		auto expr = metric->expression.tree->Copy();
		InlineFields(model, expr);
		expr->SetAlias(Identifier(metric->name));
		metric_expressions.push_back(std::move(expr));
	}

	// One query has one set of rows to group, so every aggregate must sit at the same grain.
	if (grains.size() > 1) {
		auto names = SortedNames(grains);
		throw InvalidInputException("ossie: these metrics aggregate at %s different grains (%s). Computing "
		                            "them together needs one aggregate per grain, which is not supported yet",
		                            to_string(grains.size()), StringUtil::Join(names, ", "));
	}
	if (grains.empty()) {
		if (has_grainless) {
			throw InvalidInputException("ossie: metric \"%s\" has an aggregate with no column reference, so "
			                            "there is no dataset to aggregate over. Qualify it, for example "
			                            "COUNT(store_sales.ss_item_sk) rather than COUNT(*)",
			                            grainless_metric);
		}
		throw InvalidInputException("ossie: no requested metric contains an aggregate, so the query has no "
		                            "grain to group by");
	}
	// A grainless aggregate is safe once one grain exists: fan-out is refused below, so the joined
	// row count equals the root row count.
	auto &root = *model.FindDataset(*grains.begin());

	// A metric may reference a second dataset as a scalar, which still has to be joined.
	vector<string> required;
	case_insensitive_set_t required_seen;
	for (auto &name : SortedNames(metric_datasets)) {
		AddRequired(required, required_seen, name, root.name);
	}
	for (auto &request : dimensions) {
		auto dimension = ResolveDimension(model, request);
		AddRequired(required, required_seen, dimension.dataset->name, root.name);
		auto index = select->select_list.size();
		dimension.expr->SetAlias(Identifier(dimension.alias));
		select->select_list.push_back(std::move(dimension.expr));
		auto group_expr = select->select_list[index]->Copy();
		// DuckDB interprets a bare integer literal in GROUP BY as a 1-based SELECT-list ordinal;
		// casting keeps a constant integer dimension a value expression instead of a column index.
		if (group_expr->GetExpressionClass() == ExpressionClass::CONSTANT &&
		    group_expr->Cast<ConstantExpression>().GetLiteral().kind == LiteralKind::INTEGER) {
			group_expr = make_uniq<CastExpression>(LogicalType::BIGINT, std::move(group_expr));
		}
		select->groups.group_expressions.push_back(std::move(group_expr));
	}
	if (!select->groups.group_expressions.empty()) {
		GroupingSet grouping_set;
		for (idx_t i = 0; i < select->groups.group_expressions.size(); i++) {
			grouping_set.insert(ProjectionIndex(i));
		}
		select->groups.grouping_sets.push_back(std::move(grouping_set));
	}

	for (auto &expr : metric_expressions) {
		select->select_list.push_back(std::move(expr));
	}

	// Filters may reference datasets nothing else does, which pulls in a join.
	for (auto &request : filters) {
		auto filter = ResolveFilter(model, request, options);
		case_insensitive_set_t referenced;
		CollectDatasets(*filter.expr, referenced);
		for (auto &name : SortedNames(referenced)) {
			AddRequired(required, required_seen, name, root.name);
		}

		auto &target = filter.is_aggregate ? select->having : select->where_clause;
		if (!target) {
			target = std::move(filter.expr);
		} else {
			target = make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(target),
			                                          std::move(filter.expr));
		}
	}

	auto planned_joins = PlanJoins(model, root, required);
	for (auto &planned : planned_joins) {
		bool moving_to_target = StringUtil::CIEquals(planned.relationship->to_dataset, planned.dataset->name);
		if (FansOut(*planned.relationship, moving_to_target)) {
			throw InvalidInputException("ossie: joining \"%s\" repeats each \"%s\" row once per match, which "
			                            "would inflate every aggregate. Relationship \"%s\" is %s",
			                            planned.dataset->name, root.name, planned.relationship->name,
			                            CardinalityName(planned.relationship->cardinality));
		}
	}

	unique_ptr<TableRef> from = BindTable(root);
	for (auto &planned : planned_joins) {
		auto join = make_uniq<JoinRef>(JoinRefType::REGULAR);
		// Ossie does not declare a join type. INNER matches hand-written SQL, but drops fact rows
		// where the foreign key is NULL; an override belongs here when one is needed.
		join->type = JoinType::INNER;
		join->left = std::move(from);
		join->right = BindTable(*planned.dataset);
		join->condition = JoinCondition(model, *planned.relationship);
		from = std::move(join);
	}

	select->from_table = std::move(from);
	select->aggregate_handling = AggregateHandling::STANDARD_HANDLING;

	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(select);
	return statement;
}

string CompileToSQL(const Model &model, const vector<string> &metrics, const vector<string> &dimensions,
                    const vector<string> &filters, const CompileOptions &options) {
	return Compile(model, metrics, dimensions, filters, options)->ToString();
}

} // namespace ossie
} // namespace duckdb
