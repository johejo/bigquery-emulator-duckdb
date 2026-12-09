#include "src/information_schema_tables.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_join.h"
#include "googlesql/public/strings.h"
#include "nlohmann/json.hpp"
#include "src/api_error.h"
#include "src/duckdb_sql.h"
#include "src/field_schema.h"
#include "src/information_schema_options.h"
#include "src/information_schema_rows.h"
#include "src/information_schema_view.h"
#include "src/partitioning.h"
#include "src/references.h"
#include "src/row_access_policy.h"
#include "src/table_metadata.h"
#include "src/table_source.h"
#include "src/type_mapping.h"

namespace bigquery_emulator_duckdb::information_schema {

namespace {

// The time_zone, date_format, datetime_format, time_format and timestamp_format options `external`
// sets, in the order BigQuery lists them, as its answers in
// external_table_datetime_formats.api.answers.json show.
std::vector<std::pair<std::string_view, std::string>> DatetimeFormatOptions(
    const GcsExternalData& external) {
  std::vector<std::pair<std::string_view, std::string>> options;
  for (const auto& [name, value] : {
           std::pair<std::string_view, const std::optional<std::string>*>{"time_zone",
                                                                          &external.time_zone},
           {"date_format", &external.date_format},
           {"datetime_format", &external.datetime_format},
           {"time_format", &external.time_format},
           {"timestamp_format", &external.timestamp_format},
       }) {
    if (value->has_value()) {
      options.emplace_back(name, StringOptionValue(value->value()));
    }
  }
  return options;
}

// The decimal_target_types option value of `targets`, as uris lists its URIs.
std::string DecimalTargetTypesValue(const std::vector<std::string>& targets) {
  std::vector<std::string> values;
  std::ranges::transform(targets, std::back_inserter(values), StringOptionValue);
  return "[" + absl::StrJoin(values, ", ") + "]";
}

// DDL omits redundant collations: the table's default, and binary when there is no nonempty
// default. Nested STRING fields and array elements carry their own COLLATE clauses.
absl::StatusOr<std::string> ColumnTypeDdl(FieldSchema field,
                                          const std::optional<std::string>& default_collation,
                                          googlesql::TypeFactory* type_factory) {
  const bool repeated = field.mode == FieldMode::kRepeated;
  field.mode = FieldMode::kNullable;
  std::string text;
  if (field.type == FieldType::kRecord) {
    std::vector<std::string> children;
    for (const FieldSchema& child : field.fields) {
      auto type = ColumnTypeDdl(child, default_collation, type_factory);
      if (!type.ok()) {
        return type.status();
      }
      children.push_back(child.name + " " + *type);
    }
    text = "STRUCT<" + absl::StrJoin(children, ", ") + ">";
  } else {
    auto type = GoogleSqlTypeName(field, type_factory);
    if (!type.ok()) {
      return type.status();
    }
    text = *type;
    if (field.collation.has_value() && *field.collation != default_collation.value_or("")) {
      text += " COLLATE " + QuoteLiteral(*field.collation);
    }
  }
  return repeated ? "ARRAY<" + text + ">" : text;
}

// The hive_partition_uri_prefix of an external table's DDL, BigQuery's: the source URI prefix
// without the keys a CUSTOM one encodes. None for options DDL cannot set, STRINGS or no mode, for
// which BigQuery gives no DDL.
std::optional<std::string> HivePrefixOption(const HivePartitioning& hive) {
  if (hive.mode.empty() || hive.mode == "STRINGS") {
    return std::nullopt;
  }
  const size_t schema = hive.source_uri_prefix.find("/{");
  return schema == std::string::npos ? hive.source_uri_prefix
                                     : hive.source_uri_prefix.substr(0, schema + 1);
}

absl::StatusOr<std::string> TableDdl(
    const std::string& project, const std::string& dataset, const std::string& table,
    const std::vector<FieldSchema>& schema, const std::optional<std::string>& default_collation,
    const std::optional<GcsExternalData>& external, const std::vector<std::string>& primary_key,
    const std::vector<ForeignKey>& foreign_keys, googlesql::TypeFactory* type_factory) {
  std::vector<std::string> columns;
  for (const FieldSchema& field : schema) {
    absl::StatusOr<std::string> type = ColumnTypeDdl(field, default_collation, type_factory);
    if (!type.ok()) {
      return type.status();
    }
    columns.push_back("  " + field.name + " " + *type +
                      (field.mode == FieldMode::kRequired ? " NOT NULL" : ""));
  }
  if (!primary_key.empty()) {
    std::vector<std::string> keys;
    std::ranges::transform(primary_key, std::back_inserter(keys), [](const std::string& name) {
      return googlesql::ToIdentifierLiteral(name);
    });
    columns.push_back("  PRIMARY KEY (" + absl::StrJoin(keys, ", ") + ") NOT ENFORCED");
  }
  for (const ForeignKey& key : foreign_keys) {
    std::vector<std::string> local;
    std::vector<std::string> remote;
    for (const ForeignKeyColumn& column : key.columns) {
      local.push_back(googlesql::ToIdentifierLiteral(column.referencing_column));
      remote.push_back(googlesql::ToIdentifierLiteral(column.referenced_column));
    }
    const TableReference& target = key.referenced_table;
    columns.push_back(
        "  " +
        (key.generated_name ? "" : "CONSTRAINT " + googlesql::ToIdentifierLiteral(key.name) + " ") +
        "FOREIGN KEY (" + absl::StrJoin(local, ", ") + ") REFERENCES `" + target.project_id + "." +
        target.dataset_id + "." + target.table_id + "`(" + absl::StrJoin(remote, ", ") +
        ") NOT ENFORCED");
  }
  std::string ddl = std::string(external ? "CREATE EXTERNAL TABLE `" : "CREATE TABLE `") + project +
                    "." + dataset + "." + table + "`";
  // An object table gives its connection and its two options, object_metadata unquoted; BigQuery
  // lists the fixed columns only of one created through tables.insert, which is not autodetected.
  if (external.has_value() && external->object_metadata.has_value()) {
    const GcsExternalData& data = *external;
    if (!data.autodetect.value_or(false)) {
      ddl += "\n(\n" + absl::StrJoin(columns, ",\n") + "\n)";
    }
    std::vector<std::string> uris;
    std::ranges::transform(data.uris, std::back_inserter(uris), StringOptionValue);
    return ddl + "\nWITH CONNECTION `" + data.connection_id.value_or("") +
           "`\nOPTIONS(\n  object_metadata=" + data.object_metadata.value_or("") + ",\n  uris=[" +
           absl::StrJoin(uris, ", ") + "]\n);";
  }
  // BigQuery includes the detected Bigtable schema in the DDL it displays.
  if (!external || external->format == "BIGTABLE" ||
      (external->format != "PARQUET" && !external->autodetect.value_or(false))) {
    ddl += "\n(\n" + absl::StrJoin(columns, ",\n") + "\n)";
  }
  // A CUSTOM schema created by DDL lists its keys, one in the prefix lists none, and AUTO has no
  // list.
  const std::optional<HivePartitioning>& hive =
      external ? external->hive_partitioning : std::nullopt;
  if (hive && hive->mode == "AUTO") {
    ddl += "\nWITH PARTITION COLUMNS";
  } else if (hive && hive->mode == "CUSTOM") {
    std::vector<std::string> keys;
    if (hive->source_uri_prefix.find("/{") == std::string::npos) {
      for (size_t i = schema.size() - hive->fields.size(); i < schema.size(); ++i) {
        keys.push_back(columns.at(i));
      }
    }
    ddl += "\nWITH PARTITION COLUMNS (\n" + absl::StrJoin(keys, ",\n") + "\n)";
  }
  if (external) {
    std::vector<std::string> uris;
    std::ranges::transform(external->uris, std::back_inserter(uris), StringOptionValue);
    ddl += "\nOPTIONS(\n";
    const auto flag = [&ddl](std::string_view name, const std::optional<bool>& value) {
      if (value) {
        ddl += std::format("  {}={},\n", name, *value ? "true" : "false");
      }
    };
    flag("allow_jagged_rows", external->allow_jagged_rows);
    flag("allow_quoted_newlines", external->allow_quoted_newlines);
    if (external->enum_as_string.has_value()) {
      ddl +=
          std::string("  enum_as_string=") + (*external->enum_as_string ? "true" : "false") + ",\n";
    }
    if (external->enable_list_inference.has_value()) {
      ddl += std::string("  enable_list_inference=") +
             (*external->enable_list_inference ? "true" : "false") + ",\n";
    }
    // BigQuery's DDL leaves out UTF-8, which TABLE_OPTIONS lists.
    if (external->encoding && *external->encoding != "UTF-8") {
      ddl += "  encoding=" + StringOptionValue(*external->encoding) + ",\n";
    }
    // BigQuery's DDL leaves out null_markers and the default field_delimiter and quote.
    if (external->field_delimiter && *external->field_delimiter != ",") {
      ddl += "  field_delimiter=" + StringOptionValue(*external->field_delimiter) + ",\n";
    }
    if (external->null_marker) {
      ddl += "  null_marker=" + StringOptionValue(*external->null_marker) + ",\n";
    }
    flag("preserve_ascii_control_characters", external->preserve_ascii_control_characters);
    if (external->quote && *external->quote != "\"") {
      ddl += "  quote=" + StringOptionValue(*external->quote) + ",\n";
    }
    // tables.get reports skipLeadingRows 0, but the DDL leaves it out.
    if (external->skip_leading_rows.value_or(0) != 0) {
      ddl += "  skip_leading_rows=" + std::to_string(*external->skip_leading_rows) + ",\n";
    }
    flag("ignore_unknown_values", external->ignore_unknown_values);
    if (external->compression) {
      ddl += "  compression=" + StringOptionValue(*external->compression) + ",\n";
    }
    if (external->max_bad_records) {
      ddl += "  max_bad_records=" + std::to_string(*external->max_bad_records) + ",\n";
    }
    for (const auto& [name, value] : DatetimeFormatOptions(*external)) {
      ddl += std::format("  {}={},\n", name, value);
    }
    // The displayed options use the REST format spelling and omit bigtableOptions.
    ddl += "  format=" + StringOptionValue(external->format) + ",\n";
    // After format, as BigQuery's answers in external_decimal_target_types.api.answers.json
    // show; where it goes relative to the Hive options is not known.
    if (external->decimal_target_types) {
      ddl += "  decimal_target_types=" + DecimalTargetTypesValue(*external->decimal_target_types) +
             ",\n";
    }
    if (hive) {
      ddl +=
          "  hive_partition_uri_prefix=" + StringOptionValue(HivePrefixOption(*hive).value_or("")) +
          ",\n";
      flag("require_hive_partition_filter",
           hive->require_partition_filter.value_or(false) ? std::optional(true) : std::nullopt);
    }
    ddl += "  uris=[" + absl::StrJoin(uris, ", ") + "]\n)";
  }
  return ddl + ";";
}

std::string ViewDdl(const std::string& project, const std::string& dataset,
                    const std::string& table, const std::string& query, bool materialized) {
  return std::string(materialized ? "CREATE MATERIALIZED VIEW `" : "CREATE VIEW `") + project +
         "." + dataset + "." + table + "`\nAS " + query + ";";
}

// The ID of the partition of a row of a table partitioned as `metadata` says, as a DuckDB
// expression: NULL for a table that is not partitioned.
std::string PartitionId(const TableMetadata& metadata) {
  if (metadata.time_partitioning.has_value()) {
    const std::string column = QuoteIdentifier(metadata.time_partitioning->field);
    std::string format;
    switch (metadata.time_partitioning->type) {
      case TimePartitionUnit::kDay:
        format = "%Y%m%d";
        break;
      case TimePartitionUnit::kHour:
        format = "%Y%m%d%H";
        break;
      case TimePartitionUnit::kMonth:
        format = "%Y%m";
        break;
      case TimePartitionUnit::kYear:
        format = "%Y";
        break;
    }
    // Partition boundaries are in UTC, which DuckDB's session time zone is.
    return "CASE WHEN " + column + " IS NULL THEN '__NULL__' WHEN CAST(" + column +
           " AS DATE) NOT BETWEEN DATE '1960-01-01' AND DATE '2159-12-31' THEN "
           "'__UNPARTITIONED__' ELSE strftime(" +
           column + ", '" + format + "') END";
  }
  if (const std::optional<RangePartitioning>& range = metadata.range_partitioning) {
    const std::string column = QuoteIdentifier(range->field);
    const std::string start = std::to_string(range->start);
    const std::string interval = std::to_string(range->interval);
    return "CASE WHEN " + column + " IS NULL THEN '__NULL__' WHEN " + column + " < " + start +
           " OR " + column + " >= " + std::to_string(range->end) +
           " THEN '__UNPARTITIONED__' ELSE CAST(" + start + " + (" + column + " - " + start +
           ") // " + interval + " * " + interval + " AS VARCHAR) END";
  }
  return "CAST(NULL AS VARCHAR)";
}

// Appends a COLUMN_FIELD_PATHS row for `field` and for each field nested in it. The fields of
// a repeated record are described by their own types, as BigQuery does.
absl::Status AppendFieldPaths(const Row& identity, const std::string& column,
                              const std::string& path, const FieldSchema& field,
                              googlesql::TypeFactory* type_factory, std::vector<Row>& rows) {
  absl::StatusOr<std::string> type = GoogleSqlTypeName(field, type_factory);
  if (!type.ok()) {
    return type.status();
  }
  rows.push_back(
      Concat(identity, {
                           String(column),
                           String(path),
                           String(*type),
                           OptionalString(field.description),
                           // BigQuery spells a field without collation "NULL".
                           // BigQuery spells a column without collation "NULL".
                           String(field.collation.value_or("NULL")),
                           OptionalString(std::string(RoundingModeName(field.rounding_mode))),
                           kEmptyArray,
                       }));
  for (const FieldSchema& child : field.fields) {
    if (absl::Status status =
            AppendFieldPaths(identity, column, path + "." + child.name, child, type_factory, rows);
        !status.ok()) {
      return status;
    }
  }
  return absl::OkStatus();
}

}  // namespace

absl::StatusOr<std::vector<Row>> TablesRows(const ViewContext& context) {
  std::vector<Row> rows;
  for (const DatasetReference& dataset : context.datasets) {
    const std::string& project = dataset.project_id;
    for (const std::string& table : context.source.ListTables(project, dataset.dataset_id)) {
      const std::optional<std::vector<FieldSchema>> schema =
          context.source.FindTable(project, dataset.dataset_id, table);
      if (!schema.has_value()) {
        // Dropped since it was listed.
        continue;
      }
      std::optional<ViewDescription> view_description =
          context.source.FindView(project, dataset.dataset_id, table);
      const std::optional<std::string> view_query =
          view_description.has_value() ? std::optional(view_description->query) : std::nullopt;
      Cell ddl = kNull;
      // A clone or snapshot names its base table and the time it was made, as snapshot_time_ms.
      std::optional<BaseTableDefinition> base;
      bool snapshot = false;
      std::optional<GcsExternalData> external;
      std::optional<std::string> default_collation;
      int64_t creation_time =
          view_description.has_value() ? view_description->metadata.creation_time : 0;
      if (!view_query.has_value()) {
        std::vector<std::string> primary_key;
        std::vector<ForeignKey> foreign_keys;
        if (std::optional<TableDescription> description =
                context.source.DescribeTable(project, dataset.dataset_id, table)) {
          foreign_keys = description->metadata.foreign_keys;
          primary_key = description->metadata.primary_key;
          snapshot = description->metadata.snapshot.has_value();
          external = description->metadata.external_data;
          base = snapshot ? std::move(description->metadata.snapshot)
                          : std::move(description->metadata.clone);
          creation_time = description->metadata.creation_time;
          default_collation = description->metadata.default_collation;
        }
        // BigQuery gives no DDL for Hive partitioning options DDL cannot set.
        if (!external || !external->hive_partitioning ||
            HivePrefixOption(*external->hive_partitioning)) {
          absl::StatusOr<std::string> table_ddl =
              TableDdl(project, dataset.dataset_id, table, *schema, default_collation, external,
                       primary_key, foreign_keys, context.type_factory);
          if (!table_ddl.ok()) {
            return table_ddl.status();
          }
          if (default_collation.has_value()) {
            table_ddl->pop_back();
            *table_ddl += "\nDEFAULT COLLATE " + QuoteLiteral(*default_collation) + ";";
          }
          if (snapshot && base.has_value() && !foreign_keys.empty()) {
            const TableReference& source = base->base_table;
            *table_ddl = std::format(
                "CREATE SNAPSHOT TABLE `{}.{}.{}`\nCLONE `{}.{}.{}`\n"
                "FOR SYSTEM_TIME AS OF TIMESTAMP \"{}\";",
                project, dataset.dataset_id, table, source.project_id, source.dataset_id,
                source.table_id, base->time);
          }
          ddl = String(*table_ddl);
        }
      } else if (!view_query->empty()) {
        ddl = String(ViewDdl(project, dataset.dataset_id, table, *view_query,
                             view_description->materialized));
      }
      const std::optional<int64_t> watermark =
          view_query.has_value()
              ? std::nullopt
              : context.source.UpsertApplyWatermark(
                    {.project_id = project, .dataset_id = dataset.dataset_id, .table_id = table});
      rows.push_back(
          Concat(Identity(dataset, table),
                 {
                     String(view_description && view_description->materialized ? "MATERIALIZED VIEW"
                            : view_query.has_value()                           ? "VIEW"
                            : external                                         ? "EXTERNAL"
                            : snapshot                                         ? "SNAPSHOT"
                            : base.has_value()                                 ? "CLONE"
                                                                               : "BASE TABLE"),
                     view_query.has_value() || external ? kNull : String("NATIVE"),
                     String(view_query.has_value() || snapshot || external ? "NO" : "YES"),
                     String("NO"),
                     String("NO"),
                     String("NO"),
                     CreationTime(creation_time),
                     base ? String(base->base_table.project_id) : kNull,
                     base ? String(base->base_table.dataset_id) : kNull,
                     base ? String(base->base_table.table_id) : kNull,
                     base ? String(base->time) : kNull,
                     kNull,
                     kNull,
                     kNull,
                     kNull,
                     kNull,
                     ddl,
                     default_collation.has_value() ? String(*default_collation) : kNull,
                     kNull,
                     watermark.has_value() ? String(FormatMillis(*watermark)) : kNull,
                 }));
    }
  }
  return rows;
}

absl::StatusOr<std::vector<Row>> TableSnapshotsRows(const ViewContext& context) {
  std::vector<Row> rows;
  for (const DatasetReference& dataset : context.datasets) {
    for (const std::string& table :
         context.source.ListTables(dataset.project_id, dataset.dataset_id)) {
      const std::optional<TableDescription> description =
          context.source.DescribeTable(dataset.project_id, dataset.dataset_id, table);
      if (!description.has_value() || !description->metadata.snapshot.has_value()) {
        continue;
      }
      const BaseTableDefinition& snapshot = *description->metadata.snapshot;
      rows.push_back(Concat(Identity(dataset, table), {
                                                          String(snapshot.base_table.project_id),
                                                          String(snapshot.base_table.dataset_id),
                                                          String(snapshot.base_table.table_id),
                                                          String(snapshot.time),
                                                      }));
    }
  }
  return rows;
}

absl::StatusOr<std::vector<Row>> RowAccessPoliciesRows(const ViewContext& context) {
  std::vector<Row> rows;
  for (const DatasetReference& dataset : context.datasets) {
    // The view leaves out hidden datasets, whose IDs begin with an underscore
    // (third_party/bigquery_docs/information-schema-row-access-policies.md, Limitations).
    if (dataset.dataset_id.starts_with('_')) {
      continue;
    }
    for (const std::string& table :
         context.source.ListTables(dataset.project_id, dataset.dataset_id)) {
      const std::optional<TableDescription> description =
          context.source.DescribeTable(dataset.project_id, dataset.dataset_id, table);
      if (!description.has_value()) {
        continue;
      }
      std::ranges::transform(description->metadata.row_access_policies, std::back_inserter(rows),
                             [&](const RowAccessPolicy& policy) {
                               return Concat(Identity(dataset, table),
                                             {
                                                 String(policy.policy_id),
                                                 String(policy.filter_predicate),
                                                 String(FormatMicros(policy.creation_time)),
                                                 String(FormatMicros(policy.last_modified_time)),
                                             });
                             });
    }
  }
  return rows;
}

absl::StatusOr<std::vector<Row>> TableConstraintsRows(const ViewContext& context) {
  std::vector<Row> rows;
  for (const DatasetReference& dataset : context.datasets) {
    for (const std::string& table :
         context.source.ListTables(dataset.project_id, dataset.dataset_id)) {
      const std::optional<TableDescription> description =
          context.source.DescribeTable(dataset.project_id, dataset.dataset_id, table);
      if (!description.has_value()) {
        continue;
      }
      if (!description->metadata.primary_key.empty()) {
        rows.push_back(Concat(Concat(Identity(dataset, table + ".pk$"), Identity(dataset, table)),
                              {String("PRIMARY KEY"), String("NO"), String("NO"), String("NO")}));
      }
      for (const ForeignKey& key : description->metadata.foreign_keys) {
        if (key.name.empty()) {
          throw ApiError::Unsupported("INFORMATION_SCHEMA constraints for unnamed foreign keys");
        }
        rows.push_back(
            Concat(Concat(Identity(dataset, table + "." + key.name), Identity(dataset, table)),
                   {String("FOREIGN KEY"), String("NO"), String("NO"), String("NO")}));
      }
    }
  }
  return rows;
}

absl::StatusOr<std::vector<Row>> KeyColumnUsageRows(const ViewContext& context) {
  std::vector<Row> rows;
  for (const DatasetReference& dataset : context.datasets) {
    for (const std::string& table :
         context.source.ListTables(dataset.project_id, dataset.dataset_id)) {
      const std::optional<TableDescription> description =
          context.source.DescribeTable(dataset.project_id, dataset.dataset_id, table);
      if (!description.has_value()) {
        continue;
      }
      int64_t ordinal = 0;
      std::ranges::transform(
          description->metadata.primary_key, std::back_inserter(rows),
          [&](const std::string& column) {
            return Concat(Concat(Identity(dataset, table + ".pk$"), Identity(dataset, table)),
                          {String(column), Int(++ordinal), kNull});
          });
      for (const ForeignKey& key : description->metadata.foreign_keys) {
        if (key.name.empty()) {
          throw ApiError::Unsupported("INFORMATION_SCHEMA constraints for unnamed foreign keys");
        }
        const TableReference& target = key.referenced_table;
        const auto referenced =
            context.source.DescribeTable(target.project_id, target.dataset_id, target.table_id);
        if (!referenced) {
          throw ApiError::Unsupported("KEY_COLUMN_USAGE after a referenced table was removed");
        }
        ordinal = 0;
        for (const ForeignKeyColumn& column : key.columns) {
          const auto& primary = referenced->metadata.primary_key;
          const auto position = std::ranges::find(primary, column.referenced_column);
          if (position == primary.end()) {
            throw ApiError::Unsupported("KEY_COLUMN_USAGE after a referenced primary key changed");
          }
          rows.push_back(
              Concat(Concat(Identity(dataset, table + "." + key.name), Identity(dataset, table)),
                     {
                         String(column.referencing_column),
                         Int(++ordinal),
                         Int(static_cast<int64_t>(position - primary.begin()) + 1),
                     }));
        }
      }
    }
  }
  return rows;
}

absl::StatusOr<std::vector<Row>> TableOptionsRows(const ViewContext& context) {
  std::vector<Row> rows;
  for (const DatasetReference& dataset : context.datasets) {
    const std::string& project = dataset.project_id;
    for (const std::string& table : context.source.ListTables(project, dataset.dataset_id)) {
      std::optional<TableMetadata> metadata;
      if (std::optional<ViewDescription> view =
              context.source.FindView(project, dataset.dataset_id, table)) {
        metadata = std::move(view->metadata);
      } else if (std::optional<TableDescription> description =
                     context.source.DescribeTable(project, dataset.dataset_id, table)) {
        metadata = std::move(description->metadata);
      } else {
        continue;
      }
      std::vector<Option> options =
          CommonOptions(metadata->description, metadata->friendly_name, metadata->labels,
                        metadata->default_rounding_mode, metadata->label_order,
                        metadata->resource_tags, metadata->tag_order);
      if (metadata->external_data) {
        std::vector<std::string> uris;
        std::ranges::transform(metadata->external_data->uris, std::back_inserter(uris),
                               StringOptionValue);
        if (metadata->external_data->enum_as_string.has_value()) {
          options.push_back({
              .name = "enum_as_string",
              .type = "BOOL",
              .value = *metadata->external_data->enum_as_string ? "true" : "false",
          });
        }
        if (metadata->external_data->enable_list_inference.has_value()) {
          options.push_back({
              .name = "enable_list_inference",
              .type = "BOOL",
              .value = *metadata->external_data->enable_list_inference ? "true" : "false",
          });
        }
        const auto& external = *metadata->external_data;
        // BigQuery lists the CSV options a table sets, other than null_markers.
        const auto flag = [&options](std::string_view name, const std::optional<bool>& value) {
          if (value) {
            options.push_back(
                {.name = std::string(name), .type = "BOOL", .value = *value ? "true" : "false"});
          }
        };
        flag("allow_jagged_rows", external.allow_jagged_rows);
        flag("allow_quoted_newlines", external.allow_quoted_newlines);
        flag("ignore_unknown_values", external.ignore_unknown_values);
        flag("preserve_ascii_control_characters", external.preserve_ascii_control_characters);
        if (external.null_marker) {
          options.push_back({
              .name = "null_marker",
              .type = "STRING",
              .value = StringOptionValue(*external.null_marker),
          });
        }
        if (external.quote) {
          options.push_back(
              {.name = "quote", .type = "STRING", .value = StringOptionValue(*external.quote)});
        }
        if (external.field_delimiter) {
          options.push_back({
              .name = "field_delimiter",
              .type = "STRING",
              .value = StringOptionValue(*external.field_delimiter),
          });
        }
        for (const auto& [name, value] :
             {std::pair{"compression", &external.compression}, {"encoding", &external.encoding}}) {
          if (*value) {
            options.push_back(
                {.name = name, .type = "STRING", .value = StringOptionValue(**value)});
          }
        }
        if (external.max_bad_records) {
          options.push_back({
              .name = "max_bad_records",
              .type = "INT64",
              .value = std::to_string(*external.max_bad_records),
          });
        }
        if (external.decimal_target_types) {
          options.push_back({
              .name = "decimal_target_types",
              .type = "ARRAY<STRING>",
              .value = DecimalTargetTypesValue(*external.decimal_target_types),
          });
        }
        for (auto& [name, value] : DatetimeFormatOptions(external)) {
          options.push_back(
              {.name = std::string(name), .type = "STRING", .value = std::move(value)});
        }
        if (external.skip_leading_rows) {
          options.push_back({
              .name = "skip_leading_rows",
              .type = "INT64",
              .value = std::to_string(*external.skip_leading_rows),
          });
        }
        if (const auto& hive = external.hive_partitioning) {
          if (const std::optional<std::string> prefix = HivePrefixOption(*hive)) {
            options.push_back({
                .name = "hive_partition_uri_prefix",
                .type = "STRING",
                .value = StringOptionValue(*prefix),
            });
            if (hive->require_partition_filter.value_or(false)) {
              options.push_back(
                  {.name = "require_hive_partition_filter", .type = "BOOL", .value = "true"});
            }
          }
        }
        // BigQuery gives object_metadata unquoted, unlike other STRING options.
        if (const std::optional<std::string>& object = external.object_metadata) {
          options.push_back({
              .name = "object_metadata",
              .type = "STRING",
              .value = *object,
          });
        } else {
          options.push_back({
              .name = "format",
              .type = "STRING",
              .value = StringOptionValue(external.format),
          });
        }
        options.push_back({
            .name = "uris",
            .type = "ARRAY<STRING>",
            .value = "[" + absl::StrJoin(uris, ", ") + "]",
        });
      }
      if (metadata->restored_from_snapshot) {
        if (metadata->friendly_name.empty()) {
          options.push_back({.name = "friendly_name", .type = "STRING", .value = "\"\""});
        }
        if (metadata->labels.empty()) {
          options.push_back(
              {.name = "labels", .type = "ARRAY<STRUCT<STRING, STRING>>", .value = "[]"});
        }
      }
      if (metadata->require_partition_filter) {
        options.push_back({.name = "require_partition_filter", .type = "BOOL", .value = "true"});
      }
      if (metadata->time_partitioning && metadata->time_partitioning->expiration_ms) {
        options.push_back({
            .name = "partition_expiration_days",
            .type = "FLOAT64",
            .value = Float64OptionValue(
                static_cast<double>(*metadata->time_partitioning->expiration_ms) / 86400000.0),
        });
      }
      if (metadata->expiration_time.has_value()) {
        options.push_back({
            .name = "expiration_timestamp",
            .type = "TIMESTAMP",
            .value = "TIMESTAMP \"" + FormatMillis(*metadata->expiration_time) + "\"",
        });
      }
      AppendOptions(Identity(dataset, table), std::move(options), rows);
    }
  }
  return rows;
}

// Counts the rows of each partition of each table while the query is analyzed, as the other views
// read metadata, so that a table dropped meanwhile is left out. The emulator keeps no storage
// statistics, so the byte counts are 0, as tables.get reports numBytes, and no partition has a
// last modified time.
absl::StatusOr<std::vector<Row>> PartitionsRows(const ViewContext& context) {
  std::vector<Row> rows;
  for (const DatasetReference& dataset : context.datasets) {
    const std::string& project = dataset.project_id;
    for (const std::string& table : context.source.ListTables(project, dataset.dataset_id)) {
      // Views have no partitions.
      const std::optional<TableDescription> description =
          context.source.DescribeTable(project, dataset.dataset_id, table);
      if (!description.has_value()) {
        continue;
      }
      // A table without rows has no partitions, even one that is not partitioned.
      const std::optional<std::vector<std::pair<std::optional<std::string>, int64_t>>> counts =
          context.source.CountRows(
              {.project_id = project, .dataset_id = dataset.dataset_id, .table_id = table},
              PartitionId(description->metadata));
      if (!counts.has_value()) {
        continue;
      }
      for (const auto& [partition, count] : *counts) {
        rows.push_back(
            Concat(Identity(dataset, table), {
                                                 partition.has_value() ? String(*partition) : kNull,
                                                 Int(count),
                                                 Int(0),
                                                 Int(0),
                                                 kNull,
                                                 String("ACTIVE"),
                                             }));
      }
    }
  }
  return rows;
}

absl::StatusOr<std::vector<Row>> ViewsRows(const ViewContext& context) {
  std::vector<Row> rows;
  for (const DatasetReference& dataset : context.datasets) {
    for (const std::string& table :
         context.source.ListTables(dataset.project_id, dataset.dataset_id)) {
      const std::optional<ViewDescription> description =
          context.source.FindView(dataset.project_id, dataset.dataset_id, table);
      if (!description.has_value() || description->materialized) {
        continue;
      }
      rows.push_back(
          Concat(Identity(dataset, table), {
                                               OptionalString(description->query),
                                               kNull,
                                               // Views without an emulator definition have an
                                               // unknown SQL dialect too.
                                               description->query.empty() ? kNull : String("YES"),
                                           }));
    }
  }
  return rows;
}

absl::StatusOr<std::vector<Row>> ColumnsRows(const ViewContext& context) {
  std::vector<Row> rows;
  for (const DatasetReference& dataset : context.datasets) {
    for (const std::string& table :
         context.source.ListTables(dataset.project_id, dataset.dataset_id)) {
      const std::optional<std::vector<FieldSchema>> schema =
          context.source.FindTable(dataset.project_id, dataset.dataset_id, table);
      if (!schema.has_value()) {
        continue;
      }
      for (size_t i = 0; i < schema->size(); ++i) {
        const FieldSchema& field = schema->at(i);
        absl::StatusOr<std::string> type = GoogleSqlTypeName(field, context.type_factory);
        if (!type.ok()) {
          return type.status();
        }
        rows.push_back(
            Concat(Identity(dataset, table),
                   {
                       String(field.name),
                       Int(static_cast<int64_t>(i) + 1),
                       // An ARRAY is never NULL.
                       String(field.mode == FieldMode::kNullable ? "YES" : "NO"),
                       String(*type),
                       String("NEVER"),
                       kNull,
                       kNull,
                       String("NO"),
                       kNull,
                       String("NO"),
                       String("NO"),
                       kNull,
                       String(field.collation.value_or("NULL")),
                       OptionalString(field.default_value_expression),
                       OptionalString(std::string(RoundingModeName(field.rounding_mode))),
                       kEmptyArray,
                       String("NO"),
                       kNull,
                       kNull,
                       kNull,
                       kNull,
                       kNull,
                       kNull,
                   }));
      }
    }
  }
  return rows;
}
absl::StatusOr<std::vector<Row>> ColumnFieldPathsRows(const ViewContext& context) {
  std::vector<Row> rows;
  for (const DatasetReference& dataset : context.datasets) {
    for (const std::string& table :
         context.source.ListTables(dataset.project_id, dataset.dataset_id)) {
      const std::optional<std::vector<FieldSchema>> schema =
          context.source.FindTable(dataset.project_id, dataset.dataset_id, table);
      if (!schema.has_value()) {
        continue;
      }
      for (const FieldSchema& field : *schema) {
        if (absl::Status status = AppendFieldPaths(Identity(dataset, table), field.name, field.name,
                                                   field, context.type_factory, rows);
            !status.ok()) {
          return status;
        }
      }
    }
  }
  return rows;
}

}  // namespace bigquery_emulator_duckdb::information_schema
