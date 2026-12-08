#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "nlohmann/json_fwd.hpp"
#include "src/field_schema.h"
#include "src/location.h"
#include "src/partitioning.h"
#include "src/references.h"
#include "src/row_access_policy.h"

namespace bigquery_emulator_duckdb {

// ExternalDataConfiguration.hivePartitioningOptions. Without a mode, which DDL always sets, the
// options are only stored, as BigQuery stores them, and the table is not partitioned. A CUSTOM
// prefix created by DDL ends in a slash and encodes no keys; one given by tables.insert encodes
// them, as gs://bucket/table/{dt:DATE}.
struct HivePartitioning {
  std::string mode = {};
  std::string source_uri_prefix = {};
  std::optional<bool> require_partition_filter = std::nullopt;
  // The partition keys, which the schema ends with, in the order of the paths.
  std::vector<std::string> fields = {};
  bool operator==(const HivePartitioning&) const = default;
};

struct BigtableCellOptions {
  std::optional<std::string> type = std::nullopt;
  std::optional<std::string> encoding = std::nullopt;
  std::optional<bool> only_read_latest = std::nullopt;
  bool operator==(const BigtableCellOptions&) const = default;
};

struct BigtableColumn {
  // The qualifier bytes used to match cells. Keep the submitted base64 spelling for metadata.
  std::string qualifier;
  std::optional<std::string> qualifier_encoded = std::nullopt;
  std::optional<std::string> field_name = std::nullopt;
  BigtableCellOptions cells = {};
  [[nodiscard]] const std::string& Name() const { return field_name ? *field_name : qualifier; }
  bool operator==(const BigtableColumn&) const = default;
};

struct BigtableFamily {
  std::string family_id;
  BigtableCellOptions cells = {};
  std::vector<BigtableColumn> columns = {};
  bool operator==(const BigtableFamily&) const = default;
};

struct BigtableOptions {
  std::vector<BigtableFamily> column_families;
  std::optional<bool> ignore_unspecified_column_families;
  std::optional<bool> read_rowkey_as_string;
  std::optional<bool> output_column_families_as_json;
  bool operator==(const BigtableOptions&) const = default;
};

nlohmann::json BigtableOptionsJson(const BigtableOptions& options);

// External sources and their format-specific read settings.
struct GcsExternalData {
  std::vector<std::string> uris;
  std::optional<bool> autodetect;
  std::optional<bool> enable_list_inference = std::nullopt;
  std::optional<bool> enum_as_string = std::nullopt;
  // decimalTargetTypes of a Parquet table, as given; none when it leaves them out or empty.
  std::optional<std::vector<std::string>> decimal_target_types = std::nullopt;
  std::string format = "PARQUET";
  std::optional<BigtableOptions> bigtable_options = std::nullopt;
  std::optional<int64_t> skip_leading_rows = std::nullopt;
  std::optional<std::string> field_delimiter = std::nullopt;
  std::optional<std::string> quote = std::nullopt;
  std::optional<bool> allow_quoted_newlines = std::nullopt;
  std::optional<bool> allow_jagged_rows = std::nullopt;
  std::optional<std::string> null_marker = std::nullopt;
  std::optional<std::vector<std::string>> null_markers = std::nullopt;
  std::optional<bool> preserve_ascii_control_characters = std::nullopt;
  std::optional<bool> ignore_unknown_values = std::nullopt;
  // GZIP or NONE, as given.
  std::optional<std::string> compression = std::nullopt;
  std::optional<int64_t> max_bad_records = std::nullopt;
  // csvOptions.encoding of a CSV table, or jsonOptions.encoding of a JSON one, as given.
  std::optional<std::string> encoding = std::nullopt;
  std::optional<HivePartitioning> hive_partitioning = std::nullopt;
  // time_zone, date_format, datetime_format, time_format and timestamp_format, as given.
  std::optional<std::string> time_zone = std::nullopt;
  std::optional<std::string> date_format = std::nullopt;
  std::optional<std::string> datetime_format = std::nullopt;
  std::optional<std::string> time_format = std::nullopt;
  std::optional<std::string> timestamp_format = std::nullopt;
  // Whether tables.insert gave a JSON table with autodetect its schema, which reads take
  // differently from a detected one. The table's comment keeps it; its resource does not show it.
  bool given_schema = false;
  // objectMetadata of an object table, SIMPLE, whose format is empty.
  std::optional<std::string> object_metadata = std::nullopt;
  // The PROJECT.LOCATION.CONNECTION of an object table's connection, as ConnectionKey gives it.
  std::optional<std::string> connection_id = std::nullopt;
  bool operator==(const GcsExternalData&) const = default;

  [[nodiscard]] bool object_table() const { return object_metadata.has_value(); }
};

// Table.rangePartitioning: `field` split into partitions of `interval` from `start` to `end`.
struct RangePartitioning {
  std::string field;
  int64_t start = 0;
  int64_t end = 0;
  int64_t interval = 0;

  bool operator==(const RangePartitioning&) const = default;
};

// Table.cloneDefinition or snapshotDefinition: the table a clone or a table snapshot was made
// of, and when.
struct BaseTableDefinition {
  TableReference base_table;
  // cloneTime or snapshotTime in RFC 3339, as tables.get reports it; empty until the table is
  // created, which sets it to the table's creation time.
  std::string time = {};
};

struct ForeignKeyColumn {
  std::string referencing_column;
  std::string referenced_column;
  bool operator==(const ForeignKeyColumn&) const = default;
};

// TableConstraints.foreignKeys, in declaration order.
struct ForeignKey {
  std::string name;
  TableReference referenced_table;
  std::vector<ForeignKeyColumn> columns;
  // Generated DDL names appear in REST but not in INFORMATION_SCHEMA.TABLES.ddl.
  bool generated_name = false;
  // Compare the REST-visible definition; a metadata round trip need not retain its origin.
  bool operator==(const ForeignKey& other) const {
    return name == other.name && columns == other.columns &&
           referenced_table.project_id == other.referenced_table.project_id &&
           referenced_table.dataset_id == other.referenced_table.dataset_id &&
           referenced_table.table_id == other.referenced_table.table_id;
  }
};

// What a table or view carries besides its schema: Table.description, friendlyName, labels and
// resourceTags, a table's unenforced primary and foreign keys, its partitioning and clustering,
// which only shape how BigQuery stores it, the defaultRoundingMode that NUMERIC and BIGNUMERIC
// fields added to it later take, the cloneDefinition of a clone or snapshotDefinition of a table
// snapshot, and its expiration. An empty description or friendly name, or kUnspecified rounding
// mode, is unset.
struct TableMetadata {
  std::optional<GcsExternalData> external_data;
  std::string description;
  std::string friendly_name;
  std::map<std::string, std::string> labels;
  // DDL array order, which TABLE_OPTIONS exposes.
  std::vector<std::string> label_order;
  std::map<std::string, std::string> resource_tags;
  std::vector<std::string> tag_order;
  std::optional<TimePartitioning> time_partitioning;
  std::optional<RangePartitioning> range_partitioning;
  // Queries must have a predicate eligible for partition elimination.
  bool require_partition_filter = false;
  std::vector<std::string> clustering;  // Clustering.fields.
  // TableConstraints.primaryKey.columns; empty when the table has no primary key.
  std::vector<std::string> primary_key;
  std::vector<ForeignKey> foreign_keys;
  RoundingMode default_rounding_mode = RoundingMode::kUnspecified;
  std::optional<std::string> default_collation;
  std::optional<BaseTableDefinition> clone;
  // A table snapshot is read-only: only its metadata can change.
  std::optional<BaseTableDefinition> snapshot;
  // Restored tables list friendly_name and labels in TABLE_OPTIONS even when empty.
  bool restored_from_snapshot = false;
  std::optional<int64_t> expiration_time;  // Milliseconds since the Unix epoch.
  // Output only and persisted with the table; the Storage API's default stream uses it.
  int64_t creation_time = 0;  // Milliseconds since the Unix epoch; unknown for old tables.
  // Row access policies, in creation order, which the Table resource does not show. Whether the
  // table ever had any, since BigQuery restricts time travel on such a table even after they are
  // dropped.
  std::vector<RowAccessPolicy> row_access_policies;
  bool had_row_access_policies = false;

  [[nodiscard]] bool empty() const {
    return !external_data && description.empty() && friendly_name.empty() && labels.empty() &&
           resource_tags.empty() && !partitioned() && !require_partition_filter &&
           clustering.empty() && primary_key.empty() && foreign_keys.empty() &&
           default_rounding_mode == RoundingMode::kUnspecified && !clone.has_value() &&
           !snapshot.has_value() && !expiration_time.has_value() && !restored_from_snapshot &&
           creation_time == 0 && !default_collation.has_value() && row_access_policies.empty() &&
           !had_row_access_policies;
  }
  [[nodiscard]] bool partitioned() const {
    return time_partitioning.has_value() || range_partitioning.has_value();
  }

  // The fields of a Table resource that it sets.
  [[nodiscard]] nlohmann::json ToJson() const;
};

// Load-job properties are checked against an existing destination, not applied as updates.
struct DestinationTableProperties {
  std::optional<std::string> description;
  std::optional<std::string> friendly_name;
  std::optional<std::map<std::string, std::string>> labels;
};

// Why ordinary row writes are forbidden. Independent of how rows are read: a snapshot
// reads native storage, while a converted read query need not imply a write restriction.
// Metadata changes and explicit table replacement have their own validation.
// kRowAccessPolicy: the table has row access policies, and none gives the statement's session user
// TRUE filter access, which DML requires.
enum class TableWriteRestriction : uint8_t {
  kNone,
  kExternalNumericStorage,
  kSnapshot,
  kExternal,
  kRowAccessPolicy,
};

// The schema and metadata of a table as tables.get reports them.
struct TableDescription {
  std::vector<FieldSchema> schema;
  TableMetadata metadata;
};

// The identity of the base table of a materialized view. Recreating the table does not
// repair the materialized view; its original creation time must still match.
struct MaterializedViewSource {
  TableReference table;
  int64_t creation_time = 0;
};

// A view as INFORMATION_SCHEMA describes it: its GoogleSQL query, empty when it is unknown, and
// its metadata.
struct ViewDescription {
  std::string query;
  TableMetadata metadata;
  bool materialized = false;
  std::optional<MaterializedViewSource> materialized_source = {};
};

// What a dataset carries besides its reference: Dataset.description, friendlyName, labels and
// resourceTags, defaultTableExpirationMs, which sets the expiration of tables and views created in
// it later, defaultRoundingMode, which tables created in it later take as their own, and
// maxTimeTravelHours, which limits historical reads. The emulator keeps them in a table of its
// own, since DuckDB cannot comment on a schema.
struct DatasetMetadata {
  std::string description;
  std::string friendly_name;
  std::map<std::string, std::string> labels;
  std::vector<std::string> label_order;
  std::map<std::string, std::string> resource_tags;
  std::vector<std::string> tag_order;
  std::optional<int64_t> default_table_expiration_ms;
  std::optional<int64_t> default_partition_expiration_ms;
  std::optional<int64_t> max_time_travel_hours;
  std::string storage_billing_model;  // Empty when no model was explicitly set.
  // Preserve an explicitly disabled setting in REST responses.
  std::optional<bool> is_case_insensitive;
  RoundingMode default_rounding_mode = RoundingMode::kUnspecified;
  std::optional<std::string> default_collation;
  // Output only and recorded with the dataset.
  int64_t creation_time = 0;  // Milliseconds since the Unix epoch; unknown for old datasets.
  // As CanonicalLocation spells it; empty for a dataset recorded before datasets had locations,
  // which were all in the US.
  std::string location;

  [[nodiscard]] bool empty() const {
    return description.empty() && friendly_name.empty() && labels.empty() &&
           resource_tags.empty() && !default_table_expiration_ms.has_value() &&
           !default_partition_expiration_ms.has_value() && !max_time_travel_hours.has_value() &&
           storage_billing_model.empty() && !is_case_insensitive.has_value() &&
           default_rounding_mode == RoundingMode::kUnspecified && creation_time == 0 &&
           location.empty() && !default_collation.has_value();
  }
  [[nodiscard]] std::string Location() const {
    return location.empty() ? kDefaultLocation : location;
  }

  // The fields of a Dataset resource that it sets.
  [[nodiscard]] nlohmann::json ToJson() const;
};

// The metadata of the Table resource `table`; a field it leaves out or sets to null is unset,
// and cloneDefinition and snapshotDefinition, which are output only, are ignored. Throws
// ApiError::Invalid for a field of the wrong type, a label BigQuery rejects, or partitioning the
// emulator does not support.
TableMetadata TableMetadataFromJson(const nlohmann::json& table);

// tables.patch (`patch`) or tables.update applied to `metadata`. tables.patch replaces the fields
// `body` sets, clears those it sets to null, labels included, and merges its labels, a null value
// removing one;
// resourceTags patches merge keys and preserve their order. An empty object is a no-op on
// tables, and null clears table tags. Empty patches on tagged datasets and null dataset tags
// remain unsupported. Full updates replace resourceTags.
// tables.update replaces the description, friendly name, labels, clustering, primary key, default
// rounding mode and expiration, including the required partition filter. tables.patch keeps the
// primary key when tableConstraints has none. Foreign keys can be preserved or cleared; adding
// or replacing their definitions through REST updates remains unsupported.
// Partitioning cannot change, so both keep it and reject a different one, and both keep the
// cloneDefinition and snapshotDefinition. Throws as TableMetadataFromJson does.
void UpdateTableMetadata(TableMetadata& metadata, const nlohmann::json& body, bool patch);

// The metadata of the Dataset resource `dataset`, in the US unless it names another location.
// Throws ApiError::Invalid for a field of the wrong type, for a location BigQuery does not have
// and for a label BigQuery rejects.
DatasetMetadata DatasetMetadataFromJson(const nlohmann::json& dataset);

// Dataset time travel windows are whole days from two through seven days.
void ValidateMaxTimeTravelHours(const std::optional<int64_t>& hours);

// datasets.patch (`patch`) or datasets.update applied to `metadata`, as UpdateTableMetadata does
// for tables, except that datasets.update keeps the friendly name when `body` leaves it out; a
// defaultTableExpirationMs of 0 clears it, as BigQuery documents for datasets.patch. A location
// must be the dataset's own, since a dataset cannot move. Throws as DatasetMetadataFromJson does.
void UpdateDatasetMetadata(DatasetMetadata& metadata, const nlohmann::json& body, bool patch);

// Throws ApiError::Invalid for a default table expiration BigQuery rejects: one shorter than an
// hour.
void ValidateDefaultTableExpiration(const std::optional<int64_t>& milliseconds);

// The expiration a table or view created at `creation_time` in a dataset with `dataset`'s default
// takes when its own `expiration_time` is unset; times are milliseconds since the Unix epoch.
std::optional<int64_t> ExpirationWithDefault(const std::optional<int64_t>& expiration_time,
                                             int64_t creation_time, const DatasetMetadata& dataset);

// Throws ApiError::Invalid for labels BigQuery rejects: more than 64, a key that is empty or
// does not start with a lowercase letter, or a key or value longer than 63 characters or with
// characters other than lowercase letters, digits, underscores and dashes. Characters outside
// ASCII are allowed.
void ValidateLabels(const std::map<std::string, std::string>& labels);
// Checks locally verifiable tag limits; Cloud Resource Manager definitions are not consulted.
void ValidateResourceTags(const std::map<std::string, std::string>& tags);

// Throws ApiError::Unsupported with `what` when `body` sets the EncryptionConfiguration `key`,
// since the emulator does not encrypt tables with Cloud KMS keys. Null or {} leaves it unset.
void RejectEncryptionConfiguration(const nlohmann::json& body, const char* key,
                                   const std::string& what);

// Assigns fk$1, fk$2, ... to unnamed keys in declaration order.
// REST creation does not allow mixed names until its numbering is verified.
void AssignForeignKeyNames(std::vector<ForeignKey>& keys, bool allow_mixed_names);

// Validates a foreign key against the local and referenced schema. Forms whose validation
// behavior is not established are rejected as unsupported rather than approximated.
void ValidateForeignKey(const ForeignKey& key, const std::vector<FieldSchema>& schema,
                        const TableDescription& referenced);

// The columns of `primary_key` as `schema` spells them, which BigQuery reports whatever case
// they are given in. Throws ApiError::Invalid for a column `schema` lacks or of a type BigQuery
// rejects. BigQuery takes a REST primary key that names a column twice. BigQuery's documentation
// says that primary key columns cannot have default values, but it creates such tables.
std::vector<std::string> PrimaryKeyColumns(const std::vector<std::string>& primary_key,
                                           const std::vector<FieldSchema>& schema);

// Throws ApiError::Invalid for partitioning or clustering that `schema` cannot have: a field it
// lacks, or of a type, mode or depth BigQuery rejects, more than 4 clustering fields, or a range
// that is empty or has more than 10,000 partitions.
void ValidatePartitioning(const TableMetadata& metadata, const std::vector<FieldSchema>& schema);

// DuckDB cannot comment on a schema, so the emulator records each dataset's DatasetMetadata as
// JSON in this table of the project's `main` schema, which is not a dataset. A dataset the table
// has no row for has no metadata. Writes to it share the transaction that creates or drops the
// dataset's schema.
std::string DatasetMetadataTable(const std::string& project);

}  // namespace bigquery_emulator_duckdb
