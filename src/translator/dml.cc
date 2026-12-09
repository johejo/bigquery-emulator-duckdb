#include "src/translator/dml.h"

#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "googlesql/public/catalog.h"
#include "googlesql/public/type.h"
#include "googlesql/resolved_ast/resolved_ast.h"
#include "src/api_error.h"
#include "src/catalog_table.h"
#include "src/duckdb_sql.h"
#include "src/field_schema.h"
#include "src/references.h"
#include "src/row_access_policy.h"
#include "src/table_metadata.h"
#include "src/timestamp_precision.h"
#include "src/translated_statement.h"
#include "src/translator/collation.h"
#include "src/translator/context.h"
#include "src/translator/expression.h"
#include "src/translator/function.h"
#include "src/translator/scan.h"
#include "src/type_mapping.h"

namespace bigquery_emulator_duckdb::translator {

namespace {

// The table modified by a DML statement, aliased as _t.
struct Target {
  std::string table;
  std::string visible = "TRUE";
  // Resolved column ID to the table's own column name.
  std::map<int, std::string> names;
  // The same columns qualified by the alias, for expressions.
  Columns columns;
  std::map<int, const googlesql::Type*> column_types;
  // The schema fields of the same columns, which say how values written to them are rounded.
  std::map<int, const FieldSchema*> fields;
};

// The schema field of the column `index` of `table`, or null for a table the emulator does not
// keep a schema for.
const FieldSchema* ColumnField(const googlesql::Table* table, int index) {
  const auto* kept = dynamic_cast<const BigQueryTable*>(table);
  return kept == nullptr ? nullptr : &kept->field(index);
}

// INSERT builds its columns separately from UPDATE/MERGE, but all DML must reject storage
// whose ordinary numbers would be mistaken for scaled BIGNUMERIC query values, and a table
// snapshot, which is read-only.
bool WritableDmlTable(const googlesql::Table* table, const Scope& scope) {
  if (dynamic_cast<const SqlTable*>(table) != nullptr) {
    Unsupported(scope, "DML on an INFORMATION_SCHEMA view");
    return false;
  }
  const auto* stored = dynamic_cast<const BigQueryTable*>(table);
  if (stored == nullptr) {
    return true;
  }
  switch (stored->WriteRestriction()) {
    case TableWriteRestriction::kExternalNumericStorage:
      Unsupported(scope, "DML on external numeric storage; copy the table first");
      return false;
    case TableWriteRestriction::kExternal:
      // BigQuery's answer for an object table, in
      // tests/e2e/scenarios/testdata/object_tables.api.yaml.
      throw ApiError::Invalid(
          "DML statements are only supported over tables that have data stored in BigQuery. "
          "Unsupported table: " +
          stored->reference().project_id + ":" + stored->reference().dataset_id + "." +
          stored->reference().table_id);
    case TableWriteRestriction::kSnapshot:
      throw std::invalid_argument("Invalid value: Table " + TableName(stored->reference()) +
                                  " is a snapshot, and snapshots are immutable.");
    case TableWriteRestriction::kRowAccessPolicy:
      // DML on a table with row access policies requires TRUE filter access.
      throw NoFullAccessQueryError(stored->reference());
    case TableWriteRestriction::kNone:
      break;
  }
  scope.context.statement.written_table = stored->reference();
  return true;
}

// The target of UPDATE, DELETE, MERGE or, if `truncates`, TRUNCATE TABLE. BigQuery rejects all but
// TRUNCATE TABLE on a table that Storage Write UPSERT and DELETE rows changed until it applied them
// all. The emulator applies them at once but cannot tell when BigQuery would, so it rejects them
// always.
std::optional<Target> DmlTarget(const googlesql::ResolvedTableScan& table, const Scope& scope,
                                bool truncates = false) {
  if (!table.hint_list().empty() || table.for_system_time_expr() != nullptr ||
      table.lock_mode() != nullptr || table.table()->IsValueTable() ||
      table.column_list_size() != table.column_index_list_size()) {
    return Unsupported(scope, "DML target with hints, FOR SYSTEM_TIME or a value table");
  }
  if (!WritableDmlTable(table.table(), scope)) {
    return std::nullopt;
  }
  if (const auto* stored = dynamic_cast<const BigQueryTable*>(table.table());
      !truncates && stored != nullptr && stored->UpsertApplyWatermark().has_value()) {
    throw ApiError::Invalid(
        "DELETE/UPDATE/MERGE DMLs are currently not supported over tables that had UPSERT "
        "streams.");
  }
  Target target{
      .table = QuoteIdentifierPath(table.table()->FullName()),
      .names = {},
      .columns = {},
      .column_types = {},
      .fields = {},
  };
  if (const auto* stored = dynamic_cast<const BigQueryTable*>(table.table())) {
    target.visible = stored->DmlTargetFilter("_t").value_or("TRUE");
  }
  for (int i = 0; i < table.column_list_size(); ++i) {
    const auto& column = table.column_list(i);
    if (!DuckDbType(column.type(), scope.context.timestamp_precision) ||
        !OnlyCollations(column.type_annotation_map())) {
      return Unsupported(scope, "column type " + column.type()->DebugString());
    }
    const std::string name =
        QuoteIdentifier(table.table()->GetColumn(table.column_index_list(i))->Name());
    target.names.emplace(column.column_id(), name);
    target.columns.emplace(column.column_id(), StoredColumn("_t." + name, column.type(),
                                                            scope.context.timestamp_precision));
    target.column_types.emplace(column.column_id(), column.type());
    target.fields.emplace(column.column_id(),
                          ColumnField(table.table(), table.column_index_list(i)));
  }
  return target;
}

// Correlated subqueries see the target row through the outer columns.
Scope DmlScope(const Scope& scope, const Target& target) {
  Scope dml = scope;
  dml.outer.insert(target.columns.begin(), target.columns.end());
  return dml;
}

// The value `value` writes to the column `field`, or to a field of it; see WrittenValue.
std::optional<std::string> DmlValue(const googlesql::ResolvedDMLValue& value,
                                    const FieldSchema* field, const Scope& scope,
                                    const Columns& columns, bool assignment = false) {
  if (value.value()->Is<googlesql::ResolvedDMLDefault>()) {
    return "DEFAULT";
  }
  std::optional<std::string> sql = Expression(*value.value(), scope, columns);
  if (!sql || field == nullptr) {
    return sql;
  }
  return WrittenValue(scope.context.functions, *sql, value.value()->type(), *field, assignment);
}

// The assignments below one column or struct field: either its new value, or the fields of it
// that are assigned, by field index.
struct UpdateNode {
  std::optional<std::string> value;
  std::map<int, UpdateNode> fields;
};

// The new value of a struct `original` of `type` whose fields `node` assigns: the struct rebuilt
// from its assigned and original fields. Setting a field of a NULL struct is an error.
std::optional<std::string> UpdatedStruct(const std::string& original, const googlesql::Type* type,
                                         const UpdateNode& node, TimestampPrecision precision) {
  if (node.value) {
    return node.value;
  }
  const auto sql_type = DuckDbType(type, precision);
  if (!sql_type) {
    return std::nullopt;
  }
  std::vector<std::string> fields;
  for (int i = 0; i < type->AsStruct()->num_fields(); ++i) {
    const auto& field = type->AsStruct()->field(i);
    std::string value = "struct_extract_at(" + original + ", " + std::to_string(i + 1) + ")";
    if (const auto child = node.fields.find(i); child != node.fields.end()) {
      const auto sql = UpdatedStruct(value, field.type, child->second, precision);
      if (!sql) {
        return std::nullopt;
      }
      value = *sql;
    }
    fields.push_back(QuoteIdentifier(field.name) + " := " + value);
  }
  return "CASE WHEN " + original + " IS NULL THEN error(" +
         QuoteLiteral("Cannot set field of NULL " + type->TypeName(googlesql::PRODUCT_EXTERNAL)) +
         ") ELSE CAST(struct_pack(" + Join(fields, ", ") + ") AS " + *sql_type + ") END";
}

// SET assignments of whole columns and struct fields. Array elements and nested DML are not.
std::optional<std::string> UpdateItems(
    const std::vector<std::unique_ptr<const googlesql::ResolvedUpdateItem>>& items,
    const Target& target, const Scope& scope, const Columns& columns) {
  // Assignments by column ID, in the order the columns are first assigned.
  std::vector<int> order;
  std::map<int, UpdateNode> nodes;
  for (const auto& item : items) {
    // GoogleSQL resolves these forms, but BigQuery rejects them. Keep the rejection
    // explicit rather than treating reference implementation support as BigQuery support.
    if (!item->update_item_element_list().empty()) {
      return Unsupported(scope, "array element assignment in UPDATE ... SET");
    }
    if (!item->update_list().empty()) {
      return Unsupported(scope, "nested UPDATE");
    }
    if (item->set_value() == nullptr || item->element_column() != nullptr ||
        !item->delete_list().empty() || !item->insert_list().empty()) {
      return Unsupported(scope, "nested INSERT or DELETE");
    }
    std::vector<int> path;
    const googlesql::ResolvedExpr* target_expr = item->target();
    while (target_expr->Is<googlesql::ResolvedGetStructField>()) {
      const auto* get = target_expr->GetAs<googlesql::ResolvedGetStructField>();
      path.insert(path.begin(), get->field_idx());
      target_expr = get->expr();
    }
    if (!target_expr->Is<googlesql::ResolvedColumnRef>()) {
      return Unsupported(scope, "UPDATE target");
    }
    const int id = target_expr->GetAs<googlesql::ResolvedColumnRef>()->column().column_id();
    if (!target.names.contains(id) || !target.columns.contains(id)) {
      return Unsupported(scope, "UPDATE target");
    }
    if (!path.empty() && item->set_value()->value()->Is<googlesql::ResolvedDMLDefault>()) {
      throw std::invalid_argument("SET a struct field to DEFAULT is not supported in UPDATE.");
    }
    // A field assignment uses that field's rounding mode and scale, rather than its column's.
    const FieldSchema* written = target.fields.at(id);
    for (const int index : path) {
      if (written != nullptr) {
        written = &written->fields.at(index);
      }
    }
    const auto value = DmlValue(*item->set_value(), written, scope, columns, true);
    if (!value) {
      return std::nullopt;
    }
    if (!nodes.contains(id)) {
      order.push_back(id);
    }
    UpdateNode* node = &nodes[id];
    for (const int field : path) {
      // Descending also creates missing nodes; this is not a numeric reduction.
      // cppcheck-suppress useStlAlgorithm
      node = &node->fields[field];
    }
    node->value = *value;
  }
  std::vector<std::string> assignments;
  for (const int id : order) {
    const auto value = UpdatedStruct(target.columns.at(id), target.column_types.at(id),
                                     nodes.at(id), scope.context.timestamp_precision);
    if (!value) {
      return std::nullopt;
    }
    assignments.push_back(target.names.at(id) + " = " + *value);
  }
  if (assignments.empty()) {
    return Unsupported(scope, "UPDATE without assignments");
  }
  return Join(assignments, ", ");
}

// Materialize the source once so the cardinality check and the write see the same
// rows, including when the source contains volatile expressions. The scalar guard
// raises inside the DML statement, so DuckDB rolls back the entire write.
std::string CheckedDmlSource(const std::string& source, const Target& target,
                             const std::string& condition, const std::string& affected = "TRUE") {
  return "WITH _bq_source AS MATERIALIZED (" + source +
         ") SELECT * FROM _bq_source WHERE (SELECT CASE WHEN EXISTS (SELECT 1 FROM " +
         target.table + " AS _t WHERE (SELECT count(*) FROM _bq_source AS q WHERE " + condition +
         ") > 1 AND EXISTS (SELECT 1 FROM _bq_source AS q WHERE (" + condition + ") AND (" +
         affected +
         "))) THEN error('UPDATE/MERGE must match at most one source row for each target row') "
         "ELSE TRUE END)";
}

}  // namespace

std::optional<std::string> Insert(const googlesql::ResolvedInsertStmt& insert, const Scope& scope) {
  const auto* table = insert.table_scan();
  if (insert.insert_mode() != googlesql::ResolvedInsertStmt::OR_ERROR ||
      insert.assert_rows_modified() != nullptr || insert.returning() != nullptr ||
      insert.on_conflict_clause() != nullptr || insert.query_parameter_list_size() != 0 ||
      insert.generated_column_expr_list_size() != 0 ||
      insert.timestamp_version_column() != nullptr || insert.temporal_at() != nullptr ||
      !table->hint_list().empty() || table->for_system_time_expr() != nullptr ||
      table->table()->IsValueTable() ||
      table->column_list_size() != table->column_index_list_size()) {
    return Unsupported(scope,
                       "INSERT with OR IGNORE/REPLACE/UPDATE, ASSERT_ROWS_MODIFIED, THEN RETURN, "
                       "ON CONFLICT or generated columns");
  }
  if (!WritableDmlTable(table->table(), scope)) {
    return std::nullopt;
  }
  // The inserted columns are the table scan's columns; name them by the table's own columns.
  std::map<int, std::string> table_columns;
  std::map<int, const FieldSchema*> table_fields;
  for (int i = 0; i < table->column_list_size(); ++i) {
    table_columns.emplace(
        table->column_list(i).column_id(),
        QuoteIdentifier(table->table()->GetColumn(table->column_index_list(i))->Name()));
    table_fields.emplace(table->column_list(i).column_id(),
                         ColumnField(table->table(), table->column_index_list(i)));
  }
  std::vector<std::string> names;
  // The field of each inserted column, in order.
  std::vector<const FieldSchema*> fields;
  for (const auto& column : insert.insert_column_list()) {
    const auto name = table_columns.find(column.column_id());
    if (name == table_columns.end() ||
        !DuckDbType(column.type(), scope.context.timestamp_precision) ||
        !OnlyCollations(column.type_annotation_map())) {
      return std::nullopt;
    }
    names.push_back(name->second);
    fields.push_back(table_fields.at(column.column_id()));
  }
  std::string const sql = "INSERT INTO " + QuoteIdentifierPath(table->table()->FullName()) + " (" +
                          Join(names, ", ") + ") ";
  if (insert.query() != nullptr) {
    const auto relation = Scan(*insert.query(), scope);
    if (!relation) {
      return std::nullopt;
    }
    std::vector<std::string> projections;
    for (std::size_t i = 0; i < insert.query_output_column_list().size(); ++i) {
      const auto& output = insert.query_output_column_list().at(i);
      const auto column = relation->columns.find(output.column_id());
      if (column == relation->columns.end() || i >= fields.size()) {
        return std::nullopt;
      }
      const auto value =
          fields.at(i) == nullptr
              ? column->second
              : WrittenValue(scope.context.functions, column->second, output.type(), *fields.at(i));
      if (!value) {
        return std::nullopt;
      }
      projections.push_back(*value);
    }
    return sql + "SELECT " + Join(projections, ", ") + relation->From();
  }
  if (insert.row_list_size() == 0) {
    return std::nullopt;
  }
  std::vector<std::string> rows;
  for (const auto& row : insert.row_list()) {
    std::vector<std::string> values;
    for (int i = 0; i < row->value_list_size(); ++i) {
      if (std::cmp_greater_equal(i, fields.size())) {
        return std::nullopt;
      }
      const auto value = DmlValue(*row->value_list(i), fields.at(i), scope, {});
      if (!value) {
        return std::nullopt;
      }
      values.push_back(*value);
    }
    rows.push_back("(" + Join(values, ", ") + ")");
  }
  return sql + "VALUES " + Join(rows, ", ");
}

std::optional<std::string> Update(const googlesql::ResolvedUpdateStmt& update, const Scope& scope) {
  if (update.assert_rows_modified() != nullptr || update.returning() != nullptr ||
      update.array_offset_column() != nullptr || update.generated_column_expr_list_size() != 0 ||
      update.timestamp_version_column() != nullptr || update.temporal_at() != nullptr) {
    return Unsupported(scope, "UPDATE with ASSERT_ROWS_MODIFIED, THEN RETURN or generated columns");
  }
  const auto target = DmlTarget(*update.table_scan(), scope);
  if (!target) {
    return std::nullopt;
  }
  const Scope dml = DmlScope(scope, *target);
  Columns columns = target->columns;
  std::string from;
  std::string source_sql;
  if (update.from_scan() != nullptr) {
    const auto relation = Scan(*update.from_scan(), dml);
    if (!relation) {
      return std::nullopt;
    }
    columns.insert(relation->columns.begin(), relation->columns.end());
    from = relation->From();
    source_sql = relation->sql;
  }
  const auto assignments = UpdateItems(update.update_item_list(), *target, dml, columns);
  if (!assignments) {
    return std::nullopt;
  }
  std::string condition = "TRUE";
  if (update.where_expr() != nullptr) {
    const auto where = Expression(*update.where_expr(), dml, columns);
    if (!where) {
      return std::nullopt;
    }
    condition = *where;
  }
  condition = "(" + condition + ") AND (" + target->visible + ")";
  if (update.from_scan() != nullptr) {
    from = " FROM (" + CheckedDmlSource(source_sql, *target, condition) + ") AS q";
  }
  std::string sql =
      "UPDATE " + target->table + " AS _t SET " + *assignments + from + " WHERE " + condition;
  return sql;
}

std::optional<std::string> Delete(const googlesql::ResolvedDeleteStmt& del, const Scope& scope) {
  if (del.assert_rows_modified() != nullptr || del.returning() != nullptr ||
      del.array_offset_column() != nullptr || del.timestamp_version_column() != nullptr ||
      del.using_scan() != nullptr) {
    return Unsupported(scope, "DELETE with ASSERT_ROWS_MODIFIED, THEN RETURN or USING");
  }
  const auto target = DmlTarget(*del.table_scan(), scope);
  if (!target) {
    return std::nullopt;
  }
  std::string sql = "DELETE FROM " + target->table + " AS _t WHERE (" + target->visible + ")";
  if (del.where_expr() != nullptr) {
    const auto where = Expression(*del.where_expr(), DmlScope(scope, *target), target->columns);
    if (!where) {
      return std::nullopt;
    }
    sql += " AND (" + *where + ")";
  }
  return sql;
}

std::optional<std::string> Truncate(const googlesql::ResolvedTruncateStmt& truncate,
                                    const Scope& scope) {
  // Partition filters cannot be preserved: partitioning is not represented in DuckDB.
  if (truncate.where_expr() != nullptr) {
    return Unsupported(scope, "TRUNCATE TABLE with WHERE");
  }
  const auto target = DmlTarget(*truncate.table_scan(), scope, /*truncates=*/true);
  if (!target) {
    return std::nullopt;
  }
  return "TRUNCATE TABLE " + target->table;
}

namespace {

std::optional<std::string> MergeClause(const googlesql::ResolvedMergeWhen& when,
                                       const Target& target, const Scope& scope,
                                       const Columns& columns) {
  std::string sql;
  switch (when.match_type()) {
    case googlesql::ResolvedMergeWhen::MATCHED:
      sql = "WHEN MATCHED";
      break;
    case googlesql::ResolvedMergeWhen::NOT_MATCHED_BY_TARGET:
      sql = "WHEN NOT MATCHED BY TARGET";
      break;
    case googlesql::ResolvedMergeWhen::NOT_MATCHED_BY_SOURCE:
      sql = "WHEN NOT MATCHED BY SOURCE";
      break;
    default:
      return Unsupported(scope, "MERGE match type");
  }
  // An invisible retained target must not be selected by NOT MATCHED BY SOURCE either.
  if (when.match_type() == googlesql::ResolvedMergeWhen::NOT_MATCHED_BY_SOURCE) {
    sql += " AND (" + target.visible + ")";
  }
  if (when.match_expr() != nullptr) {
    const auto condition = Expression(*when.match_expr(), scope, columns);
    if (!condition) {
      return std::nullopt;
    }
    sql += " AND " + *condition;
  }
  switch (when.action_type()) {
    case googlesql::ResolvedMergeWhen::DELETE:
      return sql + " THEN DELETE";
    case googlesql::ResolvedMergeWhen::UPDATE: {
      const auto assignments = UpdateItems(when.update_item_list(), target, scope, columns);
      if (!assignments) {
        return std::nullopt;
      }
      return sql + " THEN UPDATE SET " + *assignments;
    }
    case googlesql::ResolvedMergeWhen::INSERT: {
      if (when.insert_row() == nullptr ||
          when.insert_row()->value_list_size() != when.insert_column_list_size()) {
        return Unsupported(scope, "MERGE INSERT");
      }
      std::vector<std::string> names;
      std::vector<std::string> values;
      for (int i = 0; i < when.insert_column_list_size(); ++i) {
        const auto name = target.names.find(when.insert_column_list(i).column_id());
        if (name == target.names.end()) {
          return Unsupported(scope, "MERGE INSERT column");
        }
        const auto value =
            DmlValue(*when.insert_row()->value_list(i),
                     target.fields.at(when.insert_column_list(i).column_id()), scope, columns);
        if (!value) {
          return std::nullopt;
        }
        names.push_back(name->second);
        values.push_back(*value);
      }
      return sql + " THEN INSERT (" + Join(names, ", ") + ") VALUES (" + Join(values, ", ") + ")";
    }
    default:
      return Unsupported(scope, "MERGE action");
  }
}

}  // namespace

std::optional<std::string> Merge(const googlesql::ResolvedMergeStmt& merge, const Scope& scope) {
  const auto target = DmlTarget(*merge.table_scan(), scope);
  if (!target) {
    return std::nullopt;
  }
  const Scope dml = DmlScope(scope, *target);
  const auto source = Scan(*merge.from_scan(), dml);
  if (!source) {
    return std::nullopt;
  }
  Columns columns = target->columns;
  columns.insert(source->columns.begin(), source->columns.end());
  const auto condition = Expression(*merge.merge_expr(), dml, columns);
  if (!condition) {
    return std::nullopt;
  }
  std::vector<std::string> clauses;
  for (const auto& when : merge.when_clause_list()) {
    const auto clause = MergeClause(*when, *target, dml, columns);
    if (!clause) {
      return std::nullopt;
    }
    clauses.push_back(*clause);
  }
  std::vector<std::string> affected;
  bool has_matched_update = false;
  for (const auto& when : merge.when_clause_list()) {
    if (when->match_type() != googlesql::ResolvedMergeWhen::MATCHED) {
      continue;
    }
    has_matched_update |= when->action_type() == googlesql::ResolvedMergeWhen::UPDATE;
    const auto predicate = when->match_expr() == nullptr
                               ? std::optional<std::string>("TRUE")
                               : Expression(*when->match_expr(), dml, columns);
    if (!predicate) {
      return std::nullopt;
    }
    affected.push_back("(" + *predicate + ")");
  }
  std::string source_sql = source->sql;
  std::string merge_condition = "(" + *condition + ") AND (" + target->visible + ")";
  if (has_matched_update) {
    source_sql = CheckedDmlSource(source_sql, *target, merge_condition, Join(affected, " OR "));
  } else if (!affected.empty()) {
    // BigQuery permits duplicate matches when no matched clause updates. DuckDB v2 rejects
    // duplicate deletes too: retain one source per target value, preferring a deleting match.
    // Keep every unmatched source for INSERT, and match against the original target snapshot.
    // Whole rows also cover identical target rows without relying on an unshadowed rowid.
    Target matched_target = *target;
    for (const auto& [id, name] : target->names) {
      matched_target.columns.at(id) = StoredColumn(
          "_t._bq_row." + name, target->column_types.at(id), scope.context.timestamp_precision);
    }
    const Scope matched_scope = DmlScope(scope, matched_target);
    Columns matched_columns = matched_target.columns;
    matched_columns.insert(source->columns.begin(), source->columns.end());
    const auto matched_condition = Expression(*merge.merge_expr(), matched_scope, matched_columns);
    if (!matched_condition) {
      return std::nullopt;
    }
    std::vector<std::string> snapshot_fields;
    std::vector<std::string> target_fields;
    for (int i = 0; i < merge.table_scan()->table()->NumColumns(); ++i) {
      const std::string name = QuoteIdentifier(merge.table_scan()->table()->GetColumn(i)->Name());
      snapshot_fields.emplace_back(name).append(" := _t.").append(name);
      target_fields.emplace_back(name).append(" := _t.").append(name);
    }
    std::vector<std::string> deletes;
    std::vector<std::string> unmatched_clauses;
    for (int i = 0; i < merge.when_clause_list_size(); ++i) {
      const auto& when = merge.when_clause_list(i);
      if (when->match_type() != googlesql::ResolvedMergeWhen::MATCHED) {
        unmatched_clauses.push_back(clauses.at(i));
        continue;
      }
      const auto predicate = when->match_expr() == nullptr
                                 ? std::optional<std::string>("TRUE")
                                 : Expression(*when->match_expr(), matched_scope, matched_columns);
      if (!predicate) {
        return std::nullopt;
      }
      deletes.push_back("(" + *predicate + ")");
    }
    source_sql = "WITH _source AS MATERIALIZED (" + source_sql +
                 ") SELECT * EXCLUDE (_bq_rank) FROM (SELECT *, row_number() OVER (PARTITION BY "
                 "_bq_target ORDER BY _bq_delete DESC NULLS LAST) AS _bq_rank FROM (SELECT q.*, "
                 "CASE WHEN _t._bq_present THEN _t._bq_row END AS _bq_target, (" +
                 Join(deletes, " OR ") +
                 ") AS _bq_delete FROM _source AS q LEFT JOIN "
                 "(SELECT struct_pack(" +
                 Join(snapshot_fields, ", ") + ") AS _bq_row, TRUE AS _bq_present FROM " +
                 target->table + " AS _t WHERE " + target->visible + ") AS _t ON " +
                 *matched_condition + ")) WHERE _bq_target IS NULL OR _bq_rank = 1";
    merge_condition =
        "q._bq_target IS NOT NULL AND q._bq_target IS NOT DISTINCT FROM "
        "struct_pack(" +
        Join(target_fields, ", ") + ")";
    clauses = {"WHEN MATCHED AND q._bq_delete THEN DELETE"};
    clauses.insert(clauses.end(), unmatched_clauses.begin(), unmatched_clauses.end());
  }
  return "MERGE INTO " + target->table + " AS _t USING (" + source_sql + ") AS q ON " +
         merge_condition + " " + Join(clauses, " ");
}

}  // namespace bigquery_emulator_duckdb::translator
