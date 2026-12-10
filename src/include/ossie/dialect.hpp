#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/parser/parsed_expression.hpp"

namespace duckdb {
namespace ossie {

//! Executable expression forms, in order of preference:
//!   1. Top-level `expression.sql`, written in `OSSIE_SQL_2026` (the sole portable form in Ossie 0.3.0.dev0),
//!      lowered to DuckDB in dialect.cpp.
//!   2. `DUCKDB` in `expression.nonportable_dialects`, executed directly as DuckDB SQL.
//!   3. `ANSI_SQL` in `expression.nonportable_dialects`, executed directly as DuckDB SQL.
//! An `OSSIE_SQL_2026` entry inside `nonportable_dialects` is opaque per apache/ossie#868 and is not executed.
//! constexpr rather than defined in dialect.cpp: parser.cpp builds a namespace-scope array from these, and
//! a definition in another translation unit could still be uninitialized when that array is.
constexpr const char *OSSIE_SQL_2026 = "OSSIE_SQL_2026";
constexpr const char *DUCKDB_SQL = "DUCKDB";
constexpr const char *ANSI_SQL = "ANSI_SQL";

//! Rewrite an OSSIE_SQL_2026 expression tree in place into one DuckDB executes with the meaning the
//! Ossie expression language gives it. Functions DuckDB lacks or spells differently are replaced by
//! equivalent trees. A construct whose result the language leaves undefined, or that has no faithful
//! DuckDB equivalent, is refused with an InvalidInputException naming it, so a model fails at load
//! rather than returning a number nobody specified. `context` begins every error: the caller
//! prefixes it, "ossie_load: field ..." at load or "ossie: filter ..." for a request.
void LowerOssieSql2026(unique_ptr<ParsedExpression> &expr, const string &context);

//! Named SQL aggregate functions recognized across validation, grain analysis, and filter routing.
bool IsAggregateName(const string &name);

} // namespace ossie
} // namespace duckdb
