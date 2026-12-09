#include "ossie/graph.hpp"

namespace duckdb {
namespace ossie {

const char *CardinalityName(Cardinality cardinality) {
	switch (cardinality) {
	case Cardinality::MANY_TO_ONE:
		return "many_to_one";
	case Cardinality::ONE_TO_MANY:
		return "one_to_many";
	case Cardinality::ONE_TO_ONE:
		return "one_to_one";
	}
	return "many_to_one";
}

} // namespace ossie
} // namespace duckdb
