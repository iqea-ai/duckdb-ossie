#include "ossie/validate.hpp"

#include "ossie/names.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"

namespace duckdb {
namespace ossie {

namespace {

void VisitColumnRefs(const ParsedExpression &expr, const std::function<void(const ColumnRefExpression &)> &callback) {
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		callback(expr.Cast<ColumnRefExpression>());
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { VisitColumnRefs(child, callback); });
}

string Render(const ColumnRefExpression &colref) {
	return StringUtil::Join(colref.ColumnNames(), ".");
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

void ValidateFieldExpression(const Dataset &dataset, const Field &field) {
	auto context = StringUtil::Format("field \"%s.%s\"", dataset.name, field.name);
	VisitColumnRefs(*field.expression.tree, [&](const ColumnRefExpression &colref) {
		auto names = ColumnNames(colref);
		if (names.size() > 2 || (names.size() == 2 && !StringUtil::CIEquals(names[0], dataset.name))) {
			throw InvalidInputException("ossie_load: %s references \"%s\", but a field expression may only "
			                            "reference its own dataset \"%s\" -- crossing datasets would require a join",
			                            context, Render(colref), dataset.name);
		}
	});
}

void ValidateMetricExpression(const Model &model, const Metric &metric) {
	auto context = StringUtil::Format("metric \"%s\"", metric.name);
	VisitColumnRefs(*metric.expression.tree, [&](const ColumnRefExpression &colref) {
		auto names = ColumnNames(colref);
		if (names.size() != 2) {
			throw InvalidInputException("ossie_load: %s references \"%s\"; a metric must qualify every column "
			                            "as dataset.field so its grain is unambiguous",
			                            context, Render(colref));
		}
		auto dataset = model.FindDataset(names[0]);
		if (!dataset) {
			throw InvalidInputException("ossie_load: %s references dataset \"%s\", which the model does not declare",
			                            context, names[0]);
		}
		if (!dataset->FindField(names[1])) {
			throw InvalidInputException("ossie_load: %s references undeclared field \"%s.%s\"", context, dataset->name,
			                            names[1]);
		}
	});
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
