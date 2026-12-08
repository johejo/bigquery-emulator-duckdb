#include "src/translator/statement.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "googlesql/public/type.h"
#include "googlesql/resolved_ast/resolved_ast.h"
#include "src/analyzer.h"
#include "src/duckdb_sql.h"
#include "src/translator/context.h"
#include "src/translator/ddl.h"
#include "src/translator/dml.h"
#include "src/translator/function.h"
#include "src/translator/graph.h"
#include "src/translator/partition_filter.h"
#include "src/translator/scan.h"
#include "src/type_mapping.h"

namespace bigquery_emulator_duckdb::translator {
std::optional<std::string> Statement(const googlesql::ResolvedStatement& statement,
                                     const Scope& scope) {
  CheckPartitionFilters(statement);
  CollectReadFields(statement, scope.context);
  if (statement.Is<googlesql::ResolvedCreatePropertyGraphStmt>()) {
    return CreatePropertyGraph(*statement.GetAs<googlesql::ResolvedCreatePropertyGraphStmt>(),
                               scope);
  }
  if (!statement.hint_list().empty()) {
    return Unsupported(scope, "statement hints");
  }
  if (statement.Is<googlesql::ResolvedInsertStmt>()) {
    return Insert(*statement.GetAs<googlesql::ResolvedInsertStmt>(), scope);
  }
  if (statement.Is<googlesql::ResolvedUpdateStmt>()) {
    return Update(*statement.GetAs<googlesql::ResolvedUpdateStmt>(), scope);
  }
  if (statement.Is<googlesql::ResolvedDeleteStmt>()) {
    return Delete(*statement.GetAs<googlesql::ResolvedDeleteStmt>(), scope);
  }
  if (statement.Is<googlesql::ResolvedTruncateStmt>()) {
    return Truncate(*statement.GetAs<googlesql::ResolvedTruncateStmt>(), scope);
  }
  if (statement.Is<googlesql::ResolvedMergeStmt>()) {
    return Merge(*statement.GetAs<googlesql::ResolvedMergeStmt>(), scope);
  }
  if (statement.Is<googlesql::ResolvedCreateExternalTableStmt>()) {
    return CreateExternalTable(*statement.GetAs<googlesql::ResolvedCreateExternalTableStmt>(),
                               scope);
  }
  if (statement.Is<googlesql::ResolvedCreateTableStmt>()) {
    return CreateTable(*statement.GetAs<googlesql::ResolvedCreateTableStmt>(), scope);
  }
  if (statement.Is<googlesql::ResolvedCreateSnapshotTableStmt>()) {
    return CreateSnapshotTable(*statement.GetAs<googlesql::ResolvedCreateSnapshotTableStmt>(),
                               scope);
  }
  if (statement.Is<googlesql::ResolvedAlterTableStmt>()) {
    return AlterTable(*statement.GetAs<googlesql::ResolvedAlterTableStmt>(), scope);
  }
  if (statement.Is<googlesql::ResolvedAlterTableSetOptionsStmt>()) {
    return AlterTableSetOptions(*statement.GetAs<googlesql::ResolvedAlterTableSetOptionsStmt>(),
                                scope);
  }
  if (statement.Is<googlesql::ResolvedCreateTableAsSelectStmt>()) {
    return CreateTableAsSelect(*statement.GetAs<googlesql::ResolvedCreateTableAsSelectStmt>(),
                               scope);
  }
  if (statement.Is<googlesql::ResolvedCreateViewStmt>() ||
      statement.Is<googlesql::ResolvedCreateMaterializedViewStmt>()) {
    return CreateView(*statement.GetAs<googlesql::ResolvedCreateViewBase>(), scope);
  }
  if (statement.Is<googlesql::ResolvedAlterViewStmt>() ||
      statement.Is<googlesql::ResolvedAlterMaterializedViewStmt>()) {
    return AlterView(*statement.GetAs<googlesql::ResolvedAlterObjectStmt>(), scope);
  }
  if (statement.Is<googlesql::ResolvedCreateSchemaStmt>()) {
    return CreateSchema(*statement.GetAs<googlesql::ResolvedCreateSchemaStmt>(), scope);
  }
  if (statement.Is<googlesql::ResolvedAlterSchemaStmt>()) {
    return AlterSchema(*statement.GetAs<googlesql::ResolvedAlterSchemaStmt>(), scope);
  }
  if (statement.Is<googlesql::ResolvedDropStmt>()) {
    return Drop(*statement.GetAs<googlesql::ResolvedDropStmt>(), scope);
  }
  if (statement.Is<googlesql::ResolvedDropMaterializedViewStmt>()) {
    return DropMaterializedView(*statement.GetAs<googlesql::ResolvedDropMaterializedViewStmt>(),
                                scope);
  }
  if (statement.Is<googlesql::ResolvedDropSnapshotTableStmt>()) {
    return DropSnapshotTable(*statement.GetAs<googlesql::ResolvedDropSnapshotTableStmt>(), scope);
  }
  if (statement.Is<googlesql::ResolvedCreateRowAccessPolicyStmt>()) {
    return CreateRowAccessPolicy(*statement.GetAs<googlesql::ResolvedCreateRowAccessPolicyStmt>(),
                                 scope);
  }
  if (statement.Is<googlesql::ResolvedDropRowAccessPolicyStmt>()) {
    return DropRowAccessPolicy(*statement.GetAs<googlesql::ResolvedDropRowAccessPolicyStmt>(),
                               scope);
  }
  if (statement.Is<googlesql::ResolvedCreateProcedureStmt>()) {
    return CreateProcedure(*statement.GetAs<googlesql::ResolvedCreateProcedureStmt>(), scope);
  }
  if (statement.Is<googlesql::ResolvedCreateTableFunctionStmt>()) {
    return CreateTableFunction(*statement.GetAs<googlesql::ResolvedCreateTableFunctionStmt>(),
                               scope);
  }
  if (statement.Is<googlesql::ResolvedCreateFunctionStmt>()) {
    return CreateFunction(*statement.GetAs<googlesql::ResolvedCreateFunctionStmt>(), scope);
  }
  if (statement.Is<googlesql::ResolvedDropTableFunctionStmt>()) {
    return DropTableFunction(*statement.GetAs<googlesql::ResolvedDropTableFunctionStmt>(), scope);
  }
  if (statement.Is<googlesql::ResolvedDropFunctionStmt>()) {
    return DropFunction(*statement.GetAs<googlesql::ResolvedDropFunctionStmt>(), scope);
  }
  if (!statement.Is<googlesql::ResolvedQueryStmt>()) {
    return Unsupported(scope, "statement " + statement.node_kind_string());
  }
  const auto* query = statement.GetAs<googlesql::ResolvedQueryStmt>();
  if (std::ranges::any_of(query->output_column_list(),
                          [](const auto& output) { return HasGraph(output->column().type()); })) {
    return Unsupported(scope, "graph element or path results");
  }
  const auto relation = Scan(*query->query(), scope);
  if (!relation) {
    return std::nullopt;
  }
  std::vector<std::string> projections;
  const std::vector<std::string> names = ResultColumnNames(*query);
  const bool stored = scope.context.defaults.stores_result;
  const auto result_value = [&](const std::string& value, const googlesql::Type* type,
                                const std::string& name) {
    return ResultValue(scope.context.functions, value, type, name, stored);
  };
  // A value table of structs is returned as the structs' fields, like BigQuery does.
  if (query->is_value_table() && query->output_column_list_size() == 1 &&
      query->output_column_list(0)->column().type()->IsStruct()) {
    const auto& output = query->output_column_list(0)->column();
    const auto column = relation->columns.find(output.column_id());
    const auto& fields = output.type()->AsStruct()->fields();
    if (column == relation->columns.end() || fields.empty()) {
      return Unsupported(scope, "SELECT AS STRUCT without fields");
    }
    for (size_t i = 0; i < fields.size(); ++i) {
      projections.push_back(
          result_value("struct_extract_at(" + column->second + ", " + std::to_string(i + 1) + ")",
                       fields.at(i).type, names.at(i)) +
          " AS " +
          QuoteIdentifier(fields.at(i).name.empty() ? "_field_" + std::to_string(i + 1)
                                                    : fields.at(i).name));
    }
    return "SELECT " + Join(projections, ", ") + relation->From() + relation->Order();
  }
  for (size_t i = 0; i < names.size(); ++i) {
    const auto& output = query->output_column_list(static_cast<int>(i));
    const auto column = relation->columns.find(output->column().column_id());
    if (column == relation->columns.end()) {
      return std::nullopt;
    }
    projections.push_back(result_value(column->second, output->column().type(), names.at(i)) +
                          " AS " + QuoteIdentifier(output->name()));
  }
  if (projections.empty()) {
    return std::nullopt;
  }
  return "SELECT " + Join(projections, ", ") + relation->From() + relation->Order();
}

// JobStatistics2.statementType of a statement the translator supports.
std::string StatementType(const googlesql::ResolvedStatement& statement) {
  if (statement.Is<googlesql::ResolvedCreatePropertyGraphStmt>()) {
    return "CREATE_PROPERTY_GRAPH";
  }
  if (statement.Is<googlesql::ResolvedInsertStmt>()) {
    return "INSERT";
  }
  if (statement.Is<googlesql::ResolvedUpdateStmt>()) {
    return "UPDATE";
  }
  if (statement.Is<googlesql::ResolvedDeleteStmt>()) {
    return "DELETE";
  }
  if (statement.Is<googlesql::ResolvedTruncateStmt>()) {
    return "TRUNCATE_TABLE";
  }
  if (statement.Is<googlesql::ResolvedMergeStmt>()) {
    return "MERGE";
  }
  if (statement.Is<googlesql::ResolvedCreateExternalTableStmt>()) {
    return "CREATE_EXTERNAL_TABLE";
  }
  if (statement.Is<googlesql::ResolvedCreateTableStmt>()) {
    return "CREATE_TABLE";
  }
  if (statement.Is<googlesql::ResolvedCreateTableAsSelectStmt>()) {
    return "CREATE_TABLE_AS_SELECT";
  }
  if (statement.Is<googlesql::ResolvedCreateSnapshotTableStmt>()) {
    return "CREATE_SNAPSHOT_TABLE";
  }
  if (statement.Is<googlesql::ResolvedAlterTableStmt>() ||
      statement.Is<googlesql::ResolvedAlterTableSetOptionsStmt>()) {
    return "ALTER_TABLE";
  }
  if (statement.Is<googlesql::ResolvedAlterViewStmt>()) {
    return "ALTER_VIEW";
  }
  if (statement.Is<googlesql::ResolvedAlterMaterializedViewStmt>()) {
    return "ALTER_MATERIALIZED_VIEW";
  }
  if (statement.Is<googlesql::ResolvedAlterSchemaStmt>()) {
    return "ALTER_SCHEMA";
  }
  if (statement.Is<googlesql::ResolvedCreateMaterializedViewStmt>()) {
    return "CREATE_MATERIALIZED_VIEW";
  }
  if (statement.Is<googlesql::ResolvedCreateViewStmt>()) {
    return "CREATE_VIEW";
  }
  if (statement.Is<googlesql::ResolvedCreateSchemaStmt>()) {
    return "CREATE_SCHEMA";
  }
  if (statement.Is<googlesql::ResolvedDropStmt>()) {
    const auto type = ToUpperAscii(statement.GetAs<googlesql::ResolvedDropStmt>()->object_type());
    return type == "PROPERTY GRAPH"   ? "DROP_PROPERTY_GRAPH"
           : type == "EXTERNAL TABLE" ? "DROP_EXTERNAL_TABLE"
                                      : "DROP_" + type;
  }
  if (statement.Is<googlesql::ResolvedDropMaterializedViewStmt>()) {
    return "DROP_MATERIALIZED_VIEW";
  }
  if (statement.Is<googlesql::ResolvedDropSnapshotTableStmt>()) {
    return "DROP_SNAPSHOT_TABLE";
  }
  if (statement.Is<googlesql::ResolvedCreateRowAccessPolicyStmt>()) {
    return "CREATE_ROW_ACCESS_POLICY";
  }
  if (statement.Is<googlesql::ResolvedDropRowAccessPolicyStmt>()) {
    return "DROP_ROW_ACCESS_POLICY";
  }
  if (statement.Is<googlesql::ResolvedCreateProcedureStmt>()) {
    return "CREATE_PROCEDURE";
  }
  if (statement.Is<googlesql::ResolvedCreateTableFunctionStmt>()) {
    return "CREATE_TABLE_FUNCTION";
  }
  if (statement.Is<googlesql::ResolvedCreateFunctionStmt>()) {
    return "CREATE_FUNCTION";
  }
  if (statement.Is<googlesql::ResolvedDropTableFunctionStmt>()) {
    return "DROP_TABLE_FUNCTION";
  }
  if (statement.Is<googlesql::ResolvedDropFunctionStmt>()) {
    return "DROP_FUNCTION";
  }
  return "SELECT";
}

}  // namespace bigquery_emulator_duckdb::translator
