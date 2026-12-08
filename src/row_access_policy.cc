#include "src/row_access_policy.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/time/time.h"
#include "nlohmann/json.hpp"
#include "src/api_error.h"
#include "src/references.h"

namespace bigquery_emulator_duckdb {

using nlohmann::json;

namespace {

// The member types the DDL reference lists for grantee_list, whose values follow a colon.
constexpr const char* kEmailMembers[] = {"user:", "serviceAccount:"};
constexpr const char* kOtherMembers[] = {"group:", "domain:"};

}  // namespace

PolicyApplies GranteesApply(const std::vector<std::string>& grantees,
                            const std::optional<std::string>& session_user) {
  PolicyApplies result = PolicyApplies::kNo;
  for (const std::string& grantee : grantees) {
    if (grantee == "allUsers" || grantee == "allAuthenticatedUsers") {
      return PolicyApplies::kYes;
    }
    const auto* const email = std::ranges::find_if(
        kEmailMembers, [&grantee](const char* prefix) { return grantee.starts_with(prefix); });
    if (email != std::end(kEmailMembers) && session_user.has_value()) {
      // Email addresses are case-insensitive.
      if (absl::EqualsIgnoreCase(grantee.substr(std::string(*email).size()), *session_user)) {
        return PolicyApplies::kYes;
      }
      continue;
    }
    result = PolicyApplies::kUnknown;
  }
  return result;
}

void ValidateRowAccessPolicyId(const std::string& policy_id) {
  if (policy_id.empty() || policy_id.size() > 256 || !absl::ascii_isalpha(policy_id.front()) ||
      !std::ranges::all_of(policy_id, [](char c) { return absl::ascii_isalnum(c) || c == '_'; })) {
    throw ApiError::Invalid("Invalid row access policy ID \"" + policy_id + "\".");
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the grantee comes before its policy.
void ValidateGrantee(const std::string& grantee, const TableReference& table,
                     const std::string& policy_id) {
  if (grantee == "allUsers" || grantee == "allAuthenticatedUsers" ||
      grantee.starts_with("principal://") || grantee.starts_with("principalSet://")) {
    return;
  }
  for (const char* prefix : kEmailMembers) {
    if (grantee.starts_with(prefix) && grantee.size() > std::string(prefix).size()) {
      return;
    }
  }
  for (const char* prefix : kOtherMembers) {
    if (grantee.starts_with(prefix) && grantee.size() > std::string(prefix).size()) {
      return;
    }
  }
  throw ApiError::Invalid(
      "Failed to create row access policy: IAM setPolicy failed for "
      "RowAccessPolicy " +
      policy_id + " on table " + TableName(table) + ": The member " + grantee +
      " is of an unknown type. Please set a valid type prefix for the member.");
}

ApiError NoFullAccessQueryError(const TableReference& table) {
  return ApiError::InvalidQuery("User does not have full access for table '" + table.project_id +
                                "." + table.dataset_id + "." + table.table_id +
                                "' due to row access policies.")
      .WithLocation("q");
}

ApiError NoFullAccessError(const TableReference& table) {
  return ApiError::AccessDenied("Access Denied: Table " + TableName(table) +
                                ": User does not have full access for table " + TableName(table) +
                                " due to row access policies.");
}

RowAccessRead ReadWithPolicies(const std::vector<RowAccessPolicy>& policies,
                               const std::optional<std::string>& session_user) {
  std::vector<std::string> filters;
  bool unknown = false;
  for (const RowAccessPolicy& policy : policies) {
    switch (GranteesApply(policy.grantees, session_user)) {
      case PolicyApplies::kYes:
        if (policy.true_filter) {
          return {.filter = std::nullopt};
        }
        filters.push_back("(" + policy.filter_sql + ")");
        break;
      case PolicyApplies::kUnknown:
        unknown = true;
        break;
      case PolicyApplies::kNo:
        break;
    }
  }
  if (unknown) {
    throw ApiError::Unsupported(
        session_user.has_value()
            ? "reading a table whose row access policies grant group, domain or federated members"
            : "reading a table with row access policies without --session-user");
  }
  if (filters.empty()) {
    return {.filter = "FALSE"};
  }
  std::string filter = filters.front();
  for (size_t i = 1; i < filters.size(); ++i) {
    filter += " OR " + filters.at(i);
  }
  return {.filter = filter};
}

bool HasTrueFilterAccess(const std::vector<RowAccessPolicy>& policies,
                         const std::optional<std::string>& session_user) {
  bool unknown = false;
  for (const RowAccessPolicy& policy : policies) {
    if (!policy.true_filter) {
      continue;
    }
    switch (GranteesApply(policy.grantees, session_user)) {
      case PolicyApplies::kYes:
        return true;
      case PolicyApplies::kUnknown:
        unknown = true;
        break;
      case PolicyApplies::kNo:
        break;
    }
  }
  if (unknown) {
    throw ApiError::Unsupported(
        session_user.has_value()
            ? "TRUE filter access granted to group, domain or federated members"
            : "TRUE filter access without --session-user");
  }
  return false;
}

json RowAccessPolicyJson(const TableReference& table, const RowAccessPolicy& policy) {
  const auto time = [](int64_t micros) {
    return absl::FormatTime("%Y-%m-%dT%H:%M:%E6SZ", absl::FromUnixMicros(micros),
                            absl::UTCTimeZone());
  };
  return {
      {
          "rowAccessPolicyReference",
          {
              {"projectId", table.project_id},
              {"datasetId", table.dataset_id},
              {"tableId", table.table_id},
              {"policyId", policy.policy_id},
          },
      },
      {"filterPredicate", policy.filter_predicate},
      {"creationTime", time(policy.creation_time)},
      {"lastModifiedTime", time(policy.last_modified_time)},
  };
}

json RowAccessPolicyRecord(const RowAccessPolicy& policy) {
  return {
      {"policyId", policy.policy_id},         {"filterPredicate", policy.filter_predicate},
      {"filterSql", policy.filter_sql},       {"trueFilter", policy.true_filter},
      {"grantees", policy.grantees},          {"columns", policy.columns},
      {"creationTime", policy.creation_time}, {"lastModifiedTime", policy.last_modified_time},
  };
}

RowAccessPolicy ParseRowAccessPolicyRecord(const json& record) {
  return {
      .policy_id = record.value("policyId", ""),
      .filter_predicate = record.value("filterPredicate", ""),
      .filter_sql = record.value("filterSql", "FALSE"),
      .true_filter = record.value("trueFilter", false),
      .grantees = record.value("grantees", std::vector<std::string>{}),
      .columns = record.value("columns", std::vector<std::string>{}),
      .creation_time = record.value("creationTime", int64_t{0}),
      .last_modified_time = record.value("lastModifiedTime", int64_t{0}),
  };
}

}  // namespace bigquery_emulator_duckdb
