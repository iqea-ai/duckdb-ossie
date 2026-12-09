#include "ossie/dialect.hpp"
#include "ossie/names.hpp"

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/to_string.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/literal.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"

// The Ossie expression language (core-spec/expression_language.md) is a SQL subset. Most of it is
// spelled the same in DuckDB, so the tree DuckDB's parser produces is already right. This file handles
// the rest, in three kinds:
//
//   * a function DuckDB spells differently or lacks (NVL, IFF, CHARINDEX, DATEADD, ...) becomes the
//     equivalent DuckDB tree;
//   * a function DuckDB has under the same name but with a different result is wrapped so the result
//     matches: CONCAT, GREATEST and LEAST skip NULL arguments in DuckDB, while NULL in gives NULL out
//     for the language's own `||` and in standard SQL;
//   * a construct whose result the language does not define, and on which engines disagree, is
//     refused at load. Guessing would return a number that is right on one engine and wrong on the
//     next, which is the one outcome this extension exists to prevent.

namespace duckdb {
namespace ossie {

namespace {

using Children = vector<unique_ptr<ParsedExpression>>;

unique_ptr<ParsedExpression> Call(const string &name, Children children) {
	return make_uniq<FunctionExpression>(Identifier(name), std::move(children));
}

unique_ptr<ParsedExpression> Concatenate(unique_ptr<ParsedExpression> left, unique_ptr<ParsedExpression> right) {
	Children children;
	children.push_back(std::move(left));
	children.push_back(std::move(right));
	return make_uniq<FunctionExpression>(Identifier("||"), std::move(children), nullptr, nullptr, false, true);
}

unique_ptr<ParsedExpression> IsNull(unique_ptr<ParsedExpression> operand) {
	Children children;
	children.push_back(std::move(operand));
	return make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NULL, std::move(children));
}

//! COALESCE(left, right): the tree DuckDB's own parser builds for IFNULL, which is not a function in its
//! catalog but an operator.
unique_ptr<ParsedExpression> Coalesce(unique_ptr<ParsedExpression> left, unique_ptr<ParsedExpression> right) {
	auto result = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_COALESCE);
	result->GetChildrenMutable().push_back(std::move(left));
	result->GetChildrenMutable().push_back(std::move(right));
	return std::move(result);
}

unique_ptr<ParsedExpression> Null() {
	return ConstantExpression::Null();
}

unique_ptr<ParsedExpression> Integer(int32_t value) {
	return ConstantExpression::Integer(value);
}

//! CASE WHEN `condition` THEN `then_expr` ELSE `else_expr` END
unique_ptr<ParsedExpression> Case(unique_ptr<ParsedExpression> condition, unique_ptr<ParsedExpression> then_expr,
                                  unique_ptr<ParsedExpression> else_expr) {
	auto result = make_uniq<CaseExpression>();
	CaseCheck check;
	check.when_expr = std::move(condition);
	check.then_expr = std::move(then_expr);
	result->CaseChecksMutable().push_back(std::move(check));
	result->ElseMutable() = std::move(else_expr);
	return std::move(result);
}

//! NULL if any argument is NULL, otherwise `expr`. The arguments are copied, so `expr` keeps its own.
unique_ptr<ParsedExpression> NullIfAnyNull(const Children &arguments, unique_ptr<ParsedExpression> expr) {
	unique_ptr<ParsedExpression> any_null;
	for (auto &argument : arguments) {
		auto test = IsNull(argument->Copy());
		any_null = any_null ? make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_OR, std::move(any_null),
		                                                       std::move(test))
		                    : std::move(test);
	}
	return Case(std::move(any_null), Null(), std::move(expr));
}

void RequireArgumentCount(const Children &args, const string &name, idx_t minimum, idx_t maximum,
                          const string &spelling, const string &context) {
	auto count = args.size();
	if (count < minimum || count > maximum) {
		throw InvalidInputException("%s calls %s with %s argument(s); OSSIE_SQL_2026 defines it as %s", context,
		                            StringUtil::Upper(name), to_string(count), spelling);
	}
}

//! The date part of DATEADD, DATEDIFF or DATE_TRUNC. The language writes it bare (`DATEADD(day, 7, d)`),
//! which DuckDB's parser reads as a column named `day`; the quoted form (`'day'`) is accepted as well.
string DatePart(const ParsedExpression &argument, const string &function_name, const string &context) {
	string part;
	if (argument.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto names = ColumnNames(argument.Cast<ColumnRefExpression>());
		if (names.size() == 1) {
			part = names[0];
		}
	} else if (argument.GetExpressionClass() == ExpressionClass::CONSTANT) {
		auto &literal = argument.Cast<ConstantExpression>().GetLiteral();
		if (literal.kind == LiteralKind::STRING) {
			part = literal.text;
		}
	}
	part = StringUtil::Lower(part);
	static const char *const PARTS[] = {"year", "quarter", "month", "week", "day", "hour", "minute", "second"};
	for (auto known : PARTS) {
		if (part == known) {
			return part;
		}
	}
	throw InvalidInputException("%s calls %s with date part %s; OSSIE_SQL_2026 defines year, "
	                            "quarter, month, week, day, hour, minute and second",
	                            context, StringUtil::Upper(function_name), argument.ToString());
}

//! Returns the replacement for `function`, or nullptr to keep it as it is.
unique_ptr<ParsedExpression> LowerFunction(FunctionExpression &function, const string &context) {
	auto &qualified = function.GetQualifiedName();
	if (function.IsOperator() || !qualified.Schema().empty() || !qualified.Catalog().empty()) {
		return nullptr;
	}
	auto name = StringUtil::Lower(function.FunctionName().GetIdentifierName());
	static const char *const LOWERED[] = {"nvl",
	                                      "iff",
	                                      "nvl2",
	                                      "zeroifnull",
	                                      "nullifzero",
	                                      "charindex",
	                                      "startswith",
	                                      "endswith",
	                                      "to_date",
	                                      "to_timestamp",
	                                      "dateadd",
	                                      "datediff",
	                                      "date_trunc",
	                                      "date_part",
	                                      "concat",
	                                      "greatest",
	                                      "least",
	                                      "regexp_like",
	                                      "metric",
	                                      "approx_percentile",
	                                      "truncate",
	                                      "regexp_count",
	                                      "current_timestamp",
	                                      "current_time"};
	bool lowered = false;
	for (auto candidate : LOWERED) {
		lowered = lowered || name == candidate;
	}
	if (!lowered) {
		return nullptr;
	}
	if (name == "regexp_like") {
		throw InvalidInputException(
		    "%s calls REGEXP_LIKE, whose result OSSIE_SQL_2026 does not define: engines disagree on "
		    "whether the pattern must match the whole string (Snowflake) or any part of it (Databricks, "
		    "BigQuery). Use LIKE, or give the expression an ANSI_SQL variant that says which you mean",
		    context);
	}
	if (name == "metric") {
		throw InvalidInputException(
		    "%s calls METRIC(), which is reserved in OSSIE_SQL_2026 for Layer 2 metric definitions and must not be "
		    "called in model expressions",
		    context);
	}
	// Only now inspect/take arguments: a call left as it is must keep them untouched.
	for (auto &argument : function.GetArgumentsMutable()) {
		if (argument.HasName()) {
			return nullptr;
		}
	}
	// DATE_PART / EXTRACT only need rewriting for DAYOFWEEK (ISO 8601: Monday = 1 .. Sunday = 7 per
	// apache/ossie#848; DuckDB's dayofweek returns 0 = Sunday .. 6 = Saturday, while isodow is ISO 1..7).
	if (name == "date_part") {
		auto &fn_args = function.GetArgumentsMutable();
		if (fn_args.size() != 2 || fn_args[0].GetExpression().GetExpressionClass() != ExpressionClass::CONSTANT) {
			return nullptr;
		}
		auto &literal = fn_args[0].GetExpression().Cast<ConstantExpression>().GetLiteral();
		if (literal.kind != LiteralKind::STRING || !StringUtil::CIEquals(literal.text, "dayofweek")) {
			return nullptr;
		}
		fn_args[0].GetExpressionMutable() = ConstantExpression::String("isodow");
		return nullptr;
	}
	Children args;
	for (auto &argument : function.GetArgumentsMutable()) {
		args.push_back(std::move(argument.GetExpressionMutable()));
	}

	if (name == "nvl") {
		RequireArgumentCount(args, name, 2, 2, "NVL(expr, default)", context);
		return Coalesce(std::move(args[0]), std::move(args[1]));
	}
	if (name == "iff") {
		// DuckDB's parser turns IF into this CASE itself; IFF is the same function under another name.
		RequireArgumentCount(args, name, 3, 3, "IFF(condition, true_result, false_result)", context);
		return Case(std::move(args[0]), std::move(args[1]), std::move(args[2]));
	}
	if (name == "nvl2") {
		RequireArgumentCount(args, name, 3, 3, "NVL2(expr, not_null_result, null_result)", context);
		return Case(IsNull(std::move(args[0])), std::move(args[2]), std::move(args[1]));
	}
	if (name == "zeroifnull") {
		RequireArgumentCount(args, name, 1, 1, "ZEROIFNULL(expr)", context);
		return Coalesce(std::move(args[0]), Integer(0));
	}
	if (name == "nullifzero") {
		RequireArgumentCount(args, name, 1, 1, "NULLIFZERO(expr)", context);
		args.push_back(Integer(0));
		return Call("nullif", std::move(args));
	}
	if (name == "charindex") {
		RequireArgumentCount(args, name, 2, 2, "CHARINDEX(substr, str)", context);
		Children swapped;
		swapped.push_back(std::move(args[1]));
		swapped.push_back(std::move(args[0]));
		return Call("strpos", std::move(swapped));
	}
	if (name == "startswith") {
		RequireArgumentCount(args, name, 2, 2, "STARTSWITH(str, prefix)", context);
		return Call("starts_with", std::move(args));
	}
	if (name == "endswith") {
		RequireArgumentCount(args, name, 2, 2, "ENDSWITH(str, suffix)", context);
		return Call("suffix", std::move(args));
	}
	if (name == "to_date" || name == "to_timestamp") {
		auto is_date = name == "to_date";
		if (args.size() != 1) {
			throw InvalidInputException(
			    "%s calls %s with a format argument. Format models differ between engines and "
			    "the format-string form is EXPERIMENTAL in OSSIE_SQL_2026; write the value as an ISO-8601 "
			    "string, which %s(string) parses the same everywhere",
			    context, StringUtil::Upper(name), StringUtil::Upper(name));
		}
		return make_uniq<CastExpression>(is_date ? LogicalType::DATE : LogicalType::TIMESTAMP, std::move(args[0]));
	}
	if (name == "dateadd") {
		RequireArgumentCount(args, name, 3, 3, "DATEADD(part, amount, date_expr)", context);
		auto part = DatePart(*args[0], name, context);
		Children interval;
		interval.push_back(std::move(args[1]));
		Children added;
		added.push_back(std::move(args[2]));
		added.push_back(Call("to_" + part + "s", std::move(interval)));
		return Call("date_add", std::move(added));
	}
	if (name == "datediff" || name == "date_trunc") {
		auto is_diff = name == "datediff";
		RequireArgumentCount(args, name, is_diff ? 3 : 2, is_diff ? 3 : 2,
		                     is_diff ? "DATEDIFF(part, start_date, end_date)" : "DATE_TRUNC(part, date_expr)", context);
		auto part = DatePart(*args[0], name, context);
		args[0] = ConstantExpression::String(part);
		if (is_diff && part == "week") {
			// OSSIE_SQL_2026 (apache/ossie#816) defines week boundaries as DATE_TRUNC('week', ...) (Monday).
			// DuckDB's datediff('week', Sun, Mon) returns 0; truncating both sides aligns on Monday boundaries.
			auto trunc_week = [](unique_ptr<ParsedExpression> expr) {
				Children trunc_args;
				trunc_args.push_back(ConstantExpression::String("week"));
				trunc_args.push_back(std::move(expr));
				return Call("date_trunc", std::move(trunc_args));
			};
			args[1] = trunc_week(std::move(args[1]));
			args[2] = trunc_week(std::move(args[2]));
		}
		return Call(name, std::move(args));
	}
	if (name == "concat") {
		if (args.empty()) {
			RequireArgumentCount(args, name, 1, NumericLimits<idx_t>::Maximum(), "CONCAT(str1, str2, ...)", context);
		}
		if (args.size() == 1) {
			return make_uniq<CastExpression>(LogicalType::VARCHAR, std::move(args[0]));
		}
		auto result = std::move(args[0]);
		for (idx_t i = 1; i < args.size(); i++) {
			result = Concatenate(std::move(result), std::move(args[i]));
		}
		return result;
	}
	if (name == "greatest" || name == "least") {
		RequireArgumentCount(args, name, 1, NumericLimits<idx_t>::Maximum(),
		                     StringUtil::Upper(name) + "(val1, val2, ...)", context);
		Children copies;
		for (auto &argument : args) {
			copies.push_back(argument->Copy());
		}
		return NullIfAnyNull(args, Call(name, std::move(copies)));
	}
	if (name == "approx_percentile") {
		RequireArgumentCount(args, name, 2, 2, "APPROX_PERCENTILE(expr, p)", context);
		return make_uniq<FunctionExpression>(Identifier("approx_quantile"), std::move(args),
		                                     std::move(function.FilterMutable()), std::move(function.OrderByMutable()),
		                                     function.Distinct());
	}
	if (name == "truncate") {
		RequireArgumentCount(args, name, 1, 2, "TRUNCATE(x, d)", context);
		return Call("trunc", std::move(args));
	}
	if (name == "regexp_count") {
		RequireArgumentCount(args, name, 2, 2, "REGEXP_COUNT(str, pattern)", context);
		Children len_args;
		len_args.push_back(Call("regexp_extract_all", std::move(args)));
		return Call("len", std::move(len_args));
	}
	if (name == "current_timestamp" || name == "current_time") {
		RequireArgumentCount(args, name, 0, 0, StringUtil::Upper(name) + "()", context);
		return Call("get_" + name, {});
	}
	return nullptr;
}

//! OSSIE_SQL_2026 (apache/ossie#587) defines default NULL placement in window ORDER BY as NULLS LAST for
//! ASC and NULLS FIRST for DESC. DuckDB defaults to NULLS LAST for both and allows session overrides via
//! default_null_order, so emit explicit NULLS FIRST / NULLS LAST whenever omitted.
void LowerWindow(WindowExpression &window, const string &context) {
	auto &qualified = window.GetQualifiedName();
	if (qualified.Schema().empty() && qualified.Catalog().empty() &&
	    StringUtil::CIEquals(window.FunctionName().GetIdentifierName(), "metric")) {
		throw InvalidInputException(
		    "%s calls METRIC(), which is reserved in OSSIE_SQL_2026 for Layer 2 metric definitions and must not be "
		    "called in model expressions",
		    context);
	}
	auto normalize = [](vector<OrderByNode> &orders) {
		for (auto &order : orders) {
			if (order.type == OrderType::ORDER_DEFAULT) {
				order.type = OrderType::ASCENDING;
			}
			if (order.null_order == OrderByNullType::ORDER_DEFAULT) {
				order.null_order =
				    order.type == OrderType::DESCENDING ? OrderByNullType::NULLS_FIRST : OrderByNullType::NULLS_LAST;
			}
		}
	};
	normalize(window.OrderByMutable());
	normalize(window.ArgOrdersMutable());
}

//! TIMESTAMP_NTZ is the language's wall-clock timestamp; DuckDB calls it TIMESTAMP.
void LowerCast(CastExpression &cast) {
	auto &target = cast.TargetType();
	if (!target.GetSchema().empty() || !target.GetCatalog().empty()) {
		return;
	}
	if (StringUtil::CIEquals(target.GetTypeName().GetIdentifierName(), "timestamp_ntz")) {
		cast.SetTargetType(TypeExpression::FromLogicalType(LogicalType::TIMESTAMP));
	}
}

void Lower(unique_ptr<ParsedExpression> &expr, const string &context) {
	ParsedExpressionIterator::EnumerateChildren(*expr,
	                                            [&](unique_ptr<ParsedExpression> &child) { Lower(child, context); });
	switch (expr->GetExpressionClass()) {
	case ExpressionClass::FUNCTION: {
		auto replacement = LowerFunction(expr->Cast<FunctionExpression>(), context);
		if (replacement) {
			replacement->SetAlias(expr->GetAlias());
			expr = std::move(replacement);
		}
		break;
	}
	case ExpressionClass::CAST:
		LowerCast(expr->Cast<CastExpression>());
		break;
	case ExpressionClass::WINDOW:
		LowerWindow(expr->Cast<WindowExpression>(), context);
		break;
	case ExpressionClass::SUBQUERY:
		throw InvalidInputException("%s contains a subquery, which OSSIE_SQL_2026 does not support", context);
	default:
		break;
	}
}

} // namespace

void LowerOssieSql2026(unique_ptr<ParsedExpression> &expr, const string &context) {
	Lower(expr, context);
}

bool IsAggregateName(const string &name) {
	static const case_insensitive_set_t AGGREGATES {"sum",
	                                                "count",
	                                                "avg",
	                                                "min",
	                                                "max",
	                                                "stddev",
	                                                "stddev_pop",
	                                                "stddev_samp",
	                                                "variance",
	                                                "var_pop",
	                                                "var_samp",
	                                                "median",
	                                                "mode",
	                                                "string_agg",
	                                                "list",
	                                                "first",
	                                                "last",
	                                                "bool_and",
	                                                "bool_or",
	                                                "arg_max",
	                                                "arg_min",
	                                                "quantile",
	                                                "quantile_cont",
	                                                "quantile_disc",
	                                                "percentile_cont",
	                                                "percentile_disc",
	                                                "approx_count_distinct",
	                                                "approx_quantile",
	                                                "approx_percentile",
	                                                "count_star",
	                                                "product",
	                                                "histogram"};
	return AGGREGATES.find(name) != AGGREGATES.end();
}

} // namespace ossie
} // namespace duckdb
