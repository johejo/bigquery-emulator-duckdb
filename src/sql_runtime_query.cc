#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "googlesql/parser/parse_tree.h"
#include "googlesql/parser/parser.h"
#include "googlesql/public/analyzer.h"
#include "googlesql/public/analyzer_options.h"
#include "googlesql/public/error_helpers.h"
#include "googlesql/public/multi_catalog.h"
#include "googlesql/public/parse_location.h"
#include "googlesql/public/simple_catalog.h"
#include "googlesql/public/strings.h"
#include "googlesql/public/type.h"
#include "googlesql/public/value.h"
#include "googlesql/scripting/script_segment.h"
#include "googlesql/scripting/type_aliases.h"
#include "src/analyzer.h"
#include "src/api_error.h"
#include "src/backend.h"
#include "src/backend_error.h"
#include "src/builtin_function_options.h"
#include "src/change_data_capture.h"
#include "src/column_default.h"
#include "src/ddl_write.h"
#include "src/default_dataset.h"
#include "src/duckdb_catalog.h"
#include "src/duckdb_sql.h"
#include "src/duckdb_table_source.h"
#include "src/expiration_mutex.h"
#include "src/field_schema.h"
#include "src/language_options.h"
#include "src/location.h"
#include "src/multi_catalog.h"
#include "src/partition_policy_history.h"
#include "src/project.h"
#include "src/query_parameters.h"
#include "src/references.h"
#include "src/result_value.h"
#include "src/routine_catalog.h"
#include "src/schema_sql.h"
#include "src/script.h"
#include "src/sql_runtime.h"
#include "src/statement_resources.h"
#include "src/storage_snapshot.h"
#include "src/table_comments.h"
#include "src/table_metadata.h"
#include "src/table_source.h"
#include "src/timestamp_precision.h"
#include "src/translated_statement.h"
#include "src/translator.h"
#include "src/translator/literal.h"
#include "src/type_mapping.h"

namespace bigquery_emulator_duckdb {
namespace {

// `translation` with its table still denying time travel, when it replaces a table that has or
// had row access policies, as BigQuery answers; nothing when that changes nothing.
std::optional<TranslatedStatement> KeepPolicyHistory(Backend& backend,
                                                     const TranslatedStatement& translation) {
  if (!translation.replaces || !translation.table.has_value() || translation.table->temporary) {
    return std::nullopt;
  }
  const auto comment = RelationComment(backend, RelationType::kTable, translation.table->table);
  if (!comment.has_value()) {
    return std::nullopt;
  }
  const TableMetadata replaced = CommentMetadata(*comment);
  if (!replaced.had_row_access_policies && replaced.row_access_policies.empty()) {
    return std::nullopt;
  }
  TranslatedStatement kept = translation;
  if (kept.table.has_value()) {
    kept.table->metadata.had_row_access_policies = true;
  }
  return kept;
}

void RoutineError(const TranslatedStatement& translation, const BackendError& error) {
  const std::optional<RoutineReference>& routine = translation.ddl_target_routine;
  if (!routine.has_value()) {
    return;
  }
  const std::string name =
      routine->project_id + ":" + routine->dataset_id + "." + routine->routine_id;
  const std::string_view message = error.what();
  if (message.find("Schema with name") != std::string_view::npos) {
    throw ApiError::NotFound("Not found: Dataset " + routine->project_id + ":" +
                             routine->dataset_id);
  }
  if (message.find("already exists") != std::string_view::npos) {
    throw ApiError::Duplicate("Already Exists: Function " + name);
  }
  if (message.find("does not exist") != std::string_view::npos) {
    throw ApiError::NotFound("Not found: Function " + name);
  }
}

// Checks stored definitions in their own context, without the job's defaults or local objects.
void CheckDefinitions(const TranslatedStatement& translation, RoutineCatalog& catalog) {
  if (translation.routine) {
    if (const absl::Status status = catalog.CheckRoutine(translation.routine->routine);
        !status.ok()) {
      throw ApiError::InvalidQuery(std::string(status.message()));
    }
  }
  if (translation.view) {
    if (const absl::Status status =
            catalog.CheckView(translation.view->table, translation.view->query);
        !status.ok()) {
      throw ApiError::InvalidQuery(std::string(status.message()));
    }
  }
}

const googlesql::Type* ParameterType(const FieldSchema& field,
                                     googlesql::TypeFactory& type_factory) {
  absl::StatusOr<const googlesql::Type*> type = GoogleSqlType(field, &type_factory);
  if (!type.ok()) {
    throw ApiError::InvalidQuery(std::string(type.status().message()));
  }
  return *type;
}

// Types whose values the backend writes the same way on the wire, so that a column DuckDB
// computed as one of them can be reported as another: all numbers are decimal strings, and
// these textual types are plain strings.
bool SameWireEncoding(FieldType a, FieldType b) {
  static const auto* const kGroups = new std::vector<std::set<FieldType>>{
      {FieldType::kInteger, FieldType::kFloat, FieldType::kNumeric, FieldType::kBigNumeric},
      {FieldType::kString, FieldType::kJson, FieldType::kGeography},
  };
  if (a == b) {
    return true;
  }
  return std::ranges::any_of(*kGroups, [&](const std::set<FieldType>& group) {
    return group.contains(a) && group.contains(b);
  });
}

// Takes the column names, and the types where it can, from the schema the analyzer resolved,
// which follows BigQuery's typing rules (SUM of INT64 is INT64, an unnamed column is f0_), over
// the one DuckDB reports. The rows are still encoded after DuckDB's types, so a type that
// would change their encoding (DATETIME for a TIMESTAMP, say) is left as DuckDB has it.
std::vector<FieldSchema> ReconcileSchema(std::vector<FieldSchema> duckdb_schema,
                                         const std::vector<FieldSchema>& resolved_schema) {
  if (duckdb_schema.size() != resolved_schema.size()) {
    return duckdb_schema;
  }
  for (size_t i = 0; i < duckdb_schema.size(); ++i) {
    FieldSchema& field = duckdb_schema.at(i);
    const FieldSchema& resolved = resolved_schema.at(i);
    field.name = resolved.name;
    field.collation = resolved.collation;
    if (field.mode != resolved.mode) {
      continue;
    }
    if (field.type == FieldType::kRecord && resolved.type == FieldType::kRecord) {
      field.fields = ReconcileSchema(std::move(field.fields), resolved.fields);
    } else if (SameWireEncoding(field.type, resolved.type)) {
      field.type = resolved.type;
    }
  }
  return duckdb_schema;
}

// A query without a destination table returns each duplicate column after the first renamed:
// SELECT 1 AS a, 2 AS a returns a and a_1.
// third_party/bigquery_docs/reference/standard-sql/query-syntax.md
// BigQuery renames the second of two columns whose names differ at most in case, keeping its
// spelling, as `A_1` for `SELECT 1 AS a, 2 AS A`. The names it takes for a name repeated more than
// twice or a renamed column that would collide with another are not documented, so those are
// unsupported.
std::vector<FieldSchema> UniqueResultNames(std::vector<FieldSchema> schema) {
  const auto folded = [](std::string name) {
    std::ranges::transform(name, name.begin(), [](unsigned char c) { return std::tolower(c); });
    return name;
  };
  std::map<std::string, std::vector<size_t>> columns;
  for (size_t i = 0; i < schema.size(); ++i) {
    columns[folded(schema.at(i).name)].push_back(i);
  }
  for (const auto& [name, indexes] : columns) {
    // Only GoogleSQL can return anonymous value-table fields; keep their empty names.
    if (name.empty() || indexes.size() == 1) {
      continue;
    }
    FieldSchema& duplicate = schema.at(indexes.at(1));
    if (indexes.size() > 2 || columns.contains(name + "_1")) {
      throw ApiError::UnsupportedQuery("these duplicate column names in a query result: " +
                                       duplicate.name);
    }
    duplicate.name += "_1";
  }
  return schema;
}

// The script that `query` is, or null when it is a single statement, whose `writes` it sets.
// BigQuery parses every query as a script, so a query that does not parse as one fails
// with the script parser's error, as the analyzer reports a statement's, rather than with the
// error of a single statement it is not.
std::unique_ptr<googlesql::ParserOutput> ParseScript(const std::string& query,
                                                     StatementWrites& writes) {
  std::unique_ptr<googlesql::ParserOutput> output;
  if (const absl::Status status =
          googlesql::ParseScript(query, googlesql::ParserOptions(GoogleSqlLanguageOptions()),
                                 {.mode = googlesql::ERROR_MESSAGE_MULTI_LINE_WITH_CARET}, &output);
      !status.ok()) {
    throw std::runtime_error(status.ToString());
  }
  // A TEMP function needs a job-local catalog even when it is the only statement, and EXECUTE
  // IMMEDIATE and CALL, which GoogleSQL parses as SQL statements, run as scripts.
  const auto& statements = output->script()->statement_list();
  writes =
      statements.size() == 1 ? StatementWritesOf(*statements.at(0)) : StatementWrites::kCatalog;
  if (statements.size() == 1 && statements.at(0)->IsSqlStatement() &&
      statements.at(0)->node_kind() != googlesql::AST_EXECUTE_IMMEDIATE_STATEMENT &&
      statements.at(0)->node_kind() != googlesql::AST_CALL_STATEMENT) {
    const auto* create = statements.at(0)->GetAsOrNull<googlesql::ASTCreateFunctionStatement>();
    if (create == nullptr || !create->is_temp()) {
      return nullptr;
    }
  }
  return statements.empty() ? nullptr : std::move(output);
}

// Isolate a statement while keeping its line and column within the script for errors.
std::string DryRunStatementSql(const std::string& sql, const googlesql::ASTStatement& statement) {
  const auto& range = statement.location();
  const int start = range.start().GetByteOffset();
  const auto end = static_cast<size_t>(range.end().GetByteOffset());
  std::string result = sql.substr(0, end);
  std::replace_if(
      result.begin(), result.begin() + start,
      [](char c) { return c != '\n' && c != '\r' && c != '\t'; }, ' ');
  return result;
}

size_t CountPositionalParameters(const googlesql::ASTNode& node) {
  std::vector<const googlesql::ASTNode*> parameters;
  node.GetDescendantsWithKinds({googlesql::AST_PARAMETER_EXPR}, &parameters);
  return static_cast<size_t>(
      std::ranges::count_if(parameters, [](const googlesql::ASTNode* parameter) {
        return parameter->GetAsOrDie<googlesql::ASTParameterExpr>()->name() == nullptr;
      }));
}

bool StopsDryRunBefore(const googlesql::ASTStatement& statement) {
  if (statement.Is<googlesql::ASTIfStatement>() || statement.Is<googlesql::ASTForInStatement>()) {
    return true;
  }
  // GoogleSQL also represents LOOP as an ASTWhileStatement, without a condition.
  const auto* loop = statement.GetAsOrNull<googlesql::ASTWhileStatement>();
  return loop != nullptr && loop->condition() != nullptr;
}

// TEMP declarations followed by one SELECT are a SELECT job; other statement lists are SCRIPT.
std::string ScriptStatementType(const googlesql::ParserOutput& script) {
  const auto& statements = script.script()->statement_list();
  if (statements.size() == 1 && statements.at(0)->node_kind() == googlesql::AST_CALL_STATEMENT) {
    return "CALL";
  }
  if (statements.size() == 1 &&
      statements.at(0)->node_kind() == googlesql::AST_CREATE_FUNCTION_STATEMENT) {
    return "CREATE_FUNCTION";
  }
  if (statements.empty() || statements.back()->node_kind() != googlesql::AST_QUERY_STATEMENT) {
    return kScriptStatementType;
  }
  const bool query =
      std::all_of(statements.begin(), statements.end() - 1, [](const auto* statement) {
        const auto* create =
            statement->template GetAsOrNull<googlesql::ASTCreateFunctionStatement>();
        return create != nullptr && create->is_temp();
      });
  return query ? "SELECT" : kScriptStatementType;
}

// A field of a Storage Read projection, with only the selected fields of a RECORD.
struct Projection {
  FieldSchema field;
  bool whole = false;
  std::vector<Projection> children;
};

// The fields selected_fields names, in the table's field order, including inside RECORDs.
std::vector<Projection> Select(const std::vector<FieldSchema>& schema,
                               const std::vector<std::string>& paths) {
  std::vector<Projection> result;
  std::vector<bool> matched(paths.size(), false);
  for (const auto& field : schema) {
    bool whole = paths.empty();
    std::vector<std::string> children;
    for (size_t j = 0; j < paths.size(); ++j) {
      const auto dot = paths.at(j).find('.');
      if (ToLowerAscii(paths.at(j).substr(0, dot)) == ToLowerAscii(field.name)) {
        matched.at(j) = true;
        if (dot == std::string::npos) {
          whole = true;
        } else {
          children.push_back(paths.at(j).substr(dot + 1));
        }
      }
    }
    if (!whole && children.empty()) {
      continue;
    }
    Projection projection{.field = field, .whole = whole, .children = {}};
    if (!children.empty() && field.type != FieldType::kRecord) {
      throw ApiError::Invalid("Cannot select a nested field of " + field.name);
    }
    if (field.type == FieldType::kRecord) {
      if (whole && !children.empty()) {
        (void)Select(field.fields, children);
      }
      projection.children = Select(field.fields, whole ? std::vector<std::string>{} : children);
      projection.field.fields.clear();
      for (const auto& child : projection.children) {
        projection.field.fields.push_back(child.field);
      }
    }
    result.push_back(std::move(projection));
  }
  for (size_t j = 0; j < paths.size(); ++j) {
    if (!matched.at(j)) {
      throw ApiError::Invalid("Unknown selected field: " + paths.at(j));
    }
  }
  return result;
}

// The GoogleSQL expression of `projection` of `value`. A NULL RECORD stays NULL, and the
// elements of a REPEATED one keep their order.
std::string ProjectionSql(const Projection& projection, const std::string& value, int depth) {
  if (projection.whole) {
    return value;
  }
  const auto fields = [&](const std::string& record) {
    std::vector<std::string> items;
    for (const auto& child : projection.children) {
      const std::string name = googlesql::ToIdentifierLiteral(child.field.name);
      std::string path = record;
      path += "." + name;
      std::string item = ProjectionSql(child, path, depth + 1);
      item += " AS " + name;
      items.push_back(std::move(item));
    }
    return absl::StrJoin(items, ", ");
  };
  if (projection.field.mode == FieldMode::kRepeated) {
    const std::string element = "_bq_element_" + std::to_string(depth);
    const std::string offset = "_bq_offset_" + std::to_string(depth);
    return "ARRAY(SELECT AS STRUCT " + fields(element) + " FROM UNNEST(" + value + ") AS " +
           element + " WITH OFFSET AS " + offset + " ORDER BY " + offset + ")";
  }
  return "IF(" + value + " IS NULL, NULL, STRUCT(" + fields(value) + "))";
}

}  // namespace

// Runs the statements of a script as parts of one job, in `location`.
class SqlRuntime::ScriptHostImpl : public ScriptHost {
 public:
  ScriptHostImpl(SqlRuntime& emulator, JobLocation& location)
      : emulator_(emulator), location_(location) {}

  Backend& backend() override { return emulator_.backend_; }
  [[nodiscard]] bool has_session_user() const override { return emulator_.has_session_user_; }
  [[nodiscard]] const ExcludedFunctionIds& excluded_function_ids() const override {
    return emulator_.excluded_function_ids_;
  }
  [[nodiscard]] FunctionDeclarations function_declarations() const override {
    return emulator_.declarations_;
  }
  [[nodiscard]] const function_catalog::Catalog& functions() const override {
    return emulator_.functions_;
  }
  StatementLock LockStatement(StatementWrites writes, bool expire) override {
    return emulator_.LockStatement(writes, expire);
  }
  std::unique_ptr<TableSource> NewTableSource(Backend* session, bool expire,
                                              bool policy_reads) override {
    return emulator_.NewTableSource(session, expire, &location_, policy_reads);
  }
  QueryResult RunStatement(const TranslatedStatement& translation,
                           const std::vector<std::string>& setup, bool null_arrays,
                           Backend* session) override {
    return emulator_.RunStatement(translation, setup, null_arrays, session, &location_);
  }

 private:
  SqlRuntime& emulator_;
  JobLocation& location_;
};

StatementLock SqlRuntime::LockStatement(StatementWrites writes, bool expire) {
  StatementLock lock;
  // A query only reads its snapshot, so queries run concurrently, and so does DML, which only
  // holds off expiration drops. Their drops, which wait for DML, run first: while DML holds the
  // lock, nothing it runs may expire tables, which translation and execution with a session do
  // not. Other statements change the catalog, and are serialized with catalog mutations and drops.
  if (writes == StatementWrites::kCatalog) {
    lock.catalog = expiration_mutex_.LockCatalog();
  }
  if (expire) {
    ExpireTables(backend_, expiration_mutex_, std::nullopt, &lock.catalog);
  }
  if (writes == StatementWrites::kRows) {
    lock.rows = expiration_mutex_.LockRowWrites();
  }
  return lock;
}

std::unique_ptr<TableSource> SqlRuntime::NewTableSource(
    Backend* session, bool expire, JobLocation* location, bool policy_reads,
    const ExpirationMutex::CatalogLock* catalog_lock) {
  Backend& backend = session != nullptr ? *session : backend_;
  if (expire) {
    ExpireTables(backend, expiration_mutex_, std::nullopt, catalog_lock);
  }
  // Only a caller-owned execution transaction can keep discovery, row-version resolution
  // and policy evaluation in one snapshot. Ordinary analysis is not such a boundary.
  const std::optional<int64_t> partition_cutoff = backend.InTransaction() && policy_reads
                                                      ? std::optional(OpenPolicySnapshot(backend))
                                                      : std::nullopt;
  return NewDuckDbTableSource(backend, project_ids_, location,
                              external_tables_ ? external_tables_(backend_) : nullptr,
                              partition_cutoff);
}

int64_t SqlRuntime::PolicyEvaluationMicros() { return absl::ToUnixMicros(absl::Now()); }

int64_t SqlRuntime::OpenPolicySnapshot(Backend& session) {
  if (!projects_.empty()) {
    std::vector<std::string> projects;
    std::ranges::transform(projects_, std::back_inserter(projects),
                           [](const Project& project) { return project.project_id; });
    try {
      session.Execute(OpenPartitionPolicySnapshotsStatement(projects));
    } catch (const BackendError& error) {
      throw ApiError::QueryFailure(error.what());
    }
  }
  return PolicyEvaluationMicros();
}

QueryResult SqlRuntime::ExecuteDuckDb(const std::string& sql) { return Execute(sql); }

QueryResult SqlRuntime::Execute(const std::string& sql, const std::vector<std::string>& setup,
                                bool null_arrays) {
  try {
    return backend_.Execute(sql, setup, null_arrays);
  } catch (const BackendError& error) {
    throw ApiError::QueryFailure(error.what());
  }
}

QueryResult SqlRuntime::Prepare(const std::string& sql, const std::vector<std::string>& setup) {
  try {
    return backend_.Prepare(sql, setup);
  } catch (const BackendError& error) {
    throw ApiError::QueryFailure(error.what());
  }
}

std::shared_ptr<const StorageSnapshot> SqlRuntime::ReadStorageTable(
    TableReference table, const std::vector<std::string>& selected_fields,
    const std::string& restriction, std::optional<int64_t> snapshot_micros) {
  table.project_id = ResolveProject(table.project_id);
  const TableInfo info = GetTable(table, false);
  table = info.reference;
  if (info.metadata.external_data) {
    throw ApiError::Unsupported("Storage Read of external tables");
  }
  if (info.view_query) {
    throw ApiError::Invalid("Storage Read does not support logical views");
  }
  // SELECT * preserves the table's field order and its stored modes and logical types.
  std::vector<std::string> columns;
  std::vector<FieldSchema> schema;
  for (const auto& projection : Select(info.schema, selected_fields)) {
    const std::string name = googlesql::ToIdentifierLiteral(projection.field.name);
    columns.push_back(ProjectionSql(projection, name, 0) + " AS " + name);
    schema.push_back(projection.field);
  }
  std::string query = "SELECT " +
                      (selected_fields.empty() ? std::string("*") : absl::StrJoin(columns, ", ")) +
                      " FROM " +
                      googlesql::ToIdentifierLiteral(table.project_id + "." + table.dataset_id +
                                                     "." + table.table_id);
  QueryParameters parameters;
  if (snapshot_micros) {
    query += " FOR SYSTEM_TIME AS OF @snapshot_time";
    const std::string timestamp = absl::FormatTime(
        absl::RFC3339_full, absl::FromUnixMicros(*snapshot_micros), absl::UTCTimeZone());
    const nlohmann::json parameter = {
        {"name", "snapshot_time"},
        {"parameterType", {{"type", "TIMESTAMP"}}},
        {"parameterValue", {{"value", timestamp}}},
    };
    parameters = QueryParameters::Parse(nlohmann::json::array({parameter}),
                                        functions_.timestamp_precision());
  }
  if (!restriction.empty()) {
    if (restriction.size() > size_t{1024} * 1024) {
      throw ApiError::Invalid("row_restriction exceeds 1 MB");
    }
    std::unique_ptr<googlesql::ParserOutput> parsed;
    const auto status = googlesql::ParseExpression(
        restriction, googlesql::ParserOptions(GoogleSqlLanguageOptions()), &parsed);
    if (!status.ok()) {
      throw ApiError::Invalid(std::string(status.message()));
    }
    std::vector<const googlesql::ASTNode*> nodes{parsed->expression()};
    while (!nodes.empty()) {
      const auto* node = nodes.back();
      nodes.pop_back();
      if (node->GetAsOrNull<googlesql::ASTExpressionSubquery>() != nullptr ||
          node->GetAsOrNull<googlesql::ASTQuery>() != nullptr) {
        throw ApiError::Invalid("Storage Read does not support subqueries in row_restriction");
      }
      if (node->GetAsOrNull<googlesql::ASTParameterExpr>() != nullptr) {
        throw ApiError::Invalid("Storage Read does not support parameters in row_restriction");
      }
      for (int i = 0; i < node->num_children(); ++i) {
        nodes.push_back(node->child(i));
      }
    }
    query += " WHERE (" + restriction + ")";
  }
  const TranslatedStatement translated =
      Translate(query, parameters, table.project_id, table.dataset_id);
  std::shared_ptr<const StorageSnapshot> snapshot;
  try {
    snapshot = backend_.ExecuteStorageRead(translated.sql, std::move(schema), translated.resources);
  } catch (const BackendError& error) {
    throw ApiError::QueryFailure(error.what());
  }
  const TableInfo after = GetTable(table, false);
  if (after.storage_id != info.storage_id ||
      SchemaToJson(after.schema) != SchemaToJson(info.schema)) {
    throw ApiError::Invalid("Table changed while creating the Storage Read snapshot");
  }
  return snapshot;
}

struct SqlRuntime::DryRunDeclarations {
  const QueryParameters& parameters;
  std::string_view sql = {};
  std::span<const googlesql::ASTVariableDeclaration* const> nodes;
  const googlesql::ASTExecuteImmediateStatement* dynamic = nullptr;

  void AddVariables(googlesql::SimpleCatalog& variables, googlesql::Catalog& catalog,
                    googlesql::TypeFactory& types, TimestampPrecision precision,
                    const AnalyzerSettings& settings) const {
    std::set<std::string> names;
    AnalyzerSettings declaration_settings = settings;
    declaration_settings.positional_parameters.clear();
    size_t next_parameter = 0;
    for (const auto* declaration : nodes) {
      const googlesql::Type* type = nullptr;
      if (declaration->type() != nullptr) {
        const auto resolved =
            AnalyzeScriptType(googlesql::ScriptSegment::FromASTNode(sql, declaration->type()),
                              catalog, types, precision, declaration_settings);
        if (!resolved.ok()) {
          throw ApiError::InvalidQuery(std::string(resolved.status().message()));
        }
        type = resolved->type;
      }
      if (const auto* value = declaration->default_value()) {
        const size_t count = CountPositionalParameters(*value);
        const auto binding = parameters.SlicePositional(next_parameter, count);
        next_parameter += count;
        declaration_settings.positional_parameters.clear();
        for (const auto& field : binding.positional_types()) {
          declaration_settings.positional_parameters.push_back(ParameterType(field, types));
        }
        const auto segment = googlesql::ScriptSegment::FromASTNode(sql, value);
        const auto analyzed =
            AnalyzeScriptExpression(segment.GetSegmentText(), &segment, type, catalog, types,
                                    precision, declaration_settings);
        if (!analyzed.ok()) {
          const auto error = googlesql::MaybeUpdateErrorFromPayload(
              {.mode = googlesql::ERROR_MESSAGE_ONE_LINE}, sql, analyzed.status());
          throw ApiError::InvalidQuery(std::string(error.message()));
        }
        type = analyzed->expression_type();
      }
      if (type == nullptr) {
        throw ApiError::InvalidQuery("DECLARE requires a type or a DEFAULT expression");
      }
      // Keep the variable's type in scope without evaluating its initializer.
      for (const auto* identifier : declaration->variable_list()->identifier_list()) {
        const auto name = identifier->GetAsString();
        if (!names.insert(ToUpperAscii(name)).second) {
          throw ApiError::InvalidQuery("Variable redeclaration: " + name);
        }
        std::unique_ptr<googlesql::SimpleConstant> constant;
        const auto status =
            googlesql::SimpleConstant::Create({name}, googlesql::Value::Null(type), &constant);
        if (!status.ok()) {
          throw ApiError::InvalidQuery(std::string(status.message()));
        }
        variables.AddOwnedConstant(std::move(constant));
      }
    }
    if (dynamic == nullptr || dynamic->into_clause() == nullptr) {
      return;
    }
    const googlesql::ParseLocationTranslator location(sql);
    for (const auto* identifier : dynamic->into_clause()->identifiers()->identifier_list()) {
      const auto name = identifier->GetAsString();
      if (!names.contains(ToUpperAscii(name))) {
        std::string message = "Undeclared variable: " + name;
        if (const auto position =
                location.GetLineAndColumnAfterTabExpansion(identifier->location().start());
            position.ok()) {
          message += std::format(" at [{}:{}]", position->first, position->second);
        }
        throw ApiError::InvalidQuery(message);
      }
    }
  }
};

TranslatedStatement SqlRuntime::Translate(
    const std::string& query, const QueryParameters& parameters, const std::string& default_project,
    const std::string& default_dataset, JobLocation* location,
    const googlesql::SystemVariableValuesMap* system_variables, bool stores_result, bool dry_run,
    Backend* session, const ExpirationMutex::CatalogLock* catalog_lock,
    const DryRunDeclarations* declarations) {
  Backend& backend = session != nullptr ? *session : backend_;
  AnalyzerSettings settings{
      .default_project = default_project,
      .default_dataset = default_dataset,
      .system_variables = system_variables,
      .distinct_aggregates_without_structs =
          functions_.restrictions().distinct_aggregates_without_structs,
      .distinct_aggregates_without_arrays =
          functions_.restrictions().distinct_aggregates_without_arrays,
      .restrict_struct_results = functions_.restrictions().restrict_struct_results,
      .cast_without_type_parameters = functions_.restrictions().cast_without_type_parameters,
      .restrict_pivot_aggregates = functions_.restrictions().restrict_pivot_aggregates,
      .literal_window_frame_offsets_only =
          functions_.restrictions().literal_window_frame_offsets_only,
  };
  googlesql::TypeFactory type_factory;
  for (const FieldSchema& field : parameters.named_types()) {
    settings.named_parameters.emplace_back(field.name, ParameterType(field, type_factory));
  }
  for (const FieldSchema& field : parameters.positional_types()) {
    settings.positional_parameters.push_back(ParameterType(field, type_factory));
  }
  const auto source = NewTableSource(session, session == nullptr, location,
                                     /*policy_reads=*/true, catalog_lock);
  RoutineCatalog catalog(*source, &type_factory, settings.default_project, settings.default_dataset,
                         functions_.timestamp_precision(), nullptr, excluded_function_ids_,
                         declarations_);
  std::optional<googlesql::SimpleCatalog> variables;
  std::unique_ptr<googlesql::MultiCatalog> scoped_catalog;
  if (declarations != nullptr) {
    variables.emplace("variables", &type_factory);
    const auto status = CreateMultiCatalog("script", {&*variables, &catalog}, &scoped_catalog);
    if (!status.ok()) {
      throw ApiError::InvalidQuery(std::string(status.message()));
    }
    declarations->AddVariables(*variables, *scoped_catalog, type_factory,
                               functions_.timestamp_precision(), settings);
  }
  const AnalyzerResult analyzed = AnalyzeGoogleSql(
      query, scoped_catalog ? *static_cast<googlesql::Catalog*>(scoped_catalog.get()) : catalog,
      type_factory, functions_.timestamp_precision(), settings);
  if (dry_run) {
    if (auto type = analyzed.CheckScriptDryRun(); type.has_value()) {
      TranslatedStatement checked;
      checked.statement_type = *std::move(type);
      return checked;
    }
  }
  std::string unsupported;
  std::optional<TranslatedStatement> translated = TranslateStatement(
      functions_, analyzed.statement(), parameters,
      DefaultDataset{
          .project = settings.default_project,
          .dataset = settings.default_dataset,
          .temporary = nullptr,
          .source = source.get(),
          .resources = std::make_shared<StatementResources>(
              dry_run ? StatementResources::Mode::kDryRun : StatementResources::Mode::kExecute,
              [&backend](const std::string& sql) {
                return backend.Execute(sql, {}, true).TextRows();
              }),
          .has_session_user = has_session_user_,
          .stores_result = stores_result,
          .evaluate =
              [&backend](const std::string& sql, const googlesql::Type* type) {
                return ResultValue(backend.Execute(sql, {}, true), type);
              },
      },
      &unsupported, system_variables);
  if (!translated.has_value()) {
    throw ApiError::UnsupportedQuery(unsupported);
  }
  CheckDefinitions(*translated, catalog);
  return *std::move(translated);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): a query, then its defaults.
void SqlRuntime::InferLocation(const std::string& query, const std::string& default_project,
                               const std::string& default_dataset, JobLocation& location) {
  googlesql::TableNamesSet names;
  if (!googlesql::ExtractTableNamesFromScript(
           query, googlesql::AnalyzerOptions(GoogleSqlLanguageOptions()), &names)
           .ok()) {
    return;
  }
  std::set<std::string> locations;
  for (const std::vector<std::string>& name : names) {
    // A quoted name such as `project.dataset.table` is one identifier of the path.
    std::vector<std::string> parts;
    for (const std::string& identifier : name) {
      const std::vector<std::string> split = absl::StrSplit(identifier, '.');
      parts.insert(parts.end(), split.begin(), split.end());
    }
    std::optional<std::string> region;
    for (const std::string& part : parts) {
      if (!region.has_value()) {
        region = RegionQualifierLocation(part);
      }
    }
    if (region.has_value()) {
      locations.insert(*std::move(region));
      continue;
    }
    // The dataset of an INFORMATION_SCHEMA view, or that of a table. SCHEMATA without a region
    // qualifier is the US region's.
    const auto schema = std::ranges::find_if(
        parts, [](const std::string& part) { return ToUpperAscii(part) == "INFORMATION_SCHEMA"; });
    if (schema != parts.end() && schema + 1 != parts.end() &&
        ToUpperAscii(*(schema + 1)) == "SCHEMATA") {
      locations.insert(kDefaultLocation);
      continue;
    }
    if (schema != parts.end()) {
      parts.erase(schema, parts.end());
    } else if (!parts.empty()) {
      parts.pop_back();
    }
    DatasetReference dataset{.project_id = default_project, .dataset_id = default_dataset};
    if (!parts.empty()) {
      dataset.dataset_id = parts.back();
      if (parts.size() > 1) {
        dataset.project_id = absl::StrJoin(parts.begin(), parts.end() - 1, ".");
      }
    }
    if (dataset.dataset_id.empty()) {
      continue;
    }
    try {
      dataset.project_id = ResolveProject(dataset.project_id);
    } catch (const ApiError&) {
      continue;
    }
    if (const std::optional<std::string> found = DatasetLocation(backend_, dataset)) {
      locations.insert(*found);
    }
  }
  // Names of several locations leave the job in the US, as BigQuery answers.
  if (!locations.empty()) {
    location.Infer(locations.size() == 1 ? *locations.begin() : std::string(kDefaultLocation));
  }
}

std::vector<std::string> SqlRuntime::ColumnDefaultStatements(
    const TableReference& table, const std::vector<FieldSchema>& schema) {
  std::vector<std::string> statements;
  for (const FieldSchema& field : schema) {
    if (field.default_value_expression.empty()) {
      continue;
    }
    googlesql::TypeFactory type_factory;
    const absl::StatusOr<const googlesql::Type*> type = GoogleSqlType(field, &type_factory);
    if (!type.ok()) {
      throw ApiError::Invalid(std::string(type.status().message()));
    }
    const AnalyzerSettings settings{.default_project = table.project_id};
    // A default cannot read tables, so they need not be expired first.
    const auto source = NewTableSource(nullptr, /*expire=*/false);
    RoutineCatalog catalog(*source, &type_factory, table.project_id, "",
                           functions_.timestamp_precision(), nullptr, excluded_function_ids_,
                           declarations_);
    const absl::StatusOr<AnalyzerResult> analyzed =
        AnalyzeScriptExpression(field.default_value_expression, nullptr, *type, catalog,
                                type_factory, functions_.timestamp_precision(), settings);
    if (!analyzed.ok()) {
      throw ApiError::Invalid("Invalid default value for field " + field.name + ": " +
                              std::string(analyzed.status().message()));
    }
    const auto* literal = analyzed->literal_value();
    ValidateColumnDefault(field, literal != nullptr ? std::optional(*literal) : std::nullopt);
    if (literal != nullptr && RoundsToEven(field)) {
      const auto sql = translator::Literal(RoundedColumnDefault(field, *literal),
                                           functions_.timestamp_precision());
      if (!sql) {
        throw ApiError::Unsupported("default value of field " + field.name);
      }
      statements.push_back(std::format("ALTER TABLE {} ALTER COLUMN {} SET DEFAULT {}",
                                       QualifiedName(table), QuoteIdentifier(field.name), *sql));
      continue;
    }
    std::string unsupported;
    const std::optional<std::string> query =
        TranslateExpression(functions_, analyzed->expression(), {},
                            DefaultDataset{
                                .project = table.project_id,
                                .dataset = {},
                                .temporary = nullptr,
                                .has_session_user = has_session_user_,
                            },
                            &unsupported, nullptr);
    if (!query.has_value()) {
      throw ApiError::Unsupported(unsupported + " in the default value of field " + field.name);
    }
    // TranslateExpression returns the expression as a query, "SELECT <expression>".
    statements.push_back(std::format("ALTER TABLE {} ALTER COLUMN {} SET DEFAULT {}",
                                     QualifiedName(table), QuoteIdentifier(field.name),
                                     query->substr(std::string_view("SELECT ").size())));
  }
  return statements;
}

QueryResult SqlRuntime::ExecuteQuery(QueryRequest request, QueryJob& query, JobLocation& location) {
  request.project_id = ResolveProject(request.project_id);
  if (request.destination_table) {
    auto& project = request.destination_table->project_id;
    project = ResolveProject(project.empty() ? request.project_id : project);
  }
  std::vector<std::string> setup;
  AnalyzerSettings settings{
      .default_project = request.project_id,
  };
  if (request.default_dataset.has_value()) {
    const std::string dataset_project = ResolveProject(request.default_dataset->project_id.empty()
                                                           ? request.project_id
                                                           : request.default_dataset->project_id);
    const DatasetReference dataset = ResolveDatasetReference({
        .project_id = dataset_project,
        .dataset_id = request.default_dataset->dataset_id,
    });
    setup.push_back("USE " + QualifiedName(dataset));
    settings.default_project = dataset.project_id;
    settings.default_dataset = dataset.dataset_id;
  } else {
    setup.push_back("USE " + QuoteIdentifier(request.project_id));
  }

  query.destination_table = request.destination_table;
  StatementWrites writes = StatementWrites::kCatalog;
  const auto script = ParseScript(request.query, writes);
  const googlesql::ASTStatement* dry_run_stop = nullptr;
  bool skip_dry_run_stop = false;
  bool dry_run_to_end = false;
  std::vector<const googlesql::ASTStatement*> dry_run_prefix;
  std::vector<const googlesql::ASTVariableDeclaration*> dry_run_declarations;
  size_t declaration_parameters = 0;
  if (script) {
    query.statement_type = ScriptStatementType(*script);
    if (request.dry_run) {
      for (const auto* statement : script->script()->statement_list()) {
        if (statement->Is<googlesql::ASTExecuteImmediateStatement>()) {
          dry_run_stop = statement;
          break;
        }
        if (const auto* declaration = statement->GetAsOrNull<googlesql::ASTVariableDeclaration>();
            declaration != nullptr && dry_run_prefix.empty()) {
          dry_run_declarations.push_back(declaration);
          declaration_parameters += CountPositionalParameters(*declaration);
          continue;
        }
        if (!dry_run_declarations.empty() && !statement->Is<googlesql::ASTQueryStatement>()) {
          break;
        }
        if (statement->Is<googlesql::ASTCallStatement>() || statement->IsDdlStatement()) {
          const auto* create_table = statement->GetAsOrNull<googlesql::ASTCreateTableStmtBase>();
          if (create_table != nullptr && create_table->is_temp()) {
            throw ApiError::UnsupportedQuery("dry runs of CREATE TEMP TABLE");
          }
          dry_run_stop = statement;
          break;
        }
        if (StopsDryRunBefore(*statement)) {
          dry_run_stop = statement;
          skip_dry_run_stop = true;
          break;
        }
        // Normal TRUNCATE takes the catalog lock, but it is DML for dry-run validation.
        if (!statement->Is<googlesql::ASTQueryStatement>() &&
            !statement->Is<googlesql::ASTTruncateStatement>() &&
            StatementWritesOf(*statement) != StatementWrites::kRows) {
          break;
        }
        dry_run_prefix.push_back(statement);
      }
      dry_run_to_end =
          !dry_run_prefix.empty() && dry_run_declarations.size() + dry_run_prefix.size() ==
                                         script->script()->statement_list().size();
      if (dry_run_stop != nullptr) {
        // Infer location only from statements the dry run validates, not skipped control flow.
        const auto& range = dry_run_stop->location();
        request.query.resize(
            static_cast<size_t>((skip_dry_run_stop ? range.start() : range.end()).GetByteOffset()));
      } else if (!dry_run_to_end) {
        throw ApiError::UnsupportedQuery("dry runs of scripts containing unsupported statements");
      }
      writes = dry_run_stop != nullptr && dry_run_stop->IsDdlStatement()
                   ? StatementWrites::kCatalog
                   : StatementWrites::kNothing;
    }
  }
  InferLocation(request.query, settings.default_project, settings.default_dataset, location);
  if (request.destination_table.has_value()) {
    const DatasetReference dataset{
        .project_id = request.destination_table->project_id,
        .dataset_id = request.destination_table->dataset_id,
    };
    if (const std::optional<std::string> found = DatasetLocation(backend_, dataset)) {
      location.Reference("Dataset " + dataset.project_id + ":" + dataset.dataset_id, *found);
    }
  }

  if (script && !request.dry_run) {
    if (request.destination_table.has_value()) {
      throw ApiError::Invalid("Cannot set destination table in multi-statement queries");
    }
    ScriptHostImpl host(*this, location);
    return RunScript(host, request.query, *script, request.parameters, settings.default_project,
                     settings.default_dataset, setup, request.project_id, next_script_number_++);
  }
  // Keep identity discovery, raw row-version resolution and execution in one snapshot. A statement
  // that may write acquires expiration coordination before opening that snapshot, not while
  // waiting with an already stale transaction. Destination publication has a separate
  // transaction boundary. Without a session, DML writes no rows, and translation expires tables,
  // which it must not do while holding off drops.
  const bool runs_in_session = !request.dry_run && !request.destination_table;
  const StatementLock statement_lock = LockStatement(
      writes == StatementWrites::kRows && !runs_in_session ? StatementWrites::kNothing : writes,
      /*expire=*/true);
  const auto session = runs_in_session ? backend_.NewSession() : nullptr;
  const auto transaction = session ? std::make_unique<StatementTransaction>(*session) : nullptr;
  const googlesql::SystemVariableValuesMap variables{
      {{"project_id"}, googlesql::Value::String(request.project_id)},
      // Outside a multi-statement query, BigQuery defines @@row_count as NULL.
      {{"row_count"}, googlesql::Value::NullInt64()},
  };
  const auto prepare = [this, &setup](const TranslatedStatement& statement) {
    std::optional<absl::MutexLock> graph_lock;
    if (statement.property_graph || statement.reads_property_graph) {
      graph_lock.emplace(graph_mutex_);
    }
    return Prepare(statement.sql, setup);
  };
  const auto translate = [&](const std::string& sql, const QueryParameters& parameters,
                             bool stores_result, const DryRunDeclarations* declarations = nullptr) {
    return Translate(sql, parameters, settings.default_project, settings.default_dataset, &location,
                     &variables, stores_result, request.dry_run, session.get(),
                     &statement_lock.catalog, declarations);
  };
  size_t next_parameter = declaration_parameters;
  const auto translate_script_statement = [&](const googlesql::ASTStatement& statement,
                                              bool stores_result) {
    // Statement analysis numbers its parameters from 1 again. Advance only through the
    // validated prefix; nothing after the stopping statement needs a binding.
    const auto count = CountPositionalParameters(statement);
    const auto parameters = request.parameters.SlicePositional(next_parameter, count);
    next_parameter += count;
    const DryRunDeclarations declarations{
        .parameters = request.parameters,
        .sql = request.query,
        .nodes = dry_run_declarations,
        .dynamic = statement.GetAsOrNull<googlesql::ASTExecuteImmediateStatement>(),
    };
    return translate(
        DryRunStatementSql(request.query, statement), parameters, stores_result,
        declarations.nodes.empty() && declarations.dynamic == nullptr ? nullptr : &declarations);
  };
  for (const auto* statement : dry_run_prefix) {
    const auto translated = translate_script_statement(*statement, /*stores_result=*/false);
    // Prepare DML against the original tables without applying its changes.
    prepare(translated);
  }
  if (skip_dry_run_stop || dry_run_to_end) {
    if (request.destination_table.has_value()) {
      throw ApiError::Invalid("Cannot set destination table in multi-statement queries");
    }
    return {};
  }
  const TranslatedStatement translation =
      dry_run_prefix.empty() && (dry_run_stop == nullptr ||
                                 !dry_run_stop->Is<googlesql::ASTExecuteImmediateStatement>())
          ? translate(request.query, request.parameters, request.destination_table.has_value())
          : translate_script_statement(*dry_run_stop, request.destination_table.has_value());
  if (!script) {
    query.statement_type = translation.statement_type;
  }
  query.ddl_target_table = translation.ddl_target_table;
  query.ddl_target_dataset = translation.ddl_target_dataset;
  query.ddl_target_routine = translation.ddl_target_routine;
  if (const auto& change = translation.row_access_policy;
      change && change->kind != RowAccessPolicyChange::Kind::kDropAll) {
    query.ddl_target_row_access_policy = std::pair(change->table, change->policy.policy_id);
  }
  query.ddl_affected_row_access_policy_count = translation.affected_row_access_policies;
  query.row_level_security_applied = translation.row_level_security_applied;
  if (translation.resources) {
    query.warnings = translation.resources->warnings();
  }
  if (!request.dry_run && !request.destination_table.has_value()) {
    QueryResult result =
        RunStatement(translation, setup, request.null_arrays, session.get(), &location);
    transaction->Commit();
    return result;
  }
  CheckDdlTarget(translation);
  UseTargets(backend_, translation, location);
  if (request.destination_table.has_value() && !translation.result_schema.has_value()) {
    throw ApiError::Invalid("Cannot set destination table in jobs with DML/DDL statements");
  }
  QueryResult result;
  if (!request.dry_run) {
    // A destination table reports the mode of each field, as a query result does.
    std::vector<FieldSchema> written = *translation.result_schema;
    SetModesGiven(written);
    result = WriteDestination(
        request.project_id, *request.destination_table, request.create_disposition,
        request.write_disposition, translation.sql, written, setup, /*count_only=*/false,
        TableMetadata(), /*copy=*/false, /*restore=*/false, std::nullopt, &statement_lock.catalog);
    result.rows.KeepResources(translation.resources);
  } else if (translation.statement_type != "CALL" &&
             translation.statement_type != "EXECUTE_IMMEDIATE" &&
             !AlterationStatements(translation).has_value()) {
    // CALL and EXECUTE IMMEDIATE need only analysis. A dry run checks an alteration against
    // the table or dataset without running it.
    result = prepare(translation);
  }
  if (translation.result_schema.has_value()) {
    result.schema = ReconcileSchema(std::move(result.schema),
                                    request.destination_table.has_value()
                                        ? *translation.result_schema
                                        : UniqueResultNames(*translation.result_schema));
  }
  return result;
}

QueryResult SqlRuntime::RunStatement(const TranslatedStatement& translation,
                                     const std::vector<std::string>& setup, bool null_arrays,
                                     Backend* session, JobLocation* location) {
  Backend& backend = session != nullptr ? *session : backend_;
  // LockStatement at the SQL or script entry point keeps CREATE's stored schema from being
  // expired before its response is read. Recursive execution below uses that same coordination.
  if (translation.ddl_target_dataset || translation.ddl_target_table) {
    expiration_mutex_.AssertCatalogHeld();
  }
  std::optional<absl::MutexLock> graph_lock;
  if (translation.property_graph || translation.reads_property_graph) {
    graph_lock.emplace(graph_mutex_);
  }
  CheckDdlTarget(translation);
  if (const auto& target = translation.ddl_target_dataset) {
    const auto found = FindDatasetReference(backend, *target);
    if (!found && translation.statement_type == "DROP_SCHEMA") {
      if (translation.ddl_if_exists) {
        return {};
      }
      throw ApiError::NotFound("Not found: Dataset " + target->project_id + ":" +
                               target->dataset_id);
    }
    if (found && found->dataset_id != target->dataset_id) {
      throw ApiError::Unsupported("dataset name resolution changed while preparing DDL");
    }
    if (translation.dataset && !found) {
      CheckCaseInsensitiveDataset(backend, *target, translation.dataset->metadata);
    }
  }
  if (const auto& target = translation.ddl_target_table) {
    const auto found = FindTableReference(backend, *target);
    if (!found && translation.statement_type.starts_with("DROP_")) {
      if (translation.ddl_if_exists) {
        return {};
      }
      throw ApiError::NotFound(std::string(translation.statement_type == "DROP_EXTERNAL_TABLE"
                                               ? "Not found: External table "
                                               : "Not found: Table ") +
                               TableName(*target));
    }
    const auto dataset = FindDatasetReference(
        backend, {.project_id = target->project_id, .dataset_id = target->dataset_id});
    if (!dataset) {
      throw ApiError::NotFound("Not found: Dataset " + target->project_id + ":" +
                               target->dataset_id);
    }
    if (dataset->dataset_id != target->dataset_id ||
        (found && found->table_id != target->table_id)) {
      throw ApiError::Unsupported("table name resolution changed while preparing DDL");
    }
    CheckCaseInsensitiveTableName(backend, *target);
  }
  CheckRelationTarget(backend, translation);
  if (const auto& table = translation.table;
      table && table->metadata.external_data && !table->sources_read &&
      (table->schema.empty() || table->metadata.external_data->hive_partitioning)) {
    // IF NOT EXISTS keeps what is there without reading the sources.
    if (table->if_not_exists && (RelationComment(backend, RelationType::kTable, table->table) ||
                                 ViewComment(backend, table->table))) {
      return {};
    }
    TranslatedStatement detected = translation;
    // GCS schema detection, an object table's fixed schema included, is reported as autodetect;
    // Bigtable gets its schema from families.
    if (table->schema.empty() && table->metadata.external_data->format != "BIGTABLE") {
      detected.table->metadata.external_data->autodetect = true;
    }
    detected.table->schema =
        ExternalSchema(*detected.table->metadata.external_data, detected.table->schema,
                       detected.table->partition_columns, table->table.table_id);
    detected.table->sources_read = true;
    const auto columns = ColumnDefinitions(detected.table->schema, functions_.timestamp_precision(),
                                           /*external=*/true);
    if (!columns) {
      throw ApiError::Unsupported("the detected schema of external table " +
                                  TableName(table->table));
    }
    detected.sql += " (" + *columns + ")";
    return RunStatement(detected, setup, null_arrays, session, location);
  }
  if (translation.ddl_target_routine) {
    const auto source = NewTableSource(&backend, false);
    const auto previous = source->FindRoutine(*translation.ddl_target_routine);
    const std::string type = translation.statement_type == "CREATE_PROCEDURE" ||
                                     translation.statement_type == "DROP_PROCEDURE"
                                 ? "PROCEDURE"
                             : translation.statement_type == "CREATE_TABLE_FUNCTION" ||
                                     translation.statement_type == "DROP_TABLE_FUNCTION"
                                 ? "TABLE_VALUED_FUNCTION"
                                 : "SCALAR_FUNCTION";
    if (previous && previous->resource.at("routineType") != type) {
      throw ApiError::Unsupported("replacing or dropping a routine of a different type");
    }
  }
  JobLocation unchecked;
  if (location == nullptr) {
    location = &unchecked;
  }
  UseTargets(backend, translation, *location);
  std::optional<std::vector<FieldSchema>> schema;
  if (translation.result_schema.has_value()) {
    schema = UniqueResultNames(*translation.result_schema);
  }
  QueryResult result;
  if (translation.property_graph) {
    const auto& graph = *translation.property_graph;
    if (!DatasetLocation(backend,
                         {.project_id = graph.project_id, .dataset_id = graph.dataset_id})) {
      throw ApiError::NotFound("Not found: Dataset " + graph.project_id + ":" + graph.dataset_id);
    }
    const auto previous = backend.Execute(PropertyGraphQuery(graph));
    const bool creating = translation.property_graph_definition.has_value();
    const bool exists = !previous.rows.empty();
    if (creating == exists && translation.skips_property_graph) {
      return result;
    }
    if (creating && exists && !translation.replaces) {
      throw ApiError::Duplicate("Property graph already exists");
    }
    if (!creating && !exists) {
      throw ApiError::NotFound("Property graph not found");
    }
    try {
      if (creating && !translation.sql.empty()) {
        backend.Execute(translation.sql, setup);
      } else if (exists && !previous.rows.String(0, 1).empty()) {
        // Drop a registered graph when it is deleted or replaced by a graph over views.
        // On restart registration may have failed because an input table changed.
        backend.Execute("DROP PROPERTY GRAPH IF EXISTS " +
                        DuckPGQName({graph.project_id, graph.dataset_id, graph.table_id}));
      }
    } catch (const BackendError& error) {
      if (std::string_view(error.what()).find("Incomplete edge") != std::string_view::npos) {
        throw ApiError::UnsupportedQuery("property graphs with incomplete edges");
      }
      throw;
    }
    const std::string predicate = " WHERE dataset_id = " + QuoteLiteral(graph.dataset_id) +
                                  " AND lower(graph_id) = lower(" + QuoteLiteral(graph.table_id) +
                                  ")";
    backend.Execute("DELETE FROM " + PropertyGraphsTable(graph.project_id) + predicate);
    if (creating) {
      backend.Execute("INSERT INTO " + PropertyGraphsTable(graph.project_id) + " VALUES (" +
                      QuoteLiteral(graph.dataset_id) + ", " + QuoteLiteral(graph.table_id) + ", " +
                      QuoteLiteral(*translation.property_graph_definition) + ", " +
                      QuoteLiteral(translation.sql) + ")");
    }
  } else if (const std::optional<std::vector<std::string>> statements =
                 AlterationStatements(translation, &backend)) {
    if (backend.InTransaction() && translation.altered_table &&
        project_ids_.contains(translation.altered_table->table.project_id)) {
      backend.BeforeCommit(
          CommitPartitionPoliciesStatement(translation.altered_table->table.project_id));
    }
    if (!statements->empty()) {
      backend.ExecuteDdl(statements->front(), {statements->begin() + 1, statements->end()}, "",
                         setup);
    }
  } else if (const std::optional<TranslatedStatement> history =
                 KeepPolicyHistory(backend, translation);
             std::optional<DdlWrite> write =
                 MetadataWrite(history.has_value() ? *history : translation,
                               CreatedInDataset(backend, translation),
                               translation.dataset.has_value() ? location->Resolve()
                                                               : std::string(kDefaultLocation))) {
    if (translation.table.has_value()) {
      auto defaults = translation.table->schema;
      if (!translation.table->keeps_rounding_modes) {
        const auto dataset = CreatedInDataset(backend, translation);
        ApplyDefaultRoundingMode(defaults, translation.table->metadata.default_rounding_mode ==
                                                   RoundingMode::kUnspecified
                                               ? dataset.default_rounding_mode
                                               : translation.table->metadata.default_rounding_mode);
      }
      std::ranges::move(ColumnDefaultStatements(translation.table->table, defaults),
                        std::back_inserter(write->metadata_statements));
    }
    if (backend.InTransaction() && translation.table &&
        project_ids_.contains(translation.table->table.project_id)) {
      backend.BeforeCommit(CommitPartitionPoliciesStatement(translation.table->table.project_id));
    }
    try {
      backend.ExecuteDdl(translation.sql, write->metadata_statements, write->skip_query, setup);
    } catch (const BackendError& error) {
      RoutineError(translation, error);
      throw;
    }
    // These DDL responses describe the created resource without producing a result set.
    // Read the stored schema so inherited defaults and metadata agree with tables.get.
    if (translation.table && translation.table->as_select) {
      result.schema = TableSchema(backend, translation.table->table);
    } else if (translation.view && !translation.view->materialized) {
      result.schema = TableSchema(backend, translation.view->table);
    }
  } else if (translation.ddl_target_routine.has_value()) {
    try {
      backend.Execute(translation.sql, setup);
    } catch (const BackendError& error) {
      RoutineError(translation, error);
      throw;
    }
  } else {
    std::unique_lock<absl::Mutex> kept;
    if (translation.written_table.has_value()) {
      kept = KeepVersion(backend, *translation.written_table);
    }
    result = backend.Execute(translation.sql, setup, null_arrays);
    if (translation.statement_type == "TRUNCATE_TABLE" && translation.written_table.has_value()) {
      const TableReference& table = *translation.written_table;
      const auto comment = RelationComment(backend, RelationType::kTable, table);
      if (const int64_t creation_time =
              comment.has_value() ? HistoryCreationTime(table, CommentMetadata(*comment)) : 0;
          creation_time != 0) {
        backend.Execute(ForgetChangeSequencesStatement(table, creation_time));
      }
    }
  }
  if (schema.has_value()) {
    result.schema = ReconcileSchema(std::move(result.schema), *schema);
  }
  if (result.has_rows) {
    result.rows.KeepResources(translation.resources);
  }
  return result;
}

}  // namespace bigquery_emulator_duckdb
