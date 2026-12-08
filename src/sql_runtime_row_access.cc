#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/ascii.h"
#include "googlesql/parser/parser.h"
#include "googlesql/public/strings.h"
#include "nlohmann/json.hpp"
#include "src/api_error.h"
#include "src/backend.h"
#include "src/duckdb_catalog.h"
#include "src/language_options.h"
#include "src/location.h"
#include "src/references.h"
#include "src/row_access_policy.h"
#include "src/sql_runtime.h"
#include "src/table_comments.h"
#include "src/table_metadata.h"
#include "src/translated_statement.h"

namespace bigquery_emulator_duckdb {

using nlohmann::json;

namespace {

int64_t NowMicros() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// The metadata of `table`, which row access policies can be given: a table the emulator keeps
// its rows of, not a view, an external table or a table snapshot.
TableMetadata PolicyTableMetadata(Backend& backend, const TableReference& table) {
  if (ViewComment(backend, table).has_value()) {
    throw ApiError::Invalid(std::string(kRowAccessPolicyTables));
  }
  const auto comment = RelationComment(backend, RelationType::kTable, table);
  if (!comment.has_value()) {
    throw ApiError::NotFound("Not found: Table " + TableName(table));
  }
  TableMetadata metadata = CommentMetadata(*comment);
  if (metadata.snapshot) {
    throw ApiError::Invalid(std::string(kRowAccessPolicyTables));
  }
  if (metadata.external_data) {
    throw ApiError::Unsupported("row access policies on external tables");
  }
  return metadata;
}

// How a statement or request removes policies.
struct Removal {
  bool if_exists = false;
  // Whether a rowAccessPolicies request with force removes them, which may remove the last.
  bool api = false;
  bool force = false;
};

// Removes `policy_ids` from `metadata`. The last policy of a table can be removed only by DROP ALL
// ROW ACCESS POLICIES or a request with force. Returns whether it removed any.
bool RemovePolicies(TableMetadata& metadata, const TableReference& table,
                    const std::vector<std::string>& policy_ids, Removal removal) {
  auto& policies = metadata.row_access_policies;
  static constexpr std::string_view kLast =
      "Dropping the last row access policy would make the table accessible to all users who have "
      "access to the table. If this is intended, please ";
  // BigQuery's answer: a request naming as many IDs as the table has policies fails so, before
  // it finds that one of them is missing.
  if (removal.api && !removal.force && !policies.empty() &&
      std::set<std::string>(policy_ids.begin(), policy_ids.end()).size() >= policies.size()) {
    throw ApiError::FailedPrecondition(std::string(kLast) + "set force to true.");
  }
  bool removed = false;
  std::set<std::string> seen;
  for (const std::string& id : policy_ids) {
    // BigQuery's answer: an ID given twice is deleted once.
    if (!seen.insert(id).second) {
      continue;
    }
    const auto found = std::ranges::find(policies, id, &RowAccessPolicy::policy_id);
    if (found == policies.end()) {
      if (removal.if_exists) {
        continue;
      }
      throw ApiError::NotFound("Not found: Row access policy " + id + " on table " +
                               TableName(table));
    }
    policies.erase(found);
    removed = true;
  }
  if (removed && policies.empty() && !removal.force) {
    throw removal.api ? ApiError::FailedPrecondition(std::string(kLast) + "set force to true.")
                      : ApiError::Invalid(std::string(kLast) + "use a DROP ALL statement instead.");
  }
  return removed;
}

}  // namespace

std::vector<std::string> SqlRuntime::RowAccessPolicyStatements(
    Backend& backend, const RowAccessPolicyChange& change) {
  const TableReference& table = change.table;
  TableMetadata metadata = PolicyTableMetadata(backend, table);
  auto& policies = metadata.row_access_policies;
  switch (change.kind) {
    case RowAccessPolicyChange::Kind::kCreate: {
      RowAccessPolicy policy = change.policy;
      policy.last_modified_time = NowMicros();
      policy.creation_time = policy.last_modified_time;
      const auto found = std::ranges::find(policies, policy.policy_id, &RowAccessPolicy::policy_id);
      if (found == policies.end()) {
        policies.push_back(std::move(policy));
      } else if (change.if_not_exists) {
        return {};
      } else if (!change.or_replace) {
        throw ApiError::Duplicate("Already Exists: RowAccessPolicy " + policy.policy_id +
                                  " on table " + TableName(table));
      } else {
        // CREATE OR REPLACE gives the policy a new creation time.
        *found = std::move(policy);
      }
      metadata.had_row_access_policies = true;
      break;
    }
    case RowAccessPolicyChange::Kind::kDrop:
      if (!RemovePolicies(metadata, table, {change.policy.policy_id},
                          {.if_exists = change.if_exists})) {
        return {};
      }
      break;
    case RowAccessPolicyChange::Kind::kDropAll:
      policies.clear();
      break;
  }
  return {TableCommentStatement(table, std::move(metadata), TableSchema(backend, table))};
}

std::vector<RowAccessPolicy> SqlRuntime::ListRowAccessPolicies(TableReference table) {
  return GetTable(std::move(table), /*include_row_count=*/false).metadata.row_access_policies;
}

RowAccessPolicy SqlRuntime::GetRowAccessPolicy(TableReference table, const std::string& policy_id) {
  table = ResolveTableReference(std::move(table));
  std::vector<RowAccessPolicy> policies = ListRowAccessPolicies(table);
  if (const auto found = std::ranges::find(policies, policy_id, &RowAccessPolicy::policy_id);
      found != policies.end()) {
    return std::move(*found);
  }
  throw ApiError::NotFound("Not found: Row access policy " + policy_id + " on table " +
                           TableName(table));
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): a policy's ID comes before its filter.
RowAccessPolicy SqlRuntime::WriteRowAccessPolicy(TableReference table, const std::string& policy_id,
                                                 const std::string& filter_predicate,
                                                 const std::vector<std::string>& grantees,
                                                 bool update) {
  table = ResolveTableReference(std::move(table));
  ValidateRowAccessPolicyId(policy_id);
  if (update) {
    GetRowAccessPolicy(table, policy_id);
  }
  std::string sql = std::string(update ? "CREATE OR REPLACE" : "CREATE") + " ROW ACCESS POLICY " +
                    googlesql::ToIdentifierLiteral(policy_id) + " ON " +
                    googlesql::ToIdentifierLiteral(table.project_id) + "." +
                    googlesql::ToIdentifierLiteral(table.dataset_id) + "." +
                    googlesql::ToIdentifierLiteral(table.table_id);
  if (!grantees.empty()) {
    sql += " GRANT TO (";
    for (size_t i = 0; i < grantees.size(); ++i) {
      sql += (i == 0 ? "" : ", ") + googlesql::ToStringLiteral(grantees.at(i));
    }
    sql += ')';
  }
  // The filter must be one expression, which cannot close the parenthesis around it. A missing
  // filter is left to the statement's syntax error, as BigQuery reports it.
  // The filter as the DDL stores it, which tells this write's policy from a later write's.
  std::string unparsed;
  if (!filter_predicate.empty()) {
    std::unique_ptr<googlesql::ParserOutput> parsed;
    if (const absl::Status status = googlesql::ParseExpression(
            filter_predicate, googlesql::ParserOptions(GoogleSqlLanguageOptions()), &parsed);
        !status.ok()) {
      throw ApiError::Invalid(std::string(status.message()));
    }
    unparsed = absl::StripAsciiWhitespace(googlesql::Unparse(parsed->expression()));
  }
  // The newline ends a comment the filter ends with.
  sql += " FILTER USING (" + filter_predicate + "\n)";
  QueryRequest request;
  request.project_id = table.project_id;
  request.query = std::move(sql);
  QueryJob job;
  JobLocation location;
  try {
    ExecuteQuery(std::move(request), job, location);
  } catch (const ApiError&) {
    throw;
  } catch (const std::exception& error) {
    // An error of the DDL, such as the syntax error a missing filter makes.
    throw ApiError::Invalid(error.what());
  }
  // Unlike DDL, the API keeps the filter's text as given.
  const auto lock = expiration_mutex_.LockCatalog();
  TableMetadata metadata = PolicyTableMetadata(backend_, table);
  const auto found =
      std::ranges::find(metadata.row_access_policies, policy_id, &RowAccessPolicy::policy_id);
  if (found == metadata.row_access_policies.end()) {
    throw ApiError::NotFound("Not found: Row access policy " + policy_id + " on table " +
                             TableName(table));
  }
  // Another write of the policy that ran its DDL after this one's owns the filter's text.
  if (found->filter_predicate != unparsed || found->grantees != grantees) {
    return *found;
  }
  found->filter_predicate = filter_predicate;
  RowAccessPolicy policy = *found;
  backend_.ExecuteDdl(
      TableCommentStatement(table, std::move(metadata), TableSchema(backend_, table)), {}, "");
  return policy;
}

void SqlRuntime::DeleteRowAccessPolicies(TableReference table,
                                         const std::vector<std::string>& policy_ids, bool force) {
  const auto lock = expiration_mutex_.LockCatalog();
  table = ResolveTableReference(std::move(table));
  GetTable(table, /*include_row_count=*/false, /*expire=*/true, &lock);
  TableMetadata metadata = PolicyTableMetadata(backend_, table);
  RemovePolicies(metadata, table, policy_ids, {.api = true, .force = force});
  backend_.ExecuteDdl(
      TableCommentStatement(table, std::move(metadata), TableSchema(backend_, table)), {}, "");
}

}  // namespace bigquery_emulator_duckdb
