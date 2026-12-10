# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog 1.1.0](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

The version recorded here is the **extension version** (what the
[community-extensions descriptor](https://github.com/duckdb/community-extensions/blob/main/extensions/ossie/description.yml)
pins). The DuckDB version each release targets is noted separately.

## [Unreleased]

### Added
- **Dataset-scoped metrics (`datasets[].metrics`), `source.<column>`, and `AGG(dataset.metric)`**
  (`apache/ossie#591`, `#633`, `#703`, `#726`, `#774`; fixes `#18`): dataset-scoped metrics resolve
  unqualified own fields and `source.<column>` (with `source` field shadowing), carry an implicit dataset
  grain so `COUNT(*)` works standalone, appear as `dataset.metric` in `ossie_metrics()`, and work in
  `ossie_query`, `ossie_compile`, and `HAVING` filters. `AGG(source.measure)` is rejected on non-measure
  DuckDB table/view sources per Rule 9, and reserved `METRIC()` calls are rejected in `OSSIE_SQL_2026`.
- **`DUCKDB` non-portable dialect fallback**, **`display_name` & `extended_metadata`** (`apache/ossie#287`),
  plain-string `ai_context`, and `dimension.is_time` defaulting from temporal `DataType` values.
  `ossie_fields()` and `ossie_metrics()` expose the new metadata columns, and `examples/server.sql`
  filters `WHERE NOT hidden` for MCP discovery.
- **`OSSIE_SQL_2026` 0.3.0.dev0 semantics** (`apache/ossie#587`, `#687`, `#816`, `#848`): ISO 8601
  `DAYOFWEEK` lowered to `isodow`, `DATEDIFF(week, ...)` aligned on Monday boundaries, explicit window
  `ORDER BY` `NULLS LAST`/`NULLS FIRST`, `APPROX_PERCENTILE` lowered to `approx_quantile`, `TRUNCATE`,
  `REGEXP_COUNT`, `CURRENT_TIMESTAMP()`, `CURRENT_TIME()`, single-argument `CONCAT` → `VARCHAR`,
  load-time refusal of subqueries in `OSSIE_SQL_2026`, and full recognition of statistical/percentile/
  approximate aggregates.

### Fixed
- **Join-path ambiguity and grain/filter hardening**: exact bridge-check ambiguity detection in join
  planning (catches intermediate diamonds without falsely rejecting unused cycles), cross-grain raw
  aggregates and window metrics refused in `HAVING` filters, schema-qualified aggregates checked under
  `allow_filter_functions => false`, safe `NULL` handling in `ossie_load` / `ossie_query` /
  `ossie_compile`, bare integer constant dimensions protected from DuckDB `GROUP BY` ordinal
  interpretation, and proper identifier quoting for SQL-keyword or space-containing names.

### Changed
- **Breaking: Apache Ossie `0.3.0.dev0` cutover** (`apache/ossie@c00b42c`, `apache/ossie-converters@b5b08ac`;
  `#20`, supersedes `#19`):
  - Requires `version: "0.3.0.dev0"`, top-level `expression.sql` / `expression.nonportable_dialects`
    (treating `OSSIE_SQL_2026` inside `nonportable_dialects` as opaque per `#868`), and
    `nonportable_extensions` with object `data` (`#522`), refusing legacy `0.2.0.dev0`, `dialects`, and
    `custom_extensions` with migration errors.
  - Enforces strict Name Resolution (`apache/ossie#486`): field expressions read source columns directly
    (removing intra-dataset field-to-field expansion), keys/relationships/model-scoped metrics must name
    declared dataset fields, and join `ON` clauses inline field expressions.
  - Enforces non-empty, case-insensitively unique key fields (`apache/ossie#705`) and uses declared
    relationship `cardinality` (`ManyToOne`, `OneToMany`, `OneToOne`; `apache/ossie#794`), verified against each
    dataset's declared `primary_key` and `unique_keys` (falling back to `many_to_many` when keys are absent or
    disagree with the declaration).
- CI's `mcp-round-trip` job runs again and `CI gate` requires it. The community registry now serves
  duckdb_mcp for DuckDB v2.0.0 (teaguesterling/duckdb_mcp#103, closed 2026-10-28).

## [0.3.0] - 2026-10-21

Targets DuckDB **v2.0.0**. DuckDB v1.5.6 keeps the 0.2.0 build.

### Changed
- Built against DuckDB v2.0.0 and extension-ci-tools `v2.0-cyanoptera`. Every file that touches a
  parse tree or registers a function changed for DuckDB 2.0's API.
- `ossie_load`'s keyword parameters (`rebind`, `validate_sources`, `allow_filter_functions`) now
  declare their defaults. DuckDB 2.0 makes a keyword parameter without a default required.
- `ossie_compile` is marked fallible, so its refusals still reach the caller as messages. DuckDB 2.0
  turns a throw from an unmarked scalar function into an INTERNAL error.
- Golden SQL gained parentheses around joins, from DuckDB 2.0's printer.

### Fixed
- `duckdb_functions()` lists every ossie parameter by name again. DuckDB 2.0 reads names from the
  signature, so without this change each function showed `col0`, `col1`, ... to an agent.
  `ossie_load` now lists all four parameters, where 1.5 showed only `path`.

### Known issues
- The MCP surface (`examples/server.sql`) needs `duckdb_mcp`, which has no DuckDB 2.0 build in the
  community registry yet. CI's `mcp-round-trip` job is off until it does.
- The DuckDB interval defect listed under 0.2.0 is still present in v2.0.0.

## [0.2.0] - 2026-10-10

Targets DuckDB **v1.5.6**. Version 0.2.0: catches up with two changes to the Ossie spec, one of them
breaking, that 0.1.1 predates.

### Changed
- **Breaking: models use the flat document shape of Ossie 0.2.0.dev0.** Each document now holds one
  model at its root (apache/ossie cc919e9). The `semantic_model` array is no longer read: a document
  that still has it is refused at load with the migration spelled out. 0.1.1 could read none of the
  models upstream now publishes, including its own TPC-DS example
- Built against DuckDB v1.5.6 and extension-ci-tools v1.5.6. No source change was needed: every
  changed header this extension includes came from DuckDB's additive "2.0 API spellings" backport,
  and the test suite passes unchanged (210 assertions in 12 test cases)
- CI installs the stock DuckDB CLI pinned to the version the extension is built against, rather
  than whatever `install.duckdb.org` calls latest. On DuckDB's release day the `artifact-load` and
  `mcp-round-trip` jobs had gone red with no change here: a v1.5.5-built artifact cannot load in a
  v1.5.6 CLI, and the registry had nothing to serve for v1.5.6 yet
- CI's MCP round trip runs the extension that CI run built, not the copy in the community registry,
  which only ever serves code that has already merged. Installing from the registry is checked by a
  separate daily workflow that cannot block a merge

### Added
- **`OSSIE_SQL_2026`, the spec's own expression language** (apache/ossie be2c73f), executed alongside
  `ANSI_SQL`; an expression carrying both runs the `OSSIE_SQL_2026` variant. Functions DuckDB spells
  differently or lacks (`NVL`, `IFF`, `NVL2`, `ZEROIFNULL`, `NULLIFZERO`, `CHARINDEX`, `STARTSWITH`,
  `ENDSWITH`, `TO_DATE`, `TO_TIMESTAMP`, `TIMESTAMP_NTZ`, and `DATEADD`/`DATEDIFF`/`DATE_TRUNC` with a
  bare date part) are lowered to equivalent DuckDB trees at load. `CONCAT`, `GREATEST` and `LEAST`
  return NULL when any argument is NULL, as the language's `||` does, unlike DuckDB's own. Constructs
  whose result the language leaves undefined, such as `REGEXP_LIKE`, are refused at load, by name
- Request filters are read in the same language: `NVL`, `DATEADD(day, 30, d)` and the rest work in a
  filter, and `CONCAT`, `GREATEST` and `LEAST` there return NULL when any argument is NULL, as in a field.
  Filters are still checked against `allow_filter_functions` as written, before any rewriting
- Upstream's `examples/tpcds_semantic_model.yaml` joins the vendored conformance models, which are
  re-vendored from one upstream commit (8dd6732) under a directory per converter

### Fixed
- **Window-function metrics are refused instead of computed.** Their rows depend on the dimensions
  requested, which the metric cannot express: grouped by date and item category, upstream's
  `cumulative_sales` ran across categories, and 10,047 of 10,049 rows differed from a per-category
  running total. 0.1.1 passed such metrics through; they now fail when queried, naming the metric

### Known issues
- A DuckDB optimizer defect, present in 1.5.5 and 1.5.6 without this extension, treats
  `INTERVAL 30 DAY` and `INTERVAL 1 MONTH` as the same expression, so a query asking for both gets
  one answer twice. See docs/limitations.md

## [0.1.1] - 2026-09-07

Targets DuckDB **v1.5.5**.

Both fixes came from writing an MCP client and driving the published server the way Claude Desktop
does. Neither the test suite nor the end-to-end functionality check covered that path.

### Fixed
- `examples/server.sql` never loaded the extension it demonstrates. It loaded `duckdb_mcp` but not
  `ossie`, and called `dsdgen` without loading `tpcds`, so it only worked from a build tree where
  both are statically linked. Anyone following the README after installing from the registry hit
  `Catalog Error: Table Function with name ossie_load does not exist!` on the first statement that
  mattered. All three extensions are now installed and loaded explicitly

### Changed
- Closed a hole behind a security claim. The documentation stated that an agent connected to the MCP
  server "can reach nothing but the model's own vocabulary", which was false: `duckdb_mcp` also
  publishes generic `query`, `export`, `list_tables`, `describe` and `database_info` tools, and
  reading a table the semantic model never declares confirmed an agent could reach it.
  `examples/server.sql` now disables all five when starting the server, so `tools/list` returns only
  `semantic_query` and calling anything else is refused. Disabling `query` alone would not have been
  enough — `export` takes an arbitrary SQL argument and reaches the same data. The claim is now true
  and, more importantly, asserted by CI rather than written down. Reported upstream as
  teaguesterling/duckdb_mcp#75; the flags existed but were absent from that project's tool table
- Dropped `-unsigned` from the documented MCP invocation and the Claude Desktop config snippet. It
  was left over from before `ossie` was in the registry, when the example could only run against a
  locally built artifact. Community extensions are signed, so the flag did nothing but disable
  signature verification for the whole session — including every session started by that pasted
  config. `scripts/full_functionality_check.sh` keeps it, because it loads the local build
  deliberately

### Added
- `scripts/mcp_check.py`, an end-to-end MCP check that speaks JSON-RPC over stdio to the published
  server and asserts the full round trip: handshake, tool discovery, vocabulary discovery, real rows
  from `semantic_query`, and a multi-grain refusal arriving as a readable error
- A `MCP round trip` CI job that runs it on every push. It deliberately uses a stock DuckDB CLI
  rather than the build tree, because static linking in the build tree is what hid the bug above:
  CI was green on a `server.sql` that failed for everyone installing from the registry
- A `CI gate` job aggregating the build matrix, the MCP round trip and the quality checks into one
  stable check name, so branch protection can require it without depending on matrix job names

## [0.1.0] - 2026-08-27

Targets DuckDB **v1.5.5**.

First release. Ossie is a vendor-neutral file format for semantic models, and every shipped
implementation of it is a *converter* — it translates definitions into some vendor's semantic layer
so that vendor's engine can run them. This extension is an engine: it compiles a semantic request
against the model and runs the SQL on DuckDB.

### Added
- `ossie_load(path, ...)` parses and validates an Ossie model, in either YAML or JSON, holding it in the database's
  `ObjectCache` rather than per connection so a model loaded by an init script is visible to an MCP
  server answering on its own connection. Named arguments: `rebind` remaps warehouse-qualified
  source prefixes onto the local catalog, `validate_sources` requires every dataset's table to
  exist (reporting all failures at once), and `allow_filter_functions` sets the filter policy at
  load so a caller supplying filters cannot widen its own policy
- `ossie_query(metrics, dimensions, filters)` compiles the request and executes it. The statement is
  returned from `bind_replace` as a `SubqueryRef`, which runs before binding — so DuckDB plans and
  optimizes the generated query as though it had been typed by hand, and join reordering, filter
  pushdown, and projection pruning are inherited rather than reimplemented
- `ossie_compile(metrics, dimensions, filters)` returns the same SQL as text without running it,
  for use where DuckDB is not the executor. It runs the identical compiler, so the SQL you inspect
  is the SQL that would run
- `ossie_datasets()`, `ossie_fields()`, `ossie_metrics()`, and `ossie_relationships()` expose the
  model's vocabulary, including `ai_context` synonyms so an agent can discover names, and each
  relationship's cardinality derived from the endpoints' declared keys
- Grain analysis: each aggregate's grain is the dataset that functionally determines the others it
  references, and that dataset becomes the root of the join tree. Every aggregate in a query must
  agree on one grain
- Join planning by breadth-first search over the relationship graph, with two refusals: reaching a
  required dataset by a second, non-tree edge (two routes that could produce different numbers),
  and any edge that repeats rows of the grain and would inflate every aggregate
- Filter predicates are compiled into `WHERE` or `HAVING` depending on whether they contain an
  aggregate, and are allowlisted by node type — operators always, named function calls only under
  `allow_filter_functions`, subqueries never
- Expressions are parsed into `ParsedExpression` trees at load and rewritten as trees through to
  emission; no SQL is ever built by string concatenation
- `examples/server.sql` publishes a model to an AI agent over MCP via the `duckdb_mcp` community
  extension, exposing a `semantic_query` tool plus `metrics` and `dimensions` resources
- YAML and JSON are both read natively. The Ossie ecosystem publishes models as YAML — the
  apache/ossie repository holds 51 YAML files to 6 JSON, and every one of those JSON files is a
  schema or a converter's output rather than a model. DuckDB vendors no YAML parser, so fkYAML is
  vendored as a single unmodified header and YAML is converted to JSON before parsing, which leaves
  every validation guard and the compiler unaware of how a model was serialized
- Conformance fixtures: five models taken verbatim from apache/ossie, plus the official
  `core-spec/ossie-schema.json`. Every other fixture here was written alongside the compiler and so
  shares its assumptions; these are the only ones that can detect a divergence between this
  implementation's reading of the format and anyone else's. Four of the five load, and the fifth is
  refused correctly because it carries only `DATABRICKS` expressions
- `scripts/full_functionality_check.sh`, an end-to-end check driven through a stock DuckDB CLI
  against the loadable artifact rather than the build tree

### Known limitations
Every refusal and its reasoning is recorded in [docs/limitations.md](docs/limitations.md). The ones
most likely to affect you:
- **`ANSI_SQL` expressions only.** A field or metric carrying only a `SNOWFLAKE`, `DATABRICKS`, or
  `MDX` expression fails at load rather than being guessed at
- **Metrics spanning more than one grain are refused** rather than answered wrongly. Computing them
  correctly needs one aggregate per grain joined on shared dimensions, which is not implemented
- **All joins are emitted as `INNER`.** Ossie declares a relationship's endpoints but not its join
  type, so a fact row with a `NULL` foreign key is dropped once its dimension is joined, and a
  metric total can shrink when a dimension is added. There is no override yet
- **One semantic model per file.** The format permits an array; metrics are addressed by bare name
  with no way to say which model is meant
- **A column named by a model expression but not declared as a field is passed through** to DuckDB's
  binder rather than refused, because the format does not require the declaration and real models
  rely on that. The cost is that a typo in a model expression surfaces when a query touches it
  instead of at load
- **No row cap.** `ossie_query` takes metrics, dimensions, and filters and nothing else, so a
  high-cardinality dimension returns every row

[Unreleased]: https://github.com/iqea-ai/duckdb-ossie/compare/v0.3.0...HEAD
[0.3.0]: https://github.com/iqea-ai/duckdb-ossie/compare/v0.2.0...v0.3.0
[0.2.0]: https://github.com/iqea-ai/duckdb-ossie/compare/v0.1.1...v0.2.0
[0.1.1]: https://github.com/iqea-ai/duckdb-ossie/compare/v0.1.0...v0.1.1
[0.1.0]: https://github.com/iqea-ai/duckdb-ossie/releases/tag/v0.1.0
