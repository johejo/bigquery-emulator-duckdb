#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "nlohmann/json_fwd.hpp"
#include "src/api_error.h"
#include "src/references.h"

namespace bigquery_emulator_duckdb {

// A row access policy of a table: the rows its filter keeps are visible to its grantees.
struct RowAccessPolicy {
  std::string policy_id = {};
  // filterPredicate: the text rowAccessPolicies.insert or update gave, or the predicate of CREATE
  // ROW ACCESS POLICY as GoogleSQL's unparser prints it, as BigQuery reports them.
  std::string filter_predicate = {};
  // The predicate in DuckDB SQL over the table's stored columns, which the translator gives it
  // when the policy is created, as it gives a view its DuckDB query.
  std::string filter_sql = {};
  // Whether the predicate is the literal TRUE, which grants access to every row and is what DML,
  // copies and other non-query reads require.
  bool true_filter = false;
  // IAM members, such as user:alice@example.com, in the order given.
  std::vector<std::string> grantees = {};
  // The table columns the predicate reads, which cannot be dropped while the policy exists.
  std::vector<std::string> columns = {};
  int64_t creation_time = 0;  // Microseconds since the Unix epoch.
  int64_t last_modified_time = 0;
};

// BigQuery's error for a row access policy on anything else, such as a view.
inline constexpr std::string_view kRowAccessPolicyTables =
    "Row access policies are only supported on BigQuery tables, BigLake external tables, and "
    "BigQuery tables for Apache Iceberg";

// Whether a policy applies to the identity a statement runs as.
enum class PolicyApplies : uint8_t { kNo, kYes, kUnknown };

// Whether `grantees` include `session_user`, the identity SESSION_USER() returns: user: and
// serviceAccount: members name it, and allUsers and allAuthenticatedUsers include everyone.
// Group, domain and federated members are kUnknown, since the emulator does not know who belongs
// to them, as are user and service account members without a session user.
PolicyApplies GranteesApply(const std::vector<std::string>& grantees,
                            const std::optional<std::string>& session_user);

// Throws ApiError::Invalid for a policy ID BigQuery rejects: empty, longer than 256 characters,
// or with characters other than ASCII letters, digits and underscores, or not starting with a
// letter.
void ValidateRowAccessPolicyId(const std::string& policy_id);

// Throws ApiError::Invalid for a grantee of policy `policy_id` on `table` that is not an IAM member
// of a kind row access policies take. The emulator cannot tell whether a member exists.
void ValidateGrantee(const std::string& grantee, const TableReference& table,
                     const std::string& policy_id);

// BigQuery's error for a statement that requires TRUE filter access to `table` and lacks it: DML
// rejects it as an invalid query, and copies and tabledata.list deny access.
ApiError NoFullAccessQueryError(const TableReference& table);
ApiError NoFullAccessError(const TableReference& table);

// How a statement reads a table with row access policies, for its session user.
struct RowAccessRead {
  // The DuckDB predicate over the table's stored columns that the visible rows satisfy, or none
  // when every row is visible through a TRUE filter.
  std::optional<std::string> filter;
};

// The rows of a table with `policies` that `session_user` sees: those any policy that applies
// keeps. Throws ApiError::Unsupported when a policy whose grantees the emulator cannot match could
// show more rows. `policies` must not be empty.
RowAccessRead ReadWithPolicies(const std::vector<RowAccessPolicy>& policies,
                               const std::optional<std::string>& session_user);

// Whether `session_user` has TRUE filter access to a table with `policies`, which BigQuery
// requires for DML, copies and reads other than queries. Throws ApiError::Unsupported when that
// depends on members the emulator cannot match.
bool HasTrueFilterAccess(const std::vector<RowAccessPolicy>& policies,
                         const std::optional<std::string>& session_user);

// The RowAccessPolicy resource of `policy` on `table`, which
// third_party/bigquery_docs/reference/rest/v2/rowAccessPolicies.md describes.
nlohmann::json RowAccessPolicyJson(const TableReference& table, const RowAccessPolicy& policy);

// The policy as a table comment records it, and back. Grantees, which BigQuery keeps in IAM
// rather than in the resource, are recorded too.
nlohmann::json RowAccessPolicyRecord(const RowAccessPolicy& policy);
RowAccessPolicy ParseRowAccessPolicyRecord(const nlohmann::json& record);

}  // namespace bigquery_emulator_duckdb
