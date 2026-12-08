#include "src/table_comments.h"

#include <algorithm>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "nlohmann/json.hpp"
#include "src/api_error.h"
#include "src/bigtable_options.h"
#include "src/csv_records.h"
#include "src/duckdb_sql.h"
#include "src/field_schema.h"
#include "src/gcs_uri.h"
#include "src/references.h"
#include "src/row_access_policy.h"
#include "src/table_metadata.h"
#include "src/text_encoding.h"

namespace bigquery_emulator_duckdb {
namespace {

using nlohmann::json;

// The JSON object a comment holds, or null for a comment the emulator did not write.
json ParseComment(const std::optional<std::string>& comment) {
  if (!comment.has_value()) {
    return nullptr;
  }
  json parsed = json::parse(*comment, nullptr, /*allow_exceptions=*/false);
  return parsed.is_object() ? parsed : json(nullptr);
}

// Whether `field` or one of its fields has a type or setting external reads do not support. CSV
// and JSON read DATETIME, BIGNUMERIC, JSON and GEOGRAPHY as ExternalValue takes them, and Parquet
// reads, or rejects as BigQuery does, each as ParquetConversion gives it. CSV also converts
// INTERVAL and RANGE from text through FileReadQuery, as loads do.
bool UnsupportedExternalField(const FieldSchema& field, bool csv) {
  return field.max_length || field.precision || field.scale || field.collation ||
         !field.default_value_expression.empty() ||
         (!csv && (field.type == FieldType::kInterval || field.type == FieldType::kRange)) ||
         std::ranges::any_of(field.fields, [csv](const FieldSchema& child) {
           return UnsupportedExternalField(child, csv);
         });
}

// The cloneDefinition or snapshotDefinition `definition` that the emulator recorded in a table
// comment, which TableMetadataFromJson ignores since clients cannot set them; `time` names its
// time.
std::optional<BaseTableDefinition> ParseBaseTableDefinition(const json& definition,
                                                            const char* time) {
  if (!definition.is_object()) {
    return std::nullopt;
  }
  const json base = definition.value("baseTableReference", json::object());
  return BaseTableDefinition{
      .base_table =
          {
              .project_id = base.value("projectId", ""),
              .dataset_id = base.value("datasetId", ""),
              .table_id = base.value("tableId", ""),
          },
      .time = definition.value(time, ""),
  };
}

}  // namespace

TableMetadata CommentMetadata(const std::optional<std::string>& comment) {
  const json object = ParseComment(comment);
  if (object.is_null()) {
    return {};
  }
  try {
    TableMetadata metadata = TableMetadataFromJson(object);
    const auto generated = object.value("generatedForeignKeyNames", std::vector<std::string>{});
    for (ForeignKey& key : metadata.foreign_keys) {
      key.generated_name = std::ranges::find(generated, key.name) != generated.end();
    }
    metadata.label_order = object.value("labelOrder", std::vector<std::string>{});
    metadata.tag_order = object.value("tagOrder", std::vector<std::string>{});
    metadata.restored_from_snapshot = object.value("restoredFromSnapshot", false);
    if (metadata.external_data) {
      metadata.external_data->given_schema = object.value("givenExternalSchema", false);
    }
    metadata.clone = ParseBaseTableDefinition(object.value("cloneDefinition", json()), "cloneTime");
    metadata.snapshot =
        ParseBaseTableDefinition(object.value("snapshotDefinition", json()), "snapshotTime");
    for (const json& policy : object.value("rowAccessPolicies", json::array())) {
      metadata.row_access_policies.push_back(ParseRowAccessPolicyRecord(policy));
    }
    metadata.had_row_access_policies =
        !metadata.row_access_policies.empty() || object.value("hadRowAccessPolicies", false);
    if (object.contains("creationTime") && object["creationTime"].is_string()) {
      metadata.creation_time = std::stoll(object["creationTime"].get<std::string>());
    }
    return metadata;
  } catch (const ApiError&) {
    return {};
  }
}

std::string TableCommentStatement(const TableReference& table, TableMetadata metadata,
                                  const std::vector<FieldSchema>& schema) {
  ValidateLabels(metadata.labels);
  ValidateResourceTags(metadata.resource_tags);
  if (metadata.external_data) {
    if (metadata.external_data->uris.empty()) {
      throw ApiError::Invalid("External table source URIs must not be empty");
    }
    if (metadata.external_data->format == "BIGTABLE") {
      ValidateBigtableExternal(*metadata.external_data);
    }
    for (const auto& uri : metadata.external_data->uris) {
      if (metadata.external_data->format == "BIGTABLE") {
        continue;
      }
      if (!uri.starts_with("gs://")) {
        throw ApiError::Unsupported("external table sources other than gs://");
      }
      FindGcsWildcard(uri);
    }
    if (schema.empty()) {
      throw ApiError::Unsupported("external tables without an explicit schema");
    }
    if (metadata.partitioned() || metadata.require_partition_filter ||
        !metadata.clustering.empty() || !metadata.primary_key.empty() ||
        !metadata.foreign_keys.empty() || metadata.default_collation ||
        metadata.default_rounding_mode != RoundingMode::kUnspecified || metadata.clone ||
        metadata.snapshot) {
      throw ApiError::Unsupported("external table storage options");
    }
    const auto& external = *metadata.external_data;
    if (external.max_bad_records && *external.max_bad_records > std::numeric_limits<int>::max()) {
      throw ApiError::Unsupported("external table max_bad_records out of range");
    }
    if (external.format != "PARQUET" && external.enum_as_string.has_value()) {
      throw ApiError::Unsupported("enum_as_string on a non-Parquet external table");
    }
    if (external.format == "NEWLINE_DELIMITED_JSON" && external.enable_list_inference) {
      throw ApiError::Unsupported("enable_list_inference on JSON external tables");
    }
    if (external.format == "CSV") {
      if (external.enable_list_inference) {
        throw ApiError::Unsupported("enable_list_inference on CSV external tables");
      }
      if (external.skip_leading_rows &&
          (*external.skip_leading_rows < 0 ||
           *external.skip_leading_rows > std::numeric_limits<int>::max())) {
        throw ApiError::Unsupported("CSV external table skip_leading_rows out of range");
      }
      const TextEncoding encoding =
          ParseTextEncoding(external.encoding.value_or("UTF-8")).value_or(TextEncoding::kUtf8);
      const char delimiter = ExternalCsvDelimiter(external.field_delimiter.value_or(","), encoding);
      if (std::ranges::any_of(schema, [](const FieldSchema& field) {
            return field.mode == FieldMode::kRepeated || field.type == FieldType::kRecord;
          })) {
        throw ApiError::Invalid("CSV external tables do not support nested or repeated fields");
      }
      if (external.quote) {
        ParseCsvQuote(*external.quote, std::string(1, delimiter));
      }
      CheckCsvNullMarkers(external.null_marker.has_value(), external.null_markers.has_value());
      // Detection reads values with the default quote and NULL markers.
      if (external.autodetect.value_or(false) &&
          (external.quote || external.allow_quoted_newlines || external.null_marker ||
           external.null_markers)) {
        throw ApiError::Unsupported(
            "quote, allow_quoted_newlines and NULL markers with CSV schema auto-detection");
      }
    } else if (external.format == "PARQUET" && external.encoding) {
      throw ApiError::Unsupported("encoding on Parquet external tables");
    } else if (external.skip_leading_rows || external.field_delimiter || external.quote ||
               external.allow_quoted_newlines || external.allow_jagged_rows ||
               external.null_marker || external.null_markers ||
               external.preserve_ascii_control_characters || external.ignore_unknown_values) {
      throw ApiError::Unsupported("CSV options on non-CSV external tables");
    }
    // CSV detection takes these options, and JSON detection date_format, as BigQuery's do in its
    // answers in external_table_types_followups.api.answers.json and
    // external_table_types_open.api.answers.json; how the others change JSON detection is not
    // known.
    for (const auto& [name, value] : {
             std::pair{"time_zone", &external.time_zone},
             {"date_format", &external.date_format},
             {"datetime_format", &external.datetime_format},
             {"time_format", &external.time_format},
             {"timestamp_format", &external.timestamp_format},
         }) {
      if (*value && external.autodetect.value_or(false) && external.format != "CSV" &&
          (value != &external.date_format || external.format != "NEWLINE_DELIMITED_JSON")) {
        throw ApiError::Unsupported(std::string(name) + " with schema auto-detection");
      }
    }
    const auto unsupported = std::ranges::find_if(schema, [&external](const FieldSchema& field) {
      return UnsupportedExternalField(field, external.format == "CSV");
    });
    if (unsupported != schema.end()) {
      throw ApiError::Unsupported("this external table column definition: " + unsupported->name);
    }
  }
  if (metadata.foreign_keys.size() > 64) {
    throw ApiError::Unsupported("more than 64 foreign keys");
  }
  std::vector<std::string> constraint_names;
  for (const ForeignKey& key : metadata.foreign_keys) {
    if (key.name.empty()) {
      continue;
    }
    const std::string name = ToLowerAscii(key.name);
    if (name == "pk$" || (name.starts_with("fk$") && !key.generated_name) ||
        std::ranges::find(constraint_names, name) != constraint_names.end()) {
      throw ApiError::Unsupported("duplicate or reserved foreign key names");
    }
    constraint_names.push_back(name);
  }
  ValidatePartitioning(metadata, schema);
  metadata.primary_key = PrimaryKeyColumns(metadata.primary_key, schema);
  json comment = metadata.ToJson();
  for (const ForeignKey& key : metadata.foreign_keys) {
    if (key.generated_name) {
      comment["generatedForeignKeyNames"].push_back(key.name);
    }
  }
  if (!metadata.tag_order.empty()) {
    comment["tagOrder"] = metadata.tag_order;
  }
  if (!metadata.label_order.empty()) {
    comment["labelOrder"] = metadata.label_order;
  }
  if (metadata.restored_from_snapshot) {
    comment["restoredFromSnapshot"] = true;
  }
  if (metadata.external_data && metadata.external_data->given_schema) {
    comment["givenExternalSchema"] = true;
  }
  for (const RowAccessPolicy& policy : metadata.row_access_policies) {
    comment["rowAccessPolicies"].push_back(RowAccessPolicyRecord(policy));
  }
  if (metadata.had_row_access_policies && metadata.row_access_policies.empty()) {
    comment["hadRowAccessPolicies"] = true;
  }
  return std::format("COMMENT ON TABLE {} IS {}", QualifiedName(table),
                     metadata.empty() ? "NULL" : QuoteLiteral(comment.dump()));
}

std::string ViewCommentStatement(const TableReference& table, const ViewMetadata& view) {
  if (view.metadata.external_data) {
    throw ApiError::Invalid("A view cannot have externalDataConfiguration");
  }
  if (!view.metadata.foreign_keys.empty()) {
    throw ApiError::Unsupported("foreign keys on views");
  }
  ValidateLabels(view.metadata.labels);
  ValidateResourceTags(view.metadata.resource_tags);
  if (view.metadata.require_partition_filter) {
    throw ApiError::Unsupported("requirePartitionFilter on views");
  }
  // BigQuery keeps the primary key tables.patch gives a view, but rejects one tables.insert gives
  // it; what it does with one on a materialized view is not known.
  if (!view.metadata.primary_key.empty() && view.materialized) {
    throw ApiError::Unsupported("tableConstraints on materialized views");
  }
  if (view.metadata.partitioned() || !view.metadata.clustering.empty()) {
    if (view.materialized) {
      throw ApiError::Unsupported("partitioning or clustering of materialized views");
    }
    throw ApiError::Invalid("A view cannot be partitioned or clustered");
  }
  // A view has no columns of its own to give a default rounding mode, and what BigQuery does with
  // one is not known.
  if (view.metadata.default_rounding_mode != RoundingMode::kUnspecified) {
    throw ApiError::Unsupported("defaultRoundingMode on views");
  }
  ViewMetadata stored = view;
  stored.metadata.primary_key = PrimaryKeyColumns(view.metadata.primary_key, view.schema);
  json comment = stored.metadata.ToJson();
  if (!view.metadata.tag_order.empty()) {
    comment["tagOrder"] = view.metadata.tag_order;
  }
  if (!view.metadata.label_order.empty()) {
    comment["labelOrder"] = view.metadata.label_order;
  }
  if (view.materialized) {
    comment["materialized"] = true;
    if (view.materialized_source) {
      const auto& source = *view.materialized_source;
      comment["materializedSource"] = {
          {"projectId", source.table.project_id},
          {"datasetId", source.table.dataset_id},
          {"tableId", source.table.table_id},
          {"creationTime", source.creation_time},
      };
    }
  }
  comment["query"] = view.query;
  comment["fields"] = SchemaToJson(view.schema).at("fields");
  return std::format("COMMENT ON VIEW {} IS {}", QualifiedName(table),
                     QuoteLiteral(comment.dump()));
}

std::optional<ViewMetadata> ParseViewMetadata(const std::optional<std::string>& comment) {
  const json metadata = ParseComment(comment);
  if (!metadata.is_object() || !metadata.contains("query") || !metadata["query"].is_string() ||
      !metadata.contains("fields") || !metadata["fields"].is_array()) {
    return std::nullopt;
  }
  ViewMetadata view{
      .query = metadata["query"].get<std::string>(),
      .schema = {},
      .metadata = CommentMetadata(comment),
      .materialized = metadata.value("materialized", false),
  };
  try {
    if (view.materialized && metadata.contains("materializedSource")) {
      const auto& source = metadata["materializedSource"];
      view.materialized_source = MaterializedViewSource{
          .table =
              {
                  .project_id = source.at("projectId").get<std::string>(),
                  .dataset_id = source.at("datasetId").get<std::string>(),
                  .table_id = source.at("tableId").get<std::string>(),
              },
          .creation_time = source.at("creationTime").get<int64_t>(),
      };
    }
    for (const json& field : metadata["fields"]) {
      view.schema.push_back(FieldSchemaFromJson(field));
    }
  } catch (const ApiError&) {
    return std::nullopt;
  }
  return view;
}

}  // namespace bigquery_emulator_duckdb
