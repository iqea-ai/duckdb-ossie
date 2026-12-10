# Architecture

Orientation for working on the extension. For what it refuses and why, see
[limitations.md](limitations.md); for the phase roadmap, see
[../ossie-duckdb-plan.md](../ossie-duckdb-plan.md).

## The shape of the problem

An Ossie file gives you leaf expressions — `SUM(store_sales.ss_ext_sales_price)` — but never the
query they belong to. Search the reference model for `GROUP BY`, `WHERE` or `JOIN` and you find
nothing, because those depend on the question. The same metric definition compiles to different SQL
depending on which dimensions were asked for, so the join set is a function of the request and
cannot be decided at load time.

That split is the whole architecture: **load time** builds a validated model, **request time**
compiles a query against it.

## Layout

```
src/
  model/       parser.cpp     JSON -> Model, expressions parsed to trees here
               dialect.cpp    OSSIE_SQL_2026 AST lowering to DuckDB
               validate.cpp   structural & name-resolution checks over the parsed model
               graph.cpp      relationship cardinality derivation and key verification
               catalog.cpp    source name splitting and catalog lookup
               yaml.cpp       fkYAML -> JSON conversion
  compile/     compile.cpp    resolve -> grain -> plan joins -> rewrite -> emit
  functions/   load.cpp       ossie_load, plus OssieState
               describe.cpp   the four description table functions
               compile.cpp    ossie_compile (scalar)
               query.cpp      ossie_query (bind_replace)
```

## Load time

`ossie_load` parses JSON with the yyjson DuckDB vendors, then:

1. **Parse every expression into a tree.** Field and metric fragments (from top-level `expression.sql`,
   or `DUCKDB` / `ANSI_SQL` in `nonportable_dialects`) go through `Parser::ParseExpressionList` *at load*,
   and `OSSIE_SQL_2026` trees are lowered in `dialect.cpp`, so malformed or unsupported expressions fail here
   rather than at some later query. The tree is retained; the text is kept only for messages and
   introspection.
2. **Validate structurally** — relationship endpoints resolve, keys (`primary_key`, `unique_keys`) are
   non-empty and case-insensitively unique, join columns and keys name declared dataset fields,
   dataset-scoped metrics reference only own declared fields or `source.<column>`, model-scoped metrics
   reference declared `dataset.field` or `AGG(dataset.metric)`, and `AGG(source.measure)` / `METRIC()` are
   refused.
3. **Derive and verify cardinality** for each relationship against each dataset's declared `primary_key`
   and `unique_keys` — inferring cardinality from keys when `cardinality` is omitted, and falling back to
   `many_to_many` when declared keys do not back a declared `ManyToOne`, `OneToMany`, or `OneToOne` edge.

The result lands in `OssieState`, held in the database's `ObjectCache` rather than per connection —
an MCP server answers on its own connection and must see a model loaded by the init script.

## Request time

`Compile()` in `compile/compile.cpp` runs five stages, and `CompileToSQL()` is a wrapper that
renders the result with `ToString()`. Both `ossie_query` and `ossie_compile` go through it, so the
SQL you inspect is the SQL that runs.

**Resolve.** Metric names look up model-scoped (`metric`) or dataset-scoped (`dataset.metric`) entries.
Dimensions and filters are parsed with `Parser::ParseExpressionList` rather than split on `.`, so quoted
identifiers behave and a request never becomes spliced SQL.

**Grain.** Each aggregate's grain is the dataset that functionally determines the others it references —
the one whose rows are counted once while the rest are replicated onto them. Dataset-scoped metrics and
`AGG(dataset.metric)` calls always have `dataset` as their grain (even for `COUNT(*)`). Every aggregate in
a query — including metrics referenced in `HAVING` filters — must agree on one grain, and that grain
becomes the root of the join tree. A model-scoped `COUNT(*)` inherits the grain when exactly one exists.

**Plan joins.** BFS outward from the root over the relationship graph (ignoring self-relationships).
Reaching a required dataset by a second, non-tree edge means two routes exist that could produce different
numbers, so it refuses. Each planned edge is then checked for fan-out against its verified cardinality:
travelling *toward* the one-side matches at most one row, travelling away from it repeats rows of the grain
and would inflate every aggregate.

**Rewrite.** Each `dataset.field` reference (in metrics, dimensions, filters, and join `ON` clauses) is
replaced by the field's own expression, with its inner source columns qualified to the bound alias.
Dataset-scoped metrics expand unqualified own fields and rewrite `source.<column>` directly to
`<alias>.<column>` without field expansion; model-scoped `AGG(dataset.metric)` expands in a single pass so
`source.<column>` is never re-expanded.

**Emit.** A `SelectNode` with nested `JoinRef`s, `GROUP BY` over the dimensions, and predicates
split between `WHERE` and `HAVING` depending on whether they contain an aggregate.

`ossie_query` returns the statement wrapped in a `SubqueryRef` from `bind_replace`, which runs
before binding — so DuckDB plans and optimizes the generated query as though it had been typed by
hand. Join reordering, filter pushdown and projection pruning come free and are not reimplemented.

## Conventions worth knowing

**Never splice SQL.** Everything is a `ParsedExpression` tree from load to emit. Identifier quoting
and operator precedence then come from DuckDB's printer rather than from us.

**Aliases are dataset names.** `FROM tpcds.main.item AS item` keeps emitted SQL readable against
the model. It assumes a dataset appears at most once per query; joining one twice would need
aliases keyed by join path.

**Filters are allowlisted, model expressions are not.** Model expressions come from whoever defined
the semantic layer, who already chose which tables to expose. Filters arrive per request from the
agent, so their node types are checked: operators always, named function calls only under
`allow_filter_functions`, subqueries never. The flag lives on `ossie_load` so a caller supplying
filters cannot widen its own policy.

**Refuse rather than guess.** Where the model underdetermines the query, the correct behaviour is
an error naming the offending object. Error text is part of the interface — an agent reads it and
retries — so refusals are tested on their message, not just on the fact that they threw.

## Tests

| Layer | File | Catches |
|---|---|---|
| Load and validation | `ossie_load`, `ossie_validate` | malformed models, structural errors |
| Description | `ossie_describe`, `ossie_relationships` | vocabulary surface, cardinality |
| Golden SQL | `ossie_compile`, `ossie_grain` | compiler output and refusals |
| Differential | `ossie_differential` | **grain bugs** |

The differential tests run generated SQL and hand-written TPC-DS equivalents over `dsdgen` data and
diff the results with symmetric `EXCEPT`. They are the only layer that catches a wrong *number* —
a golden-file test passes just as happily on SQL that is valid and incorrect. One of them pins the
`INNER` join behaviour: grouping by `store.s_state` drops exactly the sales whose foreign key is
NULL, so a change in join type will fail a test rather than silently move a total.

Formatting matches DuckDB's, enforced in CI:

```sh
python3 -m venv build/fmtvenv
build/fmtvenv/bin/pip install "black>=24" "clang_format==11.0.1" cmake-format
PATH="$PWD/build/fmtvenv/bin:$PATH" make format
```
