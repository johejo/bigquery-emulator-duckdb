#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/strings/ascii.h"
#include "googlesql/parser/parser.h"
#include "googlesql/public/types/type.h"
#include "googlesql/resolved_ast/resolved_ast.h"
#include "src/api_error.h"
#include "src/duckdb_sql.h"
#include "src/language_options.h"
#include "src/references.h"
#include "src/row_access_policy.h"
#include "src/table_path.h"
#include "src/table_source.h"
#include "src/translated_statement.h"
#include "src/translator/context.h"
#include "src/translator/ddl.h"
#include "src/translator/ddl_names.h"
#include "src/translator/expression.h"
#include "src/translator/scan.h"

namespace bigquery_emulator_duckdb::translator {

namespace {

// The table a row access policy statement names. Unlike DROP ALL, CREATE and DROP of one policy
// do not report a DDL target table.
std::optional<TableReference> PolicyTable(const std::vector<std::string>& path, const Scope& scope,
                                          bool target) {
  if (!TargetTable(path, scope)) {
    return std::nullopt;
  }
  std::optional<TableReference> table = scope.context.statement.ddl_target_table;
  if (!target) {
    scope.context.statement.ddl_target_table.reset();
  }
  return table;
}

// The filter as BigQuery reports a policy CREATE ROW ACCESS POLICY made: GoogleSQL's unparser
// spaces operators and lists but keeps literals and names as written.
std::string FilterPredicate(const std::string& predicate) {
  std::unique_ptr<googlesql::ParserOutput> parsed;
  if (!googlesql::ParseExpression(predicate, googlesql::ParserOptions(GoogleSqlLanguageOptions()),
                                  &parsed)
           .ok()) {
    return predicate;
  }
  return std::string(absl::StripAsciiWhitespace(googlesql::Unparse(parsed->expression())));
}

bool HasJson(const googlesql::Type* type) {
  if (type->IsJson()) {
    return true;
  }
  if (type->IsArray()) {
    return HasJson(type->AsArray()->element_type());
  }
  return type->IsStruct() &&
         std::ranges::any_of(type->AsStruct()->fields(), [](const googlesql::StructField& field) {
           return HasJson(field.type);
         });
}

}  // namespace

std::optional<std::string> CreateRowAccessPolicy(
    const googlesql::ResolvedCreateRowAccessPolicyStmt& create, const Scope& scope) {
  const auto table = PolicyTable(create.target_name_path(), scope, /*target=*/false);
  if (!table) {
    return std::nullopt;
  }
  if (const TemporaryTables* temporaries = scope.context.defaults.temporary;
      temporaries != nullptr && table->project_id == temporaries->project &&
      table->dataset_id == temporaries->dataset) {
    throw ApiError::InvalidQuery("Row access policies cannot be applied to temporary tables");
  }
  if (create.name().empty()) {
    throw ApiError::InvalidQuery("Row access policy name is required");
  }
  ValidateRowAccessPolicyId(create.name());
  RowAccessPolicy policy{
      .policy_id = create.name(),
      .filter_predicate = FilterPredicate(create.predicate_str()),
  };
  for (const auto& grantee : create.grantee_list()) {
    policy.grantees.push_back(grantee);
  }
  for (const auto& grantee : create.grantee_expr_list()) {
    const auto* literal = grantee->GetAs<googlesql::ResolvedLiteral>();
    if (!grantee->Is<googlesql::ResolvedLiteral>() || literal->value().is_null()) {
      return Unsupported(scope, "grantees other than string literals");
    }
    policy.grantees.push_back(literal->value().string_value());
  }
  for (const auto& grantee : policy.grantees) {
    ValidateGrantee(grantee, *table, policy.policy_id);
  }
  const auto& predicate = *create.predicate();
  std::vector<const googlesql::ResolvedNode*> nodes;
  predicate.GetDescendantsWithKinds({googlesql::RESOLVED_SUBQUERY_EXPR}, &nodes);
  if (!nodes.empty()) {
    return Unsupported(scope, "row access policies with subqueries");
  }
  // A stored filter would keep the value a parameter or variable has at creation.
  predicate.GetDescendantsWithKinds(
      {
          googlesql::RESOLVED_PARAMETER,
          googlesql::RESOLVED_CONSTANT,
          googlesql::RESOLVED_SYSTEM_VARIABLE,
      },
      &nodes);
  if (!nodes.empty()) {
    return Unsupported(scope, "row access policies with parameters or variables");
  }
  // The emulator has no secure context to give a policy's reads.
  predicate.GetDescendantsSatisfying(&googlesql::ResolvedNode::Is<googlesql::ResolvedFunctionCall>,
                                     &nodes);
  if (std::ranges::any_of(nodes, [](const googlesql::ResolvedNode* node) {
        return absl::AsciiStrToUpper(
                   node->GetAs<googlesql::ResolvedFunctionCall>()->function()->Name()) ==
               "SECURE_CONTEXT";
      })) {
    return Unsupported(scope, "SECURE_CONTEXT in row access policies");
  }
  const auto& scan = *create.table_scan();
  Columns columns;
  for (int i = 0; i < scan.column_list_size(); ++i) {
    const auto& column = scan.column_list(i);
    if (HasJson(column.type())) {
      throw ApiError::InvalidQuery("JSON fields in FILTER USING expression are not supported")
          .WithLocation("q");
    }
    const std::string name = scan.table()->GetColumn(scan.column_index_list(i))->Name();
    policy.columns.push_back(name);
    columns.emplace(column.column_id(), StoredColumn(QuoteIdentifier(name), column.type(),
                                                     scope.context.timestamp_precision));
  }
  const auto sql = Expression(predicate, scope, columns);
  if (!sql) {
    return std::nullopt;
  }
  policy.filter_sql = *sql;
  policy.true_filter = predicate.Is<googlesql::ResolvedLiteral>() &&
                       predicate.GetAs<googlesql::ResolvedLiteral>()->value().type()->IsBool() &&
                       !predicate.GetAs<googlesql::ResolvedLiteral>()->value().is_null() &&
                       predicate.GetAs<googlesql::ResolvedLiteral>()->value().bool_value();
  scope.context.statement.row_access_policy = RowAccessPolicyChange{
      .table = *table,
      .kind = RowAccessPolicyChange::Kind::kCreate,
      .policy = std::move(policy),
      .or_replace = create.create_mode() == googlesql::ResolvedCreateStatement::CREATE_OR_REPLACE,
      .if_not_exists =
          create.create_mode() == googlesql::ResolvedCreateStatement::CREATE_IF_NOT_EXISTS,
  };
  return "";
}

std::optional<std::string> DropRowAccessPolicy(
    const googlesql::ResolvedDropRowAccessPolicyStmt& drop, const Scope& scope) {
  const auto table = PolicyTable(drop.target_name_path(), scope, /*target=*/drop.is_drop_all());
  if (!table) {
    return std::nullopt;
  }
  if (drop.is_drop_all()) {
    int64_t count = 0;
    if (auto* source = scope.context.defaults.source; source != nullptr) {
      if (const auto description =
              source->DescribeTable(table->project_id, table->dataset_id, table->table_id)) {
        count = static_cast<int64_t>(description->metadata.row_access_policies.size());
      }
    }
    scope.context.statement.affected_row_access_policies = count;
  }
  scope.context.statement.row_access_policy = RowAccessPolicyChange{
      .table = *table,
      .kind = drop.is_drop_all() ? RowAccessPolicyChange::Kind::kDropAll
                                 : RowAccessPolicyChange::Kind::kDrop,
      .policy = {.policy_id = drop.name()},
      .if_exists = drop.is_if_exists(),
  };
  return "";
}

}  // namespace bigquery_emulator_duckdb::translator
