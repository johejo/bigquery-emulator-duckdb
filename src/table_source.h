#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "src/field_schema.h"
#include "src/references.h"
#include "src/routine.h"
#include "src/statement_resources.h"
#include "src/table_metadata.h"

namespace bigquery_emulator_duckdb {

// Resolves a BigQuery table reference to its schema. The emulator implements it on top of the
// metadata it keeps in DuckDB.
class TableSource {
 public:
  virtual ~TableSource() = default;

  // Canonical spellings for table references and DDL targets. Missing resources retain their
  // input names so CREATE and IF EXISTS can apply their own existence rules. Routine references
  // deliberately do not use these methods.
  virtual DatasetReference ResolveDatasetReference(const DatasetReference& dataset) {
    return dataset;
  }
  virtual TableReference ResolveTableReference(const TableReference& table) { return table; }

  // Returns the columns of `project`.`dataset`.`table`, or nothing if there is no such table.
  virtual std::optional<std::vector<FieldSchema>> FindTable(const std::string& project,
                                                            const std::string& dataset,
                                                            const std::string& table) = 0;

  // The diagnostic for a resolved table name that FindTable did not find.
  [[nodiscard]] virtual absl::Status MissingTableError(const TableReference& table) const {
    return absl::NotFoundError("Table not found: " + table.project_id + "." + table.dataset_id +
                               "." + table.table_id);
  }

  virtual std::optional<std::string> FindPropertyGraph(const TableReference& /*graph*/) {
    return std::nullopt;
  }

  // An alternative read definition with the table's declared column names and query types,
  // or nullopt to read its named relation. Resolution must not stage or access source files:
  // resource-backed definitions defer that work to their preparation. Does not determine writes.
  virtual std::optional<TableRead> ReadQuery(const TableReference& /*table*/) {
    return std::nullopt;
  }

  // ReadQuery without `table`'s row access policies, for a view's DuckDB definition: queries read
  // the view through its GoogleSQL query, which applies them.
  virtual std::optional<TableRead> UnfilteredReadQuery(const TableReference& table) {
    return ReadQuery(table);
  }

  // Whether `table` has row access policies, which filter what a query reads from it.
  virtual bool HasRowAccessPolicies(const TableReference& /*table*/) { return false; }
  // Whether the statement's identity has TRUE filter access to `table`, or `table` has no row
  // access policies. Throws ApiError::Unsupported when that depends on members the emulator
  // cannot match.
  virtual bool HasTrueFilterAccess(const TableReference& /*table*/) { return true; }

  // Runtime-owned visibility for existing DML targets, qualified by `alias`. Unlike ReadQuery,
  // this restricts target selection without replacing the writable physical relation.
  virtual std::optional<std::string> DmlTargetFilter(const TableReference& /*table*/,
                                                     const std::string& /*alias*/) {
    return std::nullopt;
  }

  // Restrictions on ordinary row writes, not metadata changes or table replacement.
  // Implementations with other storage restrictions extend the snapshot check.
  virtual TableWriteRestriction WriteRestriction(const TableReference& table) {
    const auto description = DescribeTable(table.project_id, table.dataset_id, table.table_id);
    return description && description->metadata.snapshot ? TableWriteRestriction::kSnapshot
                                                         : TableWriteRestriction::kNone;
  }

  // When UPSERT and DELETE rows of Storage Write change data capture last changed `table`, in
  // milliseconds since the Unix epoch, or nothing for a table they never changed. BigQuery rejects
  // mutating DML on such a table and reports the time as its upsert_stream_apply_watermark.
  virtual std::optional<int64_t> UpsertApplyWatermark(const TableReference& /*table*/) {
    return std::nullopt;
  }

  // A query of the rows `table` had at `time`, in microseconds since the Unix epoch, for FOR
  // SYSTEM_TIME AS OF: InvalidArgument for a time BigQuery cannot read the table at, and
  // Unimplemented for one whose rows the emulator did not keep, as for every table by default.
  virtual absl::StatusOr<std::string> TimeTravelQuery(const TableReference& /*table*/,
                                                      int64_t /*time*/) {
    return absl::UnimplementedError("FOR SYSTEM_TIME AS OF");
  }

  // The schema and metadata of the table `project`.`dataset`.`table`, or nothing if there is no
  // such table or it is a view. For CREATE TABLE LIKE, COPY and CLONE and INFORMATION_SCHEMA;
  // none by default.
  virtual std::optional<TableDescription> DescribeTable(const std::string& /*project*/,
                                                        const std::string& /*dataset*/,
                                                        const std::string& /*table*/) {
    return std::nullopt;
  }

  // The metadata of the dataset `project`.`dataset`, or nothing if there is no such dataset. For
  // the default rounding mode that CREATE TABLE AS SELECT rounds with and INFORMATION_SCHEMA;
  // none by default.
  virtual std::optional<DatasetMetadata> DescribeDataset(const std::string& /*project*/,
                                                         const std::string& /*dataset*/) {
    return std::nullopt;
  }

  // The datasets of `project`, sorted by name, for INFORMATION_SCHEMA. None by default.
  virtual std::vector<std::string> ListDatasets(const std::string& /*project*/) { return {}; }

  // Whether the emulator holds the project `project`, for INFORMATION_SCHEMA. Every project by
  // default.
  virtual bool HasProject(const std::string& /*project*/) { return true; }

  // The ID of the project that `project` names, by its ID or by its number. `project` itself by
  // default, and for a project the emulator does not hold.
  [[nodiscard]] virtual std::string ProjectId(const std::string& project) const { return project; }

  // The location of the dataset `project`.`dataset`, or nothing if there is no such dataset, for
  // INFORMATION_SCHEMA. Unlike the lookups above, it does not count as the job using the dataset.
  // Nothing by default.
  virtual std::optional<std::string> DatasetLocation(const std::string& /*project*/,
                                                     const std::string& /*dataset*/) {
    return std::nullopt;
  }

  // Records that the job uses `name`, such as an INFORMATION_SCHEMA view of a region, which is in
  // `location`, as JobLocation::Reference does. Does nothing by default.
  virtual void ReferenceLocation(const std::string& /*name*/, const std::string& /*location*/) {}

  // The tables of `project`.`dataset`, sorted by name, for INFORMATION_SCHEMA. None by default.
  virtual std::vector<std::string> ListTables(const std::string& /*project*/,
                                              const std::string& /*dataset*/) {
    return {};
  }

  // The number of rows of `table` for each value of `key`, a DuckDB expression of type VARCHAR
  // over its columns, for INFORMATION_SCHEMA.PARTITIONS; nothing if there is no such table. Groups
  // without rows are left out. Nothing by default.
  virtual std::optional<std::vector<std::pair<std::optional<std::string>, int64_t>>> CountRows(
      const TableReference& /*table*/, const std::string& /*key*/) {
    return std::nullopt;
  }

  // The view `project`.`dataset`.`table`, or nothing for a table. For INFORMATION_SCHEMA; no
  // views by default.
  virtual std::optional<ViewDescription> FindView(const std::string& /*project*/,
                                                  const std::string& /*dataset*/,
                                                  const std::string& /*table*/) {
    return std::nullopt;
  }

  // The persistent routines of a dataset, sorted by name. None by default.
  virtual std::vector<Routine> ListRoutines(const DatasetReference& /*dataset*/) { return {}; }

  // The persistent UDF `routine`, or nothing if there is no such routine. None by default.
  virtual std::optional<Routine> FindRoutine(const RoutineReference& /*routine*/) {
    return std::nullopt;
  }

  // Whether a connection `key`, as ConnectionKey gives it, exists. None by default.
  virtual bool HasConnection(const std::string& /*key*/) { return false; }

  // The columns that EXTERNAL_QUERY returns for `query` on the connection `key`, as
  // ConnectionKey gives it, with the given JSON options, once its DuckDB
  // table macro ExternalDatabaseName(key) is registered. An error status for a connection that does
  // not exist or a query that EXTERNAL_QUERY rejects. No connections by default.
  virtual absl::StatusOr<std::vector<FieldSchema>> DescribeExternalQuery(
      const std::string& key, const std::string& /*query*/, const std::string& /*options*/) {
    return absl::NotFoundError("Not found: Connection " + key);
  }
};

}  // namespace bigquery_emulator_duckdb
