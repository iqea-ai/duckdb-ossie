# Conformance fixtures

Ossie models written by **other implementers**, copied verbatim from
[apache/ossie](https://github.com/apache/ossie). They are Apache-2.0 licensed; see that repository
for terms and authorship.

They are here because every other fixture in `test/fixtures/` was written in this repository, by the
same person who wrote the compiler. Those fixtures answer "does the compiler agree with itself?"
They cannot answer "does it agree with the Ossie format?", because the fixtures and the compiler
share the same assumptions. These files are the only ones that can.

They are **copied in, not fetched at test time**: CI must not depend on the network, and upstream
moves.

All eight files are taken verbatim from upstream — `ossie-schema.json`, `examples/tpcds_semantic_model.yaml`,
and `examples/renamed_fields.yaml` from `apache/ossie` commit `c00b42c2c3078631510bf31d03f07f609909fe62`,
and the five converter models from `apache/ossie-converters` commit
`b5b08ac163f076b27be054fe65f48406c7927c09` (after converters split out of `apache/ossie`). Each sits under
a directory named for the converter that wrote it, keeping upstream's own filenames so provenance stays
visible.

| file | source upstream | loads today |
|---|---|---|
| `orionbelt/tpcds_ossie.yaml` | `apache/ossie-converters`: `orionbelt/tests/fixtures/` | no — `primary_key` names undeclared `ss_ticket_number` (`#486`) |
| `omni/fixtureA_ossie.yaml` | `apache/ossie-converters`: `omni/tests/fixtures/` | yes |
| `gooddata/ossie_tpcds.yaml` | `apache/ossie-converters`: `gooddata/tests/fixtures/` | no — relationship names undeclared `ss_sold_date_sk` (`#486`) |
| `nvidia/sales.ossie.yaml` | `apache/ossie-converters`: `nvidia/tests/fixtures/` | no — metric references undeclared `orders.subtotal` (`#486`) |
| `databricks/databricks_first.ossie.yaml` | `apache/ossie-converters`: `databricks/tests/fixtures/` | no — carries only `DATABRICKS` expressions on key fields |
| `examples/tpcds_semantic_model.yaml` | `apache/ossie`: `examples/` | yes (its three window-function metrics are refused when queried) |
| `examples/renamed_fields.yaml` | `apache/ossie`: `examples/` | yes |

`ossie-schema.json` is the official schema from `core-spec/`, kept so the models here (and our own)
can be validated against the format's own definition rather than against our reading of it.

All eight target Ossie `0.3.0.dev0`. When upstream changes them again, re-vendor them from pinned commits
and update those commits here and in `NOTICE`.

Three of seven models load. All four refusals catch real `0.3.0.dev0` issues: Databricks carries only
`DATABRICKS` expressions, OrionBelt keys `store_sales` on an undeclared `ss_ticket_number`, GoodData's
`store_sales_to_date_dim` relationship names undeclared `ss_sold_date_sk`, and NVIDIA's
`revenue_per_customer` metric references undeclared `orders.subtotal` (`apache/ossie#486`). Keep this
table and `test/sql/ossie_conformance.test` in step when upstream updates them.
