#include "ossie/validate.hpp"

#include "ossie/dialect.hpp"
#include "ossie/names.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"

namespace duckdb {
namespace ossie {

namespace {

string Render(const ColumnRefExpression &colref) {
	return StringUtil::Join(colref.ColumnNames(), ".");
}

bool IsAggFunction(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::FUNCTION) {
		return false;
	}
	auto &func = expr.Cast<FunctionExpression>();
	auto &qname = func.GetQualifiedName();
	if (func.IsOperator() || !qname.Catalog().empty() || !qname.Schema().empty()) {
		return false;
	}
	return StringUtil::CIEquals(func.FunctionName().GetIdentifierName(), "agg");
}

bool IsAggWindow(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::WINDOW) {
		return false;
	}
	auto &window = expr.Cast<WindowExpression>();
	auto &qname = window.GetQualifiedName();
	if (!qname.Catalog().empty() || !qname.Schema().empty()) {
		return false;
	}
	return StringUtil::CIEquals(window.FunctionName().GetIdentifierName(), "agg");
}

// Ossie 0.3.0.dev0 (apache/ossie#486, core-spec/spec.md "Name Resolution") defines strict name resolution:
// field expressions reference source columns, while primary_key, unique_keys, relationship from_columns /
// to_columns, and model-scoped metric expressions must all reference declared dataset fields.
void ValidateKeyFields(const Dataset &dataset, const vector<string> &key, const string &key_label) {
	if (key.empty()) {
		throw InvalidInputException("ossie_load: dataset \"%s\" has an empty %s", dataset.name, key_label);
	}
	case_insensitive_set_t seen;
	for (auto &field_name : key) {
		if (field_name.empty()) {
			throw InvalidInputException("ossie_load: dataset \"%s\" has an empty field name in %s", dataset.name,
			                            key_label);
		}
		if (!seen.insert(field_name).second) {
			throw InvalidInputException("ossie_load: dataset \"%s\" names field \"%s\" more than once in %s",
			                            dataset.name, field_name, key_label);
		}
		if (!dataset.FindField(field_name)) {
			throw InvalidInputException("ossie_load: dataset \"%s\" %s references undeclared field \"%s\"",
			                            dataset.name, key_label, field_name);
		}
	}
}

void ValidateKeys(const Dataset &dataset) {
	if (!dataset.primary_key.empty()) {
		ValidateKeyFields(dataset, dataset.primary_key, "'primary_key'");
	}
	for (idx_t i = 0; i < dataset.unique_keys.size(); i++) {
		ValidateKeyFields(dataset, dataset.unique_keys[i], "'unique_keys'");
	}
}

void ValidateFieldNode(const Dataset &dataset, const Field &field, const ParsedExpression &expr,
                       const string &context) {
	if (expr.GetExpressionClass() == ExpressionClass::STAR) {
		throw InvalidInputException("ossie_load: %s uses '*', which is not allowed in a field expression", context);
	}
	if (field.expression.dialect == OSSIE_SQL_2026 && (IsAggFunction(expr) || IsAggWindow(expr))) {
		throw InvalidInputException("ossie_load: %s calls AGG(), which is only allowed in metric expressions", context);
	}
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &colref = expr.Cast<ColumnRefExpression>();
		auto names = ColumnNames(colref);
		if (names.size() > 2 || (names.size() == 2 && !StringUtil::CIEquals(names[0], dataset.name))) {
			throw InvalidInputException("ossie_load: %s references \"%s\", but a field expression may only "
			                            "reference its own dataset \"%s\" -- crossing datasets would require a join",
			                            context, Render(colref), dataset.name);
		}
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { ValidateFieldNode(dataset, field, child, context); });
}

void ValidateFieldExpression(const Dataset &dataset, const Field &field) {
	auto context = StringUtil::Format("field \"%s.%s\"", dataset.name, field.name);
	ValidateFieldNode(dataset, field, *field.expression.tree, context);
}

void ValidateDatasetMetricNode(const Dataset &dataset, const Metric &metric, const ParsedExpression &expr,
                               const string &context, bool has_source_field) {
	if (IsAggWindow(expr)) {
		throw InvalidInputException(
		    "ossie_load: %s calls AGG() as a window function, which Ossie 0.3.0.dev0 does not allow", context);
	}
	if (IsAggFunction(expr)) {
		auto &func = expr.Cast<FunctionExpression>();
		if (func.Filter()) {
			throw InvalidInputException(
			    "ossie_load: %s calls AGG() with a FILTER clause, which Ossie 0.3.0.dev0 does not allow", context);
		}
		auto &args = func.GetArguments();
		if (func.Distinct() || args.size() != 1 || args[0].HasName() ||
		    args[0].GetExpression().GetExpressionClass() != ExpressionClass::COLUMN_REF) {
			throw InvalidInputException(
			    "ossie_load: %s calls AGG() with an invalid argument; in a dataset-scoped metric, AGG() may only "
			    "evaluate a measure of a measure-relation source as AGG(source.measure)",
			    context);
		}
		auto names = ColumnNames(args[0].GetExpression().Cast<ColumnRefExpression>());
		if (names.size() == 2 && StringUtil::CIEquals(names[0], "source") && !has_source_field) {
			// Rule 9 (core-spec/spec.md "Metric Scoping"): DuckDB tables and views are not Layer 2 measure
			// relations, so AGG(source.measure) MUST be rejected rather than rewritten to an ordinary aggregate.
			throw InvalidInputException(
			    "ossie_load: %s calls AGG(source.%s), which requires a measure-relation source; DuckDB table and "
			    "view sources do not expose measure columns",
			    context, names[1]);
		}
		throw InvalidInputException(
		    "ossie_load: %s calls AGG(%s); in a dataset-scoped metric, AGG() may only take source.<measure> on a "
		    "measure-relation source, not a field or metric",
		    context, Render(args[0].GetExpression().Cast<ColumnRefExpression>()));
	}

	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &colref = expr.Cast<ColumnRefExpression>();
		auto names = ColumnNames(colref);
		if (names.size() == 1) {
			if (!dataset.FindField(names[0])) {
				if (dataset.FindMetric(names[0])) {
					throw InvalidInputException(
					    "ossie_load: %s references dataset metric \"%s\"; a dataset-scoped metric cannot reference "
					    "another metric",
					    context, names[0]);
				}
				throw InvalidInputException(
				    "ossie_load: %s references undeclared field \"%s\" (in a dataset-scoped metric, write a declared "
				    "field unqualified or a source column as source.<column>)",
				    context, names[0]);
			}
			return;
		}
		if (names.size() == 2 && StringUtil::CIEquals(names[0], "source")) {
			if (has_source_field) {
				// Rule 3: `source` is not reserved; a field named `source` shadows the `source.` qualifier.
				throw InvalidInputException(
				    "ossie_load: %s references \"%s\", but dataset \"%s\" declares a field named \"source\", which "
				    "shadows the source qualifier",
				    context, Render(colref), dataset.name);
			}
			return;
		}
		throw InvalidInputException(
		    "ossie_load: %s references \"%s\"; a dataset-scoped metric may only reference its own declared fields "
		    "unqualified or source.<column> (cross-dataset metrics must be declared at the model root)",
		    context, Render(colref));
	}

	ParsedExpressionIterator::EnumerateChildren(expr, [&](const ParsedExpression &child) {
		ValidateDatasetMetricNode(dataset, metric, child, context, has_source_field);
	});
}

void ValidateDatasetMetric(const Dataset &dataset, const Metric &metric) {
	auto context = StringUtil::Format("metric \"%s\"", metric.QualifiedName());
	bool has_source_field = dataset.FindField("source") != nullptr;
	ValidateDatasetMetricNode(dataset, metric, *metric.expression.tree, context, has_source_field);
}

void ValidateModelMetricNode(const Model &model, const Metric &metric, const ParsedExpression &expr,
                             const string &context, bool inside_aggregate) {
	if (IsAggWindow(expr)) {
		throw InvalidInputException(
		    "ossie_load: %s calls AGG() as a window function, which Ossie 0.3.0.dev0 does not allow", context);
	}
	if (IsAggFunction(expr)) {
		if (inside_aggregate) {
			throw InvalidInputException(
			    "ossie_load: %s calls AGG() inside an aggregate function, which is not allowed (dataset-scoped "
			    "metrics are already aggregated)",
			    context);
		}
		auto &func = expr.Cast<FunctionExpression>();
		if (func.Filter()) {
			throw InvalidInputException(
			    "ossie_load: %s calls AGG() with a FILTER clause, which Ossie 0.3.0.dev0 does not allow", context);
		}
		auto &args = func.GetArguments();
		if (func.Distinct() || args.size() != 1 || args[0].HasName() ||
		    args[0].GetExpression().GetExpressionClass() != ExpressionClass::COLUMN_REF) {
			throw InvalidInputException(
			    "ossie_load: %s calls AGG() with an invalid argument; expected a single dataset.metric reference",
			    context);
		}
		auto &arg_ref = args[0].GetExpression().Cast<ColumnRefExpression>();
		auto names = ColumnNames(arg_ref);
		if (names.size() != 2) {
			throw InvalidInputException(
			    "ossie_load: %s calls AGG(%s); AGG() in a model-scoped metric may only evaluate a dataset-scoped "
			    "metric as AGG(dataset.metric)",
			    context, Render(arg_ref));
		}
		auto dataset = model.FindDataset(names[0]);
		if (!dataset) {
			throw InvalidInputException("ossie_load: %s calls AGG(%s), referencing undeclared dataset \"%s\"", context,
			                            Render(arg_ref), names[0]);
		}
		if (!dataset->FindMetric(names[1])) {
			if (dataset->FindField(names[1])) {
				throw InvalidInputException(
				    "ossie_load: %s calls AGG(%s.%s), which is a field, not a dataset-scoped metric", context,
				    dataset->name, names[1]);
			}
			throw InvalidInputException("ossie_load: %s calls AGG(%s.%s), which is not a declared metric of dataset "
			                            "\"%s\"",
			                            context, dataset->name, names[1], dataset->name);
		}
		return;
	}

	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &colref = expr.Cast<ColumnRefExpression>();
		auto names = ColumnNames(colref);
		if (names.size() != 2) {
			throw InvalidInputException("ossie_load: %s references \"%s\"; a metric must qualify every column "
			                            "as dataset.field so its grain is unambiguous",
			                            context, Render(colref));
		}
		auto dataset = model.FindDataset(names[0]);
		if (!dataset) {
			if (StringUtil::CIEquals(names[0], "source")) {
				throw InvalidInputException(
				    "ossie_load: %s references \"%s\"; model-scoped metrics cannot reference source columns "
				    "(source.<column> is only valid in dataset-scoped metrics)",
				    context, Render(colref));
			}
			throw InvalidInputException("ossie_load: %s references dataset \"%s\", which the model does not declare",
			                            context, names[0]);
		}
		if (!dataset->FindField(names[1])) {
			if (dataset->FindMetric(names[1])) {
				throw InvalidInputException(
				    "ossie_load: %s references dataset-scoped metric \"%s.%s\" directly; evaluate it with AGG(%s.%s)",
				    context, dataset->name, names[1], dataset->name, names[1]);
			}
			throw InvalidInputException("ossie_load: %s references undeclared field \"%s.%s\"", context, dataset->name,
			                            names[1]);
		}
		return;
	}

	bool child_inside_aggregate = inside_aggregate;
	if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto &func = expr.Cast<FunctionExpression>();
		auto &qname = func.GetQualifiedName();
		if (!func.IsOperator() && qname.Catalog().empty() && qname.Schema().empty() &&
		    IsAggregateName(func.FunctionName().GetIdentifierName())) {
			child_inside_aggregate = true;
		}
	}
	ParsedExpressionIterator::EnumerateChildren(expr, [&](const ParsedExpression &child) {
		ValidateModelMetricNode(model, metric, child, context, child_inside_aggregate);
	});
}

void ValidateMetricExpression(const Model &model, const Metric &metric) {
	auto context = StringUtil::Format("metric \"%s\"", metric.name);
	ValidateModelMetricNode(model, metric, *metric.expression.tree, context, false);
}

void ValidateRelationship(const Model &model, const Relationship &relationship) {
	auto context = StringUtil::Format("relationship \"%s\"", relationship.name);
	auto from = model.FindDataset(relationship.from_dataset);
	if (!from) {
		throw InvalidInputException("ossie_load: %s has 'from' dataset \"%s\", which the model does not declare",
		                            context, relationship.from_dataset);
	}
	auto to = model.FindDataset(relationship.to_dataset);
	if (!to) {
		throw InvalidInputException("ossie_load: %s has 'to' dataset \"%s\", which the model does not declare", context,
		                            relationship.to_dataset);
	}
	for (auto &col : relationship.from_columns) {
		if (!from->FindField(col)) {
			throw InvalidInputException("ossie_load: %s 'from_columns' references undeclared field \"%s.%s\"", context,
			                            from->name, col);
		}
	}
	for (auto &col : relationship.to_columns) {
		if (!to->FindField(col)) {
			throw InvalidInputException("ossie_load: %s 'to_columns' references undeclared field \"%s.%s\"", context,
			                            to->name, col);
		}
	}
}

} // namespace

void ValidateModel(const Model &model) {
	for (auto &dataset : model.datasets) {
		ValidateKeys(dataset);
		for (auto &field : dataset.fields) {
			ValidateFieldExpression(dataset, field);
		}
		for (auto &metric : dataset.metrics) {
			ValidateDatasetMetric(dataset, metric);
		}
	}

	case_insensitive_set_t relationship_names;
	for (auto &relationship : model.relationships) {
		if (!relationship_names.insert(relationship.name).second) {
			throw InvalidInputException("ossie_load: relationship \"%s\" is declared more than once",
			                            relationship.name);
		}
		ValidateRelationship(model, relationship);
	}

	for (auto &metric : model.metrics) {
		ValidateMetricExpression(model, metric);
	}
}

} // namespace ossie
} // namespace duckdb
