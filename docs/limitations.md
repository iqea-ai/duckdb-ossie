# What duckdb_ossie refuses, and why

A refusal is a feature here. An agent querying this extension cannot check the answer it gets
back, so a plausible wrong number is worse than an error. Everything below is a case where the
model, the request, or the format underdetermines the query — and the extension declines rather
than picking.

## Grain

**Metrics that aggregate at more than one grain.** `store_productivity` is
`SUM(store_sales.ss_ext_sales_price) / NULLIF(SUM(store.s_number_employees), 0)`. Joining `store`
to `store_sales` replicates each store's employee count once per sale line, so a naive `SUM` over
it is inflated by roughly the number of sales per store. Answering this correctly requires
computing each aggregate at its own grain and joining the results, which is not implemented.
`customer_lifetime_value` is refused for the same reason.

Note that a metric referencing a second dataset is *not* by itself a problem. Where the second
dataset is functionally determined by the grain — `item.i_category` inside an aggregate over
`store_sales` — its values are replicated onto fact rows without changing their count, and the
query compiles.

**Aggregates with no column reference (model-scoped).** A model-scoped metric defined as `COUNT(*)` names no
dataset. Asking for it alone leaves no candidate for the `FROM` clause; against the TPC-DS model the answer
could be 2.9M (sales), 100K (customers) or 12 (stores), with nothing to choose between them. Requesting it
*alongside* a metric that does have a grain works, since it then inherits that grain. Alternatively, declare
it as a **dataset-scoped** metric under `datasets[].metrics` — its grain is implicitly that dataset, so
`COUNT(*)` works standalone.

**Window-function metrics.** A metric such as `SUM(SUM(store_sales.ss_ext_sales_price)) OVER (ORDER
BY date_dim.d_date ...)` fixes its partition and order in the model, but the rows it runs over are
the groups of whatever dimensions the request names. Asked for by date and item category over
TPC-DS data, that running total ran across categories, and 10,047 of 10,049 rows differed from a
per-category running total; ties on date also leave the order, and so the value, arbitrary. Any
metric containing a window function (`OVER`) is refused when queried or referenced in a `HAVING`
filter, naming the metric and the function. The model still loads. Upstream's own
`examples/tpcds_semantic_model.yaml` has three such metrics.

**Fan-out joins.** If reaching a dataset repeats rows of the grain — a many-to-many relationship,
or traversing a many-to-one edge backwards — every aggregate in the query would be inflated. Such
a join is refused whether it was pulled in by a metric, a dimension, or a filter. Relationship
cardinality is verified against each dataset's declared `primary_key` / `unique_keys`: because
`cardinality` in Ossie `0.3.0.dev0` is informational, a relationship without a backing declared key
on the unique side (or whose declared keys disagree with its declared `cardinality`) is treated as
`many_to_many` and refused when traversed rather than risking an inflated total.

## Joins

**Ambiguous paths.** When two distinct routes connect the grain to a required dataset, they can
produce different numbers, so the request is refused with the endpoints named rather than resolved
to whichever route was found first.

**Self-relationships are ignored during join planning.** Because each dataset is aliased once per
query, a relationship whose `from` and `to` name the same dataset cannot be traversed as a join and
is skipped when searching for join paths.

**Join type is not declared.** Ossie describes a relationship's endpoints and columns but not
whether it is inner or outer. All joins are emitted as `INNER`, which means a fact row whose
foreign key is `NULL` is dropped once the corresponding dimension is joined. A metric can
therefore return a smaller total once a dimension or filter is added. There is currently no
override.

## Filters

Filter predicates arrive per request rather than from the model, so their contents are
allowlisted. Operators are always permitted, including arithmetic, `||` and `LIKE`. Named function
calls (including schema-qualified aggregates such as `main.sum(...)`) are refused unless the model
was loaded with `allow_filter_functions => true` — note that `SIMILAR TO` desugars to a
`regexp_full_match` call and so falls under that flag, while `LIKE` does not. Subqueries are
refused unconditionally and no option enables them, since they could read tables the model never
declared.

Aggregate (`HAVING`) filters are subject to the same grain rules as `SELECT` metrics: a raw
aggregate over another dataset that disagrees with the query's grain is refused rather than
silently inflated, and wrapping a named metric inside another aggregate (such as
`SUM(orders.net_rev) > 0`) is refused because metrics already carry their own aggregation.

## Model conformance

**Ossie `0.3.0.dev0` only.** Legacy document shapes and keys removed in `0.3.0.dev0` are refused at load
with actionable migration messages: the pre-0.2 `semantic_model` array wrapper, `version: "0.2.0.dev0"`
(replaced by `"0.3.0.dev0"` with no 0.2.0 release), `expression.dialects` (replaced by top-level
`expression.sql` and `expression.nonportable_dialects`), and `custom_extensions` (renamed to
`nonportable_extensions` with an object `data` payload).

**Executable expression selection.** An expression runs in priority order:
1. Top-level `expression.sql` (`OSSIE_SQL_2026`, the only portable form in `0.3.0.dev0`), lowered to DuckDB
   at load.
2. `DUCKDB` in `expression.nonportable_dialects`, executed natively as DuckDB SQL.
3. `ANSI_SQL` in `expression.nonportable_dialects`, executed natively as DuckDB SQL.

Per `apache/ossie#868`, an `OSSIE_SQL_2026` entry inside `nonportable_dialects` is opaque and is not
executed; move portable SQL to top-level `expression.sql`. A field or metric carrying only opaque vendor
dialects (such as `SNOWFLAKE`, `DATABRICKS`, or `MDX`) fails at load rather than being guessed at.

**OSSIE_SQL_2026 constructs refused at load.** The expression language
(`core-spec/expression_language.md`) is lowered to DuckDB at load. Constructs with no defined portable
result, reserved constructs, or unsupported measure-relation features are refused at load, naming the field
or metric:

- `REGEXP_LIKE`: Snowflake requires the pattern to match the whole string, Databricks and BigQuery any part
  of it, and the language does not say. Use `LIKE`, or supply a `DUCKDB` / `ANSI_SQL` entry in
  `nonportable_dialects` (for example `regexp_full_match`).
- `TO_DATE` or `TO_TIMESTAMP` with a format argument: format models differ between engines, and the form is
  `EXPERIMENTAL` in the language. The one-argument ISO-8601 form is supported.
- A date part outside `year`, `quarter`, `month`, `week`, `day`, `hour`, `minute` and `second`, or a
  function called with a different number of arguments than the language defines.
- `METRIC(...)` is reserved for Layer 2 metric definitions (`apache/ossie#774`) and is refused in all
  `OSSIE_SQL_2026` expressions (including window calls) and filters.
- `AGG(source.measure)` in a dataset-scoped metric requires a Layer 2 measure-relation `source`
  (`apache/ossie#726`, Rule 9). DuckDB tables and views do not expose measure columns, so `AGG(source.*)`
  is refused at load rather than rewritten to an ordinary aggregate. `AGG(dataset.metric)` in model-scoped
  metrics is supported (without `FILTER (WHERE ...)`, `OVER (...)`, or nesting `AGG(...)` inside another
  aggregate).
- Subqueries inside `OSSIE_SQL_2026` model expressions are not part of the expression language and are
  refused at load.
- Wildcard `*` (`StarExpression`) is refused inside field expressions (`datasets[].fields[].expression`).

**OSSIE_SQL_2026 choices where DuckDB differs.** DuckDB's `concat`, `greatest` and `least` skip NULL
arguments; here they return NULL when any argument is NULL, matching `||` and standard SQL (and
single-argument `CONCAT(x)` casts to `VARCHAR`). DuckDB's `dayofweek` returns `0` for Sunday through
`6` for Saturday; `EXTRACT(DAYOFWEEK FROM ...)` and `DATE_PART('dayofweek', ...)` are lowered to
`isodow` (ISO 8601: `1` = Monday … `7` = Sunday, `apache/ossie#848`). DuckDB's raw
`datediff('week', Sun, Mon)` returns `0`; `DATEDIFF(week, ...)` is lowered through
`DATE_TRUNC('week', ...)` on both sides so week boundaries align on Monday (`apache/ossie#816`).
Window `ORDER BY` clauses without explicit `NULLS FIRST`/`NULLS LAST` are normalized to `ASC NULLS LAST`
/ `DESC NULLS FIRST` (`apache/ossie#587`), immune to DuckDB's `default_order` and `default_null_order`
settings. `APPROX_PERCENTILE(expr, p)` is lowered to `approx_quantile(expr, p)`, `TRUNCATE(x [, d])` to
`trunc(x [, d])`, `REGEXP_COUNT(str, pattern)` to `len(regexp_extract_all(str, pattern))`, and
`CURRENT_TIMESTAMP()` / `CURRENT_TIME()` to `get_current_timestamp()` / `get_current_time()`.
`ROUND(x, d)` (half away from zero), `/` (true division — note DuckDB promotes `INT / INT` to `DOUBLE`),
and `DATEDIFF` on the other 7 date parts already match `OSSIE_SQL_2026` natively in DuckDB. `DATE_TRUNC`
and `DATEADD` on a `DATE` return a `TIMESTAMP` at midnight in DuckDB rather than a `DATE`; the value is
the same, the type is not. A function outside the language that DuckDB does not know is not refused at load:
it reaches DuckDB's binder at query time, as it would in an `ANSI_SQL` expression.

Request filters are read in the same language, whatever dialect the model's own expressions use: a filter
is lowered exactly as an `OSSIE_SQL_2026` expression is, after `allow_filter_functions` has judged the
filter as written. So `NVL`, `DATEADD(day, 30, d)`, and ISO `EXTRACT(DAYOFWEEK FROM d) = 7` work in a
filter, and `CONCAT(a, b) IS NULL` is true when either is NULL, as it would be in a field.

**Quoted identifiers compare case-insensitively.** The language makes a quoted identifier exact: `"id"`
should not match a column created as `id` (normalised to `ID`). DuckDB matches quoted names
case-insensitively, and so does this extension. Only a model that relies on two names differing solely in
case, one of them quoted, can tell the difference.

**Table sources only.** `source` may name a query rather than a table under the spec. Such a source can
neither be prefix-rebound nor bound as a table reference, so it is refused at load.

**Strict name resolution (`apache/ossie#486`).** Under `0.3.0.dev0`:
- Field expressions reference columns of the dataset's `source`, never other fields.
- `primary_key`, `unique_keys`, relationship `from_columns`/`to_columns`, and model-scoped metrics must
  reference declared dataset fields (and model-scoped metrics must qualify every field as `dataset.field`).
  Undeclared names are caught at load rather than query time.
- Dataset-scoped metrics (`datasets[].metrics`) reference their own dataset's declared fields unqualified,
  or physical source columns as `source.<column>` (unless shadowed by a field literally named `source`).
- Fields and dataset-scoped metrics within the same dataset share one case-insensitive namespace.

## Known DuckDB defects

**Intervals of 30 days and one month are treated as the same expression.** DuckDB's optimizer
folds `INTERVAL 30 DAY` and `INTERVAL 1 MONTH` to constants, compares them with a month normalised
to 30 days, and merges the two expressions as duplicates, so a query that asks for both gets
whichever comes first, twice. Adding a month to 2024-01-31 should give 2024-02-29, and does when
asked alone. This is DuckDB 1.5.5, 1.5.6 and 2.0.0 with no extension loaded, and it affects `ANSI_SQL`
models (`d + INTERVAL 30 DAY` beside `d + INTERVAL 1 MONTH`) as much as `OSSIE_SQL_2026` ones
(`DATEADD(day, 30, d)` beside `DATEADD(month, 1, d)`). Disabling the `common_subexpressions`
optimizer gives the right answer. `test/sql/ossie_sql_2026.test` pins the current behaviour, so an
upgrade that fixes it fails there and this entry can go. Minimal repro:

```sql
CREATE TABLE t AS SELECT DATE '2024-01-31' AS d;
SELECT d + INTERVAL 30 DAY, d + INTERVAL 1 MONTH FROM t;   -- 2024-03-01 | 2024-03-01
```
