# duckdb_ossie

[![Main Extension Distribution Pipeline](https://github.com/iqea-ai/duckdb-ossie/actions/workflows/MainDistributionPipeline.yml/badge.svg?branch=main)](https://github.com/iqea-ai/duckdb-ossie/actions/workflows/MainDistributionPipeline.yml)
[![Community Extension](https://img.shields.io/badge/community--extensions-ossie-blue)](https://github.com/duckdb/community-extensions/blob/main/extensions/ossie/description.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

The [Apache Ossie](https://github.com/apache/ossie) (incubating) extension for DuckDB. It reads
Ossie semantic model files — YAML or JSON — and answers semantic queries against the tables in
DuckDB, from a single binary, with no infrastructure. This extension also exposes the
semantic layer via MCP.

**This extension works with DuckDB v2.0.0.** On DuckDB v1.5.6, `INSTALL ossie FROM community` gives the 0.2.0 build.

Ossie is a vendor-neutral file format for semantic models: `datasets` bound to physical tables,
`fields`, declared `relationships`, and `metrics` written as aggregate expressions. It describes
data in place and never transforms it. What the format deliberately leaves open is the *query*
those definitions go into — the joins, the `GROUP BY`, and the grain — because those depend on the
question being asked, and the file does not know the question.

**The converters in apache/ossie translate** definitions into some vendor's semantic layer so that
vendor's engine can run them. This one executes the query itself: it plans the joins, derives the
grain, and emits SQL that DuckDB runs.

### Conformance

Claims about a file format should be checkable, so:

- Models are validated against the format's own [`core-spec/ossie-schema.json`](https://github.com/apache/ossie/blob/main/core-spec/ossie-schema.json)
- The suite includes seven models vendored verbatim from `apache/ossie` and `apache/ossie-converters`:
  the spec's own TPC-DS and `renamed_fields` examples plus five converter models — Databricks, GoodData,
  NVIDIA, Omni, and OrionBelt. Three load and answer queries; the four refusals catch genuine `0.3.0.dev0`
  issues (Databricks carries only `DATABRICKS` expressions, and OrionBelt, GoodData, and NVIDIA reference
  undeclared fields in violation of `apache/ossie#486`)
- Generated SQL is diffed against hand-written equivalents with symmetric `EXCEPT` over `dsdgen(sf = 0.01)`
  and dedicated test tables, so correctness is measured against the numbers rather than against our own
  output. This covers `total_sales`, `books_sales`, dataset-scoped `store_sales.total_quantity`, renamed
  join keys (`renamed_fields.yaml`), `source.column` and `AGG(dataset.metric)`, `OneToMany`/`OneToOne`
  joins, and the `OSSIE_SQL_2026` aggregate vocabulary

Models use **Ossie 0.3.0.dev0**, one model per file, with portable `OSSIE_SQL_2026` expressions in
top-level `expression.sql` (or `DUCKDB` / `ANSI_SQL` fallbacks in `expression.nonportable_dialects`).
What is not yet supported is listed in [docs/limitations.md](docs/limitations.md): table-backed sources
only (no query sources or Layer 2 measure relations), and metrics that span more than one grain or use a
window function are refused rather than answered wrongly.

```sql
CALL ossie_load('model.json', rebind => MAP{'tpcds.public': 'tpcds.main'});

SELECT * FROM ossie_metrics();                       -- discover the vocabulary
SELECT * FROM ossie_query(['total_sales'],           -- ask a question
                          ['item.i_brand'],
                          ['date_dim.d_year = 2001']);
```

```
┌───────────────────┬───────────────┐
│   item.i_brand    │  total_sales  │
├───────────────────┼───────────────┤
│ amalgimporto #2   │     709288.31 │
│ edu packamalg #2  │     565064.01 │
└───────────────────┴───────────────┘
```

## Why refusals matter

The primary consumer here is an AI agent, which cannot check the number it gets back. A plausible
wrong answer is therefore worse than an error, and the extension is built to refuse rather than
guess. Ask for `store_productivity` — which sums a fact column and a dimension column — and you get:

```
ossie: these metrics aggregate at 2 different grains (store, store_sales).
Computing them together needs one aggregate per grain, which is not supported yet
```

rather than a number roughly a thousand times too large. [docs/limitations.md](docs/limitations.md)
records every such refusal and why it exists.

## Functions

| Function | Purpose |
|---|---|
| `ossie_load(path, ...)` | Parse and validate a model. Named args: `rebind`, `validate_sources`, `allow_filter_functions` |
| `ossie_datasets()` | Datasets, their sources, keys, and whether each source resolves |
| `ossie_fields()` | Fields with datatype, `is_time`, `is_computed`, expression, synonyms, `display_name`, and `extended_metadata` |
| `ossie_metrics()` | Model- and dataset-scoped metrics with datatype, expression, synonyms, `dataset`, `display_name`, and `extended_metadata` |
| `ossie_relationships()` | Relationships with key-verified cardinality (`many_to_one`, `one_to_many`, `one_to_one`, `many_to_many`) |
| `ossie_query(metrics, dimensions, filters)` | Compile the request and execute it |
| `ossie_compile(metrics, dimensions, filters)` | Return the SQL without running it |

`rebind` remaps warehouse-qualified prefixes onto the local catalog: a model saying
`tpcds.public.store_sales` needs `rebind => MAP{'tpcds.public': 'tpcds.main'}` to find local tables.

`ossie_compile` is a first-class output, not a debug aid — it is the useful surface wherever DuckDB
is not the executor. It runs the identical compiler `ossie_query` does, so the SQL you inspect is
the SQL that would run.

## Serving a model to an AI agent

[examples/server.sql](examples/server.sql) publishes the model over MCP:

```sh
duckdb -init examples/server.sql
```

Point Claude Desktop at it:

```json
{"mcpServers": {"ossie": {"command": "duckdb",
                          "args": ["-init", "/abs/path/to/server.sql"]}}}
```

The agent gets a `semantic_query` tool plus `metrics` and `dimensions` resources to discover names
from. Within that tool it can reach nothing but the model's own vocabulary: filters are allowlisted,
subqueries are refused outright, and no argument lets a caller widen that.

That holds for the connection as a whole, not just the tool, because `server.sql` disables every
built-in `duckdb_mcp` tool when it starts the server — `query`, `export`, `list_tables`, `describe`
and `database_info`. `tools/list` returns only `semantic_query`, and calling any of the others is
refused with *Tool not found*. `scripts/mcp_check.py` asserts this on every push.

> **Writing your own server?** Disabling `query` is not sufficient on its own — `export` also takes
> an arbitrary SQL argument and reaches the same data. Disable all five, or point the server only at
> a database you are willing to expose in full.

## Building & Contributing

No vcpkg and no build-time dependency fetching. JSON parsing uses the yyjson DuckDB already vendors;
YAML support is a single vendored header ([third_party/fkyaml](third_party/fkyaml), MIT).

```sh
git submodule update --init --recursive
make
```

Submodules are pinned by recorded commit (DuckDB `v2.0.0`). DuckDB's parser and planner internals
are not a stable API, so the pin is deliberate and upgrades are expected to need work. The first
build compiles DuckDB from source and takes a while; later builds are incremental.

```sh
make test
```

For the architecture and how to work on the compiler, see
[docs/architecture.md](docs/architecture.md).

Issues and pull requests are welcome — most of all for semantic models this extension misinterpets,
since models written by other implementers are the only ones that can catch a disagreement about
the format. Refer to [CONTRIBUTING.md](CONTRIBUTING.md).

If the extension is useful to you, a ⭐ on [the repository](https://github.com/iqea-ai/duckdb-ossie)
helps others find it.

## License

MIT. See [LICENSE](LICENSE), and [NOTICE](NOTICE) for third-party content redistributed with this
repository — the fkYAML submodule (MIT) and the Apache-2.0 licensed Ossie models used as conformance
test data.

This project is an independent implementation that reads the Apache Ossie file format. It is not
affiliated with, endorsed by, or an official product of the Apache Software Foundation. "Apache
Ossie" and "Apache" are trademarks of the Apache Software Foundation.
