#pragma once

#include "ossie/model.hpp"

namespace duckdb {
namespace ossie {

//! Infers and verifies relationship cardinalities against each dataset's declared primary_key / unique_keys.
void ComputeCardinality(Model &model);

} // namespace ossie
} // namespace duckdb
