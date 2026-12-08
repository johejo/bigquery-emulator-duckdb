#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "src/field_schema.h"
#include "src/references.h"
#include "src/routine.h"
#include "src/row_access_policy.h"
#include "src/statement_resources.h"
#include "src/table_metadata.h"

namespace googlesql {
class Value;
}  // namespace googlesql

// What the translator returns: the statement's DuckDB SQL with what the emulator records about it
// besides DuckDB's own catalog.

namespace bigquery_emulator_duckdb {

// The view a CREATE VIEW defines, which the emulator records next to the DuckDB view: DuckDB
// keeps neither the GoogleSQL query, its BigQuery schema nor the metadata its OPTIONS give.
struct ViewDefinition {
  TableReference table;
  std::string query;
  std::vector<FieldSchema> schema = {};
  TableMetadata metadata;
  bool if_not_exists = false;
  bool materialized = false;
  std::optional<MaterializedViewSource> materialized_source = {};
};

// The table a CREATE TABLE [AS SELECT] defines, whose BigQuery schema the emulator records with
// it: the declared types, NOT NULL as REQUIRED, type parameters, defaults and descriptions, and
// the description, friendly name and labels its OPTIONS give. CREATE TABLE COPY and CLONE also
// fill it with the rows of `rows_from`. A CREATE EXTERNAL TABLE without columns has an empty
// schema and SQL without a column list, which the runtime completes from its sources.
struct TableDefinition {
  TableReference table;
  std::vector<FieldSchema> schema = {};
  TableMetadata metadata;
  bool if_not_exists = false;
  std::optional<TableReference> rows_from = {};
  // Alternative read query for rows_from, when it needs one.
  std::optional<std::string> rows_query = {};
  // DuckDB's CREATE TABLE AS SELECT cannot declare NOT NULL; apply it after creating the table.
  bool as_select = false;
  // A temporary table belongs to its script rather than to a dataset, whose default expiration
  // it does not take.
  bool temporary = false;
  // CREATE TABLE LIKE, COPY and CLONE copy the schema of another table. They declare no defaults
  // but keep those of `schema`, which are GoogleSQL and set once the table exists.
  bool copies_table = false;
  // Whether the fields keep their rounding modes rather than take the table's default, as those of
  // CREATE TABLE LIKE, COPY and CLONE, a copy job and a table a job replaces do.
  bool keeps_rounding_modes = false;
  // The columns of CREATE EXTERNAL TABLE's WITH PARTITION COLUMNS, which the sources' paths must
  // have, as partition keys, after the other columns.
  std::vector<FieldSchema> partition_columns = {};
  // Whether the runtime has read an external table's sources for its schema and keys.
  bool sources_read = false;
};

// The dataset a CREATE SCHEMA defines, with the description, friendly name and labels its OPTIONS
// give, which the emulator records next to the DuckDB schema.
struct DatasetDefinition {
  DatasetReference dataset;
  DatasetMetadata metadata;
  bool if_not_exists = false;
};

// What SET OPTIONS sets on a table or dataset. Tags also support incremental updates;
// NULL incremental operands leave tags unchanged.
struct OptionUpdates {
  std::optional<bool> require_partition_filter = {};
  std::optional<std::string> description = {};
  std::optional<std::string> friendly_name = {};
  std::optional<std::map<std::string, std::string>> labels = {};
  std::vector<std::string> label_order;
  std::optional<std::map<std::string, std::string>> resource_tags = {};
  std::vector<std::string> tag_order;
  bool merge_resource_tags = false;
  std::map<std::string, std::string> removed_tags;
  std::optional<std::optional<int64_t>> expiration_time = {};
  std::optional<std::optional<int64_t>> default_table_expiration_ms = {};
  std::optional<std::optional<int64_t>> partition_expiration_ms = {};
  std::optional<std::optional<int64_t>> default_partition_expiration_ms = {};
  std::optional<std::optional<int64_t>> max_time_travel_hours = {};
  std::optional<std::string> storage_billing_model = {};
  std::optional<bool> is_case_insensitive = {};
  std::optional<RoundingMode> default_rounding_mode = {};
  std::optional<std::string> default_collation = {};
};

// The routine a CREATE FUNCTION defines, which the emulator records next to its DuckDB macro.
struct RoutineDefinition {
  Routine routine;
  bool if_not_exists = false;
};

// ALTER TABLE ADD COLUMN [IF NOT EXISTS].
struct AddColumnAction {
  FieldSchema field;
  bool if_not_exists = false;
};

// ALTER TABLE DROP COLUMN [IF EXISTS].
struct DropColumnAction {
  std::string name;
  bool if_exists = false;
};

// ALTER TABLE RENAME TO, which keeps the table in its dataset.
struct RenameTableAction {
  std::string table_id;
};

// ALTER TABLE ALTER COLUMN [IF EXISTS] SET OPTIONS, which sets the column's description and
// rounding mode; NULL clears them.
struct ColumnOptionsAction {
  std::string name;
  std::optional<std::string> description = {};
  std::optional<RoundingMode> rounding_mode = {};
  bool if_exists = false;
};

// ALTER TABLE ALTER COLUMN [IF EXISTS] SET/DROP DEFAULT. Literal values allow constraint
// validation. A pointer rather than an optional, so that the many files that read translated
// statements do not parse GoogleSQL's value.h, which takes seconds.
struct ColumnDefaultAction {
  std::string name;
  std::string expression = {};
  std::string sql = {};
  std::shared_ptr<const googlesql::Value> literal = {};
  bool drop = false;
  bool if_exists = false;
};

// ALTER TABLE ADD PRIMARY KEY of `columns`, or DROP PRIMARY KEY [IF EXISTS] when `drop`.
struct PrimaryKeyAction {
  std::vector<std::string> columns = {};
  bool drop = false;
  bool if_exists = false;
};

struct AddForeignKeyAction {
  ForeignKey key;
  TableDescription referenced;
  bool if_not_exists = false;
};

struct DropConstraintAction {
  std::string name;
  bool if_exists = false;
};

using TableAlterAction = std::variant<AddColumnAction, DropColumnAction, RenameTableAction,
                                      ColumnOptionsAction, ColumnDefaultAction, PrimaryKeyAction,
                                      AddForeignKeyAction, DropConstraintAction, OptionUpdates>;

// The actions of an ALTER TABLE, in order. DuckDB takes one action per ALTER and keeps neither
// the BigQuery schema nor the metadata they change, so the emulator applies them to what the table
// has when the statement runs.
struct TableAlteration {
  TableReference table;
  std::vector<TableAlterAction> actions = {};
  bool if_exists = false;
};

// ALTER VIEW SET OPTIONS preserves the stored query, schema and materialization source.
struct ViewAlteration {
  TableReference table;
  OptionUpdates options = {};
  std::vector<ColumnOptionsAction> columns = {};
  bool if_exists = false;
  bool materialized = false;
};

// ALTER SCHEMA SET OPTIONS, which the emulator applies to what the dataset has when it runs.
struct DatasetAlteration {
  DatasetReference dataset;
  OptionUpdates options = {};
  bool if_exists = false;
};

// CREATE [OR REPLACE] ROW ACCESS POLICY [IF NOT EXISTS], DROP ROW ACCESS POLICY [IF EXISTS] or
// DROP ALL ROW ACCESS POLICIES on `table`, which the emulator applies to the policies its
// metadata records when the statement runs. `policy` has no times: the runtime sets them.
struct RowAccessPolicyChange {
  enum class Kind : uint8_t { kCreate, kDrop, kDropAll };
  TableReference table;
  Kind kind = Kind::kCreate;
  RowAccessPolicy policy = {};
  bool or_replace = false;
  bool if_not_exists = false;
  bool if_exists = false;
};

// A statement translated to DuckDB, with what the emulator needs to know about it besides its SQL.
struct TranslatedStatement {
  // Empty for ALTER TABLE and ALTER SCHEMA, whose DuckDB statements depend on what the table or
  // dataset has when they run.
  std::string sql;
  // Owns any prepared reads named by sql through execution. Never part of stored definitions;
  // a result that needs it beyond execution shares ownership rather than borrowing this object.
  std::shared_ptr<StatementResources> resources = {};
  // JobStatistics2.statementType: SELECT, INSERT, CREATE_TABLE_AS_SELECT, DROP_VIEW, ...
  std::string statement_type;
  // The schema of the rows a query returns, as ResultSchema reports it; empty for other statements.
  std::optional<std::vector<FieldSchema>> result_schema;
  // The table or view, the dataset, or the routine that a DDL statement creates, alters or drops.
  std::optional<TableReference> ddl_target_table;
  std::optional<DatasetReference> ddl_target_dataset;
  std::optional<RoutineReference> ddl_target_routine;
  // The table whose rows a DML statement or TRUNCATE TABLE changes.
  std::optional<TableReference> written_table;
  // Whether CREATE OR REPLACE replaces the relation or property graph its target names, if there
  // is one.
  bool replaces = false;
  bool ddl_if_exists = false;
  // What the emulator records besides DuckDB's own catalog, at most one of which is set.
  std::optional<TableDefinition> table;
  std::optional<TableAlteration> altered_table;
  std::optional<ViewDefinition> view;
  std::optional<ViewAlteration> altered_view;
  std::optional<DatasetDefinition> dataset;
  std::optional<DatasetAlteration> altered_dataset;
  std::optional<RoutineDefinition> routine;
  std::optional<RowAccessPolicyChange> row_access_policy;
  // The policies DROP ALL ROW ACCESS POLICIES drops, as JobStatistics2 reports them.
  std::optional<int64_t> affected_row_access_policies;
  // Whether the statement reads a table with row access policies.
  bool row_level_security_applied = false;
  // Canonical GoogleSQL DDL, kept for resolving subsequent graph queries.
  std::optional<std::string> property_graph_definition;
  std::optional<TableReference> property_graph;
  // IF NOT EXISTS or IF EXISTS: a graph that exists, or is missing, makes the statement do nothing.
  bool skips_property_graph = false;
  bool reads_property_graph = false;
};

}  // namespace bigquery_emulator_duckdb
