#include "duckdb/common/exception.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "ossie/catalog.hpp"
#include "ossie/describe_functions.hpp"
#include "ossie/functions.hpp"
#include "ossie/state.hpp"

namespace duckdb {
namespace ossie {

namespace {

//! Holds the model for the duration of the scan so a concurrent ossie_load cannot pull it away.
struct DescribeGlobalState : public GlobalTableFunctionState {
	shared_ptr<Model> model;
	idx_t offset = 0;
	//! Used by ossie_fields and ossie_metrics to walk entries nested inside datasets.
	idx_t dataset_offset = 0;
	//! Used by ossie_metrics to switch from model-scoped metrics to dataset-scoped metrics.
	bool scanning_dataset_metrics = false;
};

unique_ptr<GlobalTableFunctionState> DescribeInit(ClientContext &context, TableFunctionInitInput &input) {
	auto result = make_uniq<DescribeGlobalState>();
	result->model = OssieState::Get(context).GetModel();
	if (!result->model) {
		throw InvalidInputException("no Ossie model is loaded -- call ossie_load('model.json') first");
	}
	return std::move(result);
}

Value StringList(const vector<string> &values) {
	vector<Value> children;
	for (auto &value : values) {
		children.emplace_back(value);
	}
	return Value::LIST(LogicalType::VARCHAR, std::move(children));
}

unique_ptr<FunctionData> RelationshipsBind(ClientContext &context, TableFunctionBindInput &input,
                                           vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"name", "from_dataset", "to_dataset", "from_columns", "to_columns", "cardinality"};
	return_types = {LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::LIST(LogicalType::VARCHAR),
	                LogicalType::LIST(LogicalType::VARCHAR),
	                LogicalType::VARCHAR};
	return nullptr;
}

void RelationshipsFunction(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &state = data_p.global_state->Cast<DescribeGlobalState>();
	auto &relationships = state.model->relationships;

	idx_t count = 0;
	while (state.offset < relationships.size() && count < STANDARD_VECTOR_SIZE) {
		auto &relationship = relationships[state.offset++];
		output.data[0].Append(Value(relationship.name));
		output.data[1].Append(Value(relationship.from_dataset));
		output.data[2].Append(Value(relationship.to_dataset));
		output.data[3].Append(StringList(relationship.from_columns));
		output.data[4].Append(StringList(relationship.to_columns));
		output.data[5].Append(Value(CardinalityName(relationship.cardinality)));
		count++;
	}
	output.CheckCardinality(count);
}

unique_ptr<FunctionData> DatasetsBind(ClientContext &context, TableFunctionBindInput &input,
                                      vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"name", "source", "source_bound", "resolved", "primary_key", "unique_keys", "description", "synonyms"};
	return_types = {LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::BOOLEAN,
	                LogicalType::LIST(LogicalType::VARCHAR),
	                LogicalType::LIST(LogicalType::LIST(LogicalType::VARCHAR)),
	                LogicalType::VARCHAR,
	                LogicalType::LIST(LogicalType::VARCHAR)};
	return nullptr;
}

void DatasetsFunction(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &state = data_p.global_state->Cast<DescribeGlobalState>();
	auto &datasets = state.model->datasets;

	idx_t count = 0;
	while (state.offset < datasets.size() && count < STANDARD_VECTOR_SIZE) {
		auto &dataset = datasets[state.offset++];
		vector<Value> unique_keys;
		for (auto &unique_key : dataset.unique_keys) {
			unique_keys.push_back(StringList(unique_key));
		}

		output.data[0].Append(Value(dataset.name));
		output.data[1].Append(Value(dataset.source_raw));
		output.data[2].Append(Value(dataset.source_bound));
		output.data[3].Append(Value::BOOLEAN(SourceResolves(context, dataset.source_bound)));
		output.data[4].Append(StringList(dataset.primary_key));
		output.data[5].Append(Value::LIST(LogicalType::LIST(LogicalType::VARCHAR), std::move(unique_keys)));
		output.data[6].Append(Value(dataset.description));
		output.data[7].Append(StringList(dataset.ai_context.synonyms));
		count++;
	}
	output.CheckCardinality(count);
}

unique_ptr<FunctionData> FieldsBind(ClientContext &context, TableFunctionBindInput &input,
                                    vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"dataset",
	         "name",
	         "datatype",
	         "is_time",
	         "is_computed",
	         "expression",
	         "description",
	         "synonyms",
	         "display_name",
	         "hidden",
	         "group_labels",
	         "default_aggregation",
	         "default_time_granularity"};
	return_types = {LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::BOOLEAN,
	                LogicalType::BOOLEAN,
	                LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::LIST(LogicalType::VARCHAR),
	                LogicalType::VARCHAR,
	                LogicalType::BOOLEAN,
	                LogicalType::LIST(LogicalType::VARCHAR),
	                LogicalType::VARCHAR,
	                LogicalType::VARCHAR};
	return nullptr;
}

// Fields are emitted as one flat stream across datasets, so the offset indexes the pair.
void FieldsFunction(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &state = data_p.global_state->Cast<DescribeGlobalState>();
	auto &datasets = state.model->datasets;

	idx_t count = 0;
	while (state.dataset_offset < datasets.size() && count < STANDARD_VECTOR_SIZE) {
		auto &dataset = datasets[state.dataset_offset];
		if (state.offset >= dataset.fields.size()) {
			state.dataset_offset++;
			state.offset = 0;
			continue;
		}
		auto &field = dataset.fields[state.offset++];

		output.data[0].Append(Value(dataset.name));
		output.data[1].Append(Value(field.name));
		output.data[2].Append(field.datatype.empty() ? Value(LogicalType::VARCHAR) : Value(field.datatype));
		output.data[3].Append(Value::BOOLEAN(field.is_time));
		output.data[4].Append(Value::BOOLEAN(field.is_computed));
		output.data[5].Append(Value(field.expression.sql));
		output.data[6].Append(Value(field.description));
		output.data[7].Append(StringList(field.ai_context.synonyms));
		output.data[8].Append(field.display_name.empty() ? Value(LogicalType::VARCHAR) : Value(field.display_name));
		output.data[9].Append(Value::BOOLEAN(field.hidden));
		output.data[10].Append(StringList(field.group_labels));
		output.data[11].Append(field.default_aggregation.empty() ? Value(LogicalType::VARCHAR)
		                                                         : Value(field.default_aggregation));
		output.data[12].Append(field.default_time_granularity.empty() ? Value(LogicalType::VARCHAR)
		                                                              : Value(field.default_time_granularity));
		count++;
	}
	output.CheckCardinality(count);
}

unique_ptr<FunctionData> MetricsBind(ClientContext &context, TableFunctionBindInput &input,
                                     vector<LogicalType> &return_types, vector<Identifier> &names) {
	names = {"name",    "datatype",     "expression", "description",  "synonyms",
	         "dataset", "display_name", "hidden",     "group_labels", "desired_direction"};
	return_types = {LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::LIST(LogicalType::VARCHAR),
	                LogicalType::VARCHAR,
	                LogicalType::VARCHAR,
	                LogicalType::BOOLEAN,
	                LogicalType::LIST(LogicalType::VARCHAR),
	                LogicalType::VARCHAR};
	return nullptr;
}

void AppendMetricRow(DataChunk &output, const Metric &metric) {
	output.data[0].Append(Value(metric.QualifiedName()));
	output.data[1].Append(metric.datatype.empty() ? Value(LogicalType::VARCHAR) : Value(metric.datatype));
	output.data[2].Append(Value(metric.expression.sql));
	output.data[3].Append(Value(metric.description));
	output.data[4].Append(StringList(metric.ai_context.synonyms));
	output.data[5].Append(metric.dataset.empty() ? Value(LogicalType::VARCHAR) : Value(metric.dataset));
	output.data[6].Append(metric.display_name.empty() ? Value(LogicalType::VARCHAR) : Value(metric.display_name));
	output.data[7].Append(Value::BOOLEAN(metric.hidden));
	output.data[8].Append(StringList(metric.group_labels));
	output.data[9].Append(metric.desired_direction.empty() ? Value(LogicalType::VARCHAR)
	                                                       : Value(metric.desired_direction));
}

void MetricsFunction(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &state = data_p.global_state->Cast<DescribeGlobalState>();
	auto &metrics = state.model->metrics;
	auto &datasets = state.model->datasets;

	idx_t count = 0;
	while (!state.scanning_dataset_metrics && count < STANDARD_VECTOR_SIZE) {
		if (state.offset >= metrics.size()) {
			state.scanning_dataset_metrics = true;
			state.offset = 0;
			state.dataset_offset = 0;
			break;
		}
		AppendMetricRow(output, metrics[state.offset++]);
		count++;
	}
	while (state.scanning_dataset_metrics && state.dataset_offset < datasets.size() && count < STANDARD_VECTOR_SIZE) {
		auto &dataset = datasets[state.dataset_offset];
		if (state.offset >= dataset.metrics.size()) {
			state.dataset_offset++;
			state.offset = 0;
			continue;
		}
		AppendMetricRow(output, dataset.metrics[state.offset++]);
		count++;
	}
	output.CheckCardinality(count);
}

} // namespace

//! Registers one description table function with the metadata duckdb_functions() exposes.
void RegisterDescribe(ExtensionLoader &loader, TableFunction function, const string &description,
                      const string &example) {
	CreateTableFunctionInfo info(std::move(function));
	info.descriptions.push_back(Describe({}, description, {example}));
	loader.RegisterFunction(std::move(info));
}

void RegisterDescribeFunctions(ExtensionLoader &loader) {
	RegisterDescribe(loader,
	                 TableFunction("ossie_relationships", {}, RelationshipsFunction, RelationshipsBind, DescribeInit),
	                 "List the loaded model's relationships with their key-verified cardinality (many_to_one, "
	                 "one_to_many, one_to_one, or many_to_many). Cardinality is derived from declared primary_key "
	                 "and unique_keys when omitted, and any declared cardinality that disagrees with declared keys "
	                 "falls back to many_to_many so fan-out joins are refused.",
	                 "SELECT name, from_dataset, to_dataset, cardinality FROM ossie_relationships()");
	RegisterDescribe(loader, TableFunction("ossie_datasets", {}, DatasetsFunction, DatasetsBind, DescribeInit),
	                 "List the loaded model's datasets: the source as written in the model, the source after "
	                 "rebinding, whether that table currently resolves, declared keys, and synonyms.",
	                 "SELECT name, source_bound, resolved FROM ossie_datasets()");
	RegisterDescribe(loader, TableFunction("ossie_fields", {}, FieldsFunction, FieldsBind, DescribeInit),
	                 "List every field in the loaded model with its datatype, whether it is a time dimension, "
	                 "whether it is computed rather than a plain column, its expression, and its synonyms. "
	                 "This is the dimension vocabulary an agent picks names from.",
	                 "SELECT dataset, name, datatype, synonyms FROM ossie_fields()");
	RegisterDescribe(loader, TableFunction("ossie_metrics", {}, MetricsFunction, MetricsBind, DescribeInit),
	                 "List the loaded model's metrics with their datatype, aggregate expression, description "
	                 "and synonyms. This is the measure vocabulary an agent picks names from.",
	                 "SELECT name, description, synonyms FROM ossie_metrics()");
}

} // namespace ossie
} // namespace duckdb
