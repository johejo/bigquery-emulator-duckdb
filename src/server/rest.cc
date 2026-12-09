#include "src/server/rest.h"

#include <sys/socket.h>  // IWYU pragma: keep

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "absl/log/absl_log.h"
#include "absl/synchronization/mutex.h"
#include "nlohmann/json.hpp"
#include "src/api_error.h"
#include "src/emulator.h"
#include "src/httplib.h"
#include "src/logging.h"
#include "src/references.h"
#include "src/row_access_policy.h"
#include "src/server/requests.h"
#include "src/server/resources.h"
#include "src/server/routes.h"
#include "src/table_metadata.h"
#include "src/temporary_files.h"

namespace bigquery_emulator_duckdb {
namespace {

using nlohmann::json;

// The path prefix of the BigQuery REST API, below the API root.
constexpr std::string_view kApiPrefix = "/bigquery/v2";

// The path of resumable upload sessions, below the API root.
constexpr std::string_view kResumablePath = "/resumable/upload/bigquery/v2/projects/";

}  // namespace

using namespace server;

class RestServer::Impl {
 public:
  Impl(Emulator& emulator, RestServer& server) : emulator_(emulator), server_(server) {
    // cpp-httplib defaults to SO_REUSEPORT, which lets distinct emulator instances share a
    // listener and receive each other's requests. Allow rebinding after shutdown, but keep
    // an active listener exclusive.
    // glibc defines these macros in a private header; sys/socket.h is the public interface.
    http_.set_socket_options([](auto socket) {
      httplib::set_socket_opt(socket, SOL_SOCKET, SO_REUSEADDR, 1);  // NOLINT(misc-include-cleaner)
    });
    // A handler and the logger run on the thread that read the request.
    http_.set_pre_routing_handler([this](const httplib::Request&, httplib::Response&) {
      SetLogRequest(++requests_);
      return httplib::Server::HandlerResponse::Unhandled;
    });
    http_.set_logger([](const httplib::Request& request, const httplib::Response& response) {
      ABSL_LOG(INFO) << request.method << " " << request.path << " -> " << response.status;
    });
    http_.set_exception_handler([](const httplib::Request&, httplib::Response& response,
                                   const std::exception_ptr& exception) {
      std::string message;
      try {
        std::rethrow_exception(exception);
      } catch (const std::exception& error) {
        message = error.what();
      } catch (...) {
        message = "Internal error";
      }
      ABSL_LOG(ERROR) << message;
      response.status = 500;
      response.set_content(ErrorBody(ApiError::Internal(message)).dump(), "application/json");
    });
    RegisterRoutes();
  }

  httplib::Server& http() { return http_; }

 private:
  using Handler = std::function<json(const httplib::Request&, httplib::Response&)>;

  // Serves the discovery document's method `id` with `handler`, which handles the query
  // parameters `accepted`; see CheckQueryParameters.
  //
  // Every method is served twice: under the /bigquery/v2 prefix that the REST API uses, and
  // directly under the root. A client pointed at the emulator with an endpoint override replaces
  // the whole API base path, prefix included, and then asks for /projects/... —
  // option.WithEndpoint in the Go client works that way. Media uploads are served at their own
  // paths.
  void Route(std::string_view id, std::vector<std::string> accepted,
             const httplib::Server::Handler& handler) {
    ApiMethod method = FindApiMethod(id);
    const auto unknown = std::ranges::find_if(
        accepted, [&method](const std::string& name) { return !method.parameters.contains(name); });
    if (unknown != accepted.end()) {
      throw std::logic_error(std::string(id) + " has no query parameter " + *unknown);
    }
    // The cpp-httplib function that serves the method's HTTP method.
    using Serve =
        httplib::Server& (httplib::Server::*)(const std::string&, httplib::Server::Handler);
    Serve serve = nullptr;
    if (method.http_method == "GET") {
      serve = &httplib::Server::Get;
    } else if (method.http_method == "POST") {
      serve = &httplib::Server::Post;
    } else if (method.http_method == "PUT") {
      serve = &httplib::Server::Put;
    } else if (method.http_method == "PATCH") {
      serve = &httplib::Server::Patch;
    } else if (method.http_method == "DELETE") {
      serve = &httplib::Server::Delete;
    } else {
      throw std::logic_error("Cannot route " + std::string(id) + " over " + method.http_method);
    }
    std::vector<std::string> patterns = {std::string(kApiPrefix) + method.path, method.path};
    patterns.insert(patterns.end(), method.upload_paths.begin(), method.upload_paths.end());
    // Shared by the handlers of every pattern.
    struct CheckedRoute {
      ApiMethod method;
      std::vector<std::string> accepted;
      httplib::Server::Handler handler;
    };
    const auto route = std::make_shared<const CheckedRoute>(CheckedRoute{
        .method = std::move(method),
        .accepted = std::move(accepted),
        .handler = handler,
    });
    const httplib::Server::Handler checked = [route, this](const httplib::Request& request,
                                                           httplib::Response& response) {
      try {
        CheckQueryParameters(route->method, route->accepted, request);
        if (request.path_params.contains("projectId")) {
          httplib::Request normalized = request;
          normalized.path_params["projectId"] =
              emulator_.ResolveProject(Param(request, "projectId"));
          route->handler(normalized, response);
        } else {
          route->handler(request, response);
        }
      } catch (const ApiError& error) {
        WriteError(response, error);
        return;
      }
    };
    for (const std::string& pattern : patterns) {
      (http_.*serve)(pattern, checked);
    }
  }

  static void WriteError(httplib::Response& response, const ApiError& error, bool details = true) {
    if (error.http_status() >= 500) {
      ABSL_LOG(ERROR) << error.what();
    }
    response.status = error.http_status();
    response.set_content(ErrorBody(error, details).dump(), "application/json");
  }

  // Wraps a rowAccessPolicies handler, whose errors have no errors array in BigQuery's answers.
  static httplib::Server::Handler PolicyJson(Handler handler) {
    return [handler = std::move(handler)](const httplib::Request& request,
                                          httplib::Response& response) {
      try {
        response.set_content(handler(request, response).dump(), "application/json");
      } catch (const ApiError& error) {
        WriteError(response, error, /*details=*/false);
      } catch (const json::exception& error) {
        // A field of the wrong type.
        WriteError(response, ApiError::Invalid(std::string("Invalid request: ") + error.what()),
                   /*details=*/false);
      }
    };
  }

  // Runs a handler and maps ApiError to BigQuery's error format.
  static void Respond(httplib::Response& response, const std::function<void()>& handler) {
    try {
      handler();
    } catch (const ApiError& error) {
      WriteError(response, error);
    }
  }

  // Wraps a handler so that it returns JSON.
  static httplib::Server::Handler Json(Handler handler) {
    return [handler = std::move(handler)](const httplib::Request& request,
                                          httplib::Response& response) {
      Respond(response,
              [&] { response.set_content(handler(request, response).dump(), "application/json"); });
    };
  }

  // Wraps a handler that answers 204 No Content. A 204 response has no body; sending one corrupts
  // the next response on the connection.
  static httplib::Server::Handler NoContent(std::function<void(const httplib::Request&)> handler) {
    return [handler = std::move(handler)](const httplib::Request& request,
                                          httplib::Response& response) {
      Respond(response, [&] {
        handler(request);
        response.status = 204;
      });
    };
  }

  void RegisterRoutes() {
    // Patterns without path parameters are regular expressions in cpp-httplib, so "$" needs
    // escaping.
    http_.Get(R"(/\$discovery/rest)", [this](const httplib::Request&, httplib::Response& response) {
      json document = Discovery();
      const std::string root = server_.root_url() + "/";
      document["rootUrl"] = root;
      document["mtlsRootUrl"] = root;
      document["baseUrl"] = root + "bigquery/v2/";
      response.set_content(document.dump(), "application/json");
    });

    Route("bigquery.projects.list", {"maxResults", "pageToken"},
          Json([this](const httplib::Request& request, httplib::Response&) {
            ListPage page = ParseListPage(request);
            if (!request.has_param("maxResults") || request.get_param_value("maxResults").empty()) {
              page.max_results = 50;
            }
            return ProjectList(emulator_.ListProjects(), page);
          }));
    Route("bigquery.projects.getServiceAccount", {},
          Json([this](const httplib::Request& request, httplib::Response&) {
            return ServiceAccountResponse(emulator_.ListProjects(), Param(request, "projectId"));
          }));

    // jobs
    Route("bigquery.jobs.query", {},
          Json([this](const httplib::Request& request, httplib::Response&) {
            const JobsQuery query = ParseQuery(Param(request, "projectId"), ParseBody(request));
            return QueryResponse(*emulator_.RunQuery(query.query), query.page);
          }));
    // Ignores timeoutMs, since jobs finish before they are inserted, and
    // formatOptions.timestampOutputFormat.
    Route("bigquery.jobs.getQueryResults",
          {
              "formatOptions.timestampOutputFormat",
              "formatOptions.useInt64Timestamp",
              "location",
              "maxResults",
              "pageToken",
              "startIndex",
              "timeoutMs",
          },
          Json([this](const httplib::Request& request, httplib::Response&) {
            const auto job = emulator_.GetJob(Param(request, "projectId"), Param(request, "jobId"),
                                              LocationParam(request));
            return GetQueryResultsResponse(*job, ParseResultPage(request));
          }));
    const auto insert_job =
        Json([this](const httplib::Request& request, httplib::Response& response) {
          const std::string project = Param(request, "projectId");
          // The resumable upload path opens a session whatever its query string says.
          if (IsResumableUpload(request) || request.path.starts_with(kResumablePath)) {
            return StartResumableUpload(project, ParseBody(request), response);
          }
          if (IsMultipartUpload(request)) {
            MediaUpload const upload = ParseMultipartUpload(request);
            return RunUploadedLoad(ParseLoadInsert(project, upload.metadata), upload.content);
          }
          return std::visit([this](const auto& job) { return JobResource(*Run(job)); },
                            ParseJobInsert(project, ParseBody(request)));
        });
    Route("bigquery.jobs.insert", {}, insert_job);
    http_.Put(std::string(kResumablePath) + ":projectId/jobs/:upload",
              Json([this](const httplib::Request& request, httplib::Response&) {
                return RunUploadedLoad(TakeResumableUpload(request), request.body);
              }));
    // Ignores allUsers: every job is the caller's.
    Route("bigquery.jobs.list",
          {
              "allUsers",
              "maxCreationTime",
              "maxResults",
              "minCreationTime",
              "pageToken",
              "parentJobId",
              "projection",
              "stateFilter",
          },
          Json([this](const httplib::Request& request, httplib::Response&) {
            const JobListRequest list = ParseJobList(request);
            return JobList(emulator_.ListJobs(Param(request, "projectId")), list);
          }));
    Route("bigquery.jobs.get", {"location"},
          Json([this](const httplib::Request& request, httplib::Response&) {
            return JobResource(*emulator_.GetJob(Param(request, "projectId"),
                                                 Param(request, "jobId"), LocationParam(request)));
          }));
    Route("bigquery.jobs.cancel", {"location"},
          Json([this](const httplib::Request& request, httplib::Response&) {
            return JobCancelResponse(*emulator_.GetJob(
                Param(request, "projectId"), Param(request, "jobId"), LocationParam(request)));
          }));
    Route("bigquery.jobs.delete", {"location"}, NoContent([this](const httplib::Request& request) {
            emulator_.DeleteJob(Param(request, "projectId"), Param(request, "jobId"),
                                LocationParam(request));
          }));

    // datasets
    Route("bigquery.datasets.list", {"all", "filter", "maxResults", "pageToken"},
          Json([this](const httplib::Request& request, httplib::Response&) {
            const DatasetFilter filters = ParseDatasetFilter(request);
            const std::string project = Param(request, "projectId");
            std::vector<DatasetListEntry> datasets = emulator_.ListDatasetEntries(project);
            // Datasets whose names start with an underscore are hidden unless `all` asks for them.
            if (!QueryParamBool(request, "all")) {
              std::erase_if(datasets, [](const DatasetListEntry& entry) {
                return entry.dataset_id.starts_with('_');
              });
            }
            std::erase_if(datasets, [&filters](const DatasetListEntry& entry) {
              return std::ranges::any_of(filters, [&entry](const auto& filter) {
                const auto& [key, value] = filter;
                const auto label = entry.metadata.labels.find(key);
                return label == entry.metadata.labels.end() || (value && label->second != *value);
              });
            });
            return DatasetList(project, datasets, ParseListPage(request));
          }));
    // The datasets methods ignore accessPolicyVersion, datasetView and updateMode, which select
    // access controls the emulator does not keep.
    Route("bigquery.datasets.insert", {"accessPolicyVersion"},
          Json([this](const httplib::Request& request, httplib::Response&) {
            const DatasetInsertRequest insert =
                ParseDatasetInsert(Param(request, "projectId"), ParseBody(request));
            emulator_.CreateDataset(insert.dataset, insert.metadata);
            return DatasetResource(insert.dataset, emulator_.GetDataset(insert.dataset));
          }));
    Route("bigquery.datasets.get", {"accessPolicyVersion", "datasetView"},
          Json([this](const httplib::Request& request, httplib::Response&) {
            const DatasetReference dataset =
                emulator_.ResolveDatasetReference(DatasetFromPath(request));
            return DatasetResource(dataset, emulator_.GetDataset(dataset));
          }));
    // datasets.patch and datasets.update differ as tables.patch and tables.update do; see
    // UpdateDatasetMetadata.
    const auto update_dataset = [this](bool patch) {
      return Json([this, patch](const httplib::Request& request, httplib::Response&) {
        const DatasetReference dataset =
            emulator_.ResolveDatasetReference(DatasetFromPath(request));
        const json body = ParseDatasetUpdate(ParseBody(request), patch);
        DatasetMetadata metadata = emulator_.GetDataset(dataset);
        UpdateDatasetMetadata(metadata, body, patch);
        emulator_.UpdateDataset(dataset, metadata);
        return DatasetResource(dataset, emulator_.GetDataset(dataset));
      });
    };
    Route("bigquery.datasets.patch", {"accessPolicyVersion", "updateMode"},
          update_dataset(/*patch=*/true));
    Route("bigquery.datasets.update", {"accessPolicyVersion", "updateMode"},
          update_dataset(/*patch=*/false));
    Route("bigquery.datasets.delete", {"deleteContents"},
          NoContent([this](const httplib::Request& request) {
            emulator_.DeleteDataset(DatasetFromPath(request),
                                    QueryParamBool(request, "deleteContents"));
          }));

    // tables
    Route("bigquery.tables.list", {"maxResults", "pageToken"},
          Json([this](const httplib::Request& request, httplib::Response&) {
            const DatasetReference dataset = DatasetFromPath(request);
            return TableList(dataset, emulator_.ListTableEntries(dataset), ParseListPage(request));
          }));
    Route(
        "bigquery.tables.insert", {},
        Json([this](const httplib::Request& request, httplib::Response&) {
          const TableInsertRequest insert =
              ParseTableInsert(DatasetFromPath(request), ParseBody(request));
          if (insert.view.has_value()) {
            return TableResource(emulator_.CreateView(insert.table, *insert.view, insert.metadata,
                                                      insert.materialized));
          }
          return TableResource(emulator_.CreateTable(insert.table, insert.schema, insert.metadata));
        }));
    Route("bigquery.tables.get", {"selectedFields", "view"},
          Json([this](const httplib::Request& request, httplib::Response&) {
            const TableGetRequest get = ParseTableGet(request);
            return TableGetResource(emulator_.GetTable(TableFromPath(request), get.storage_stats),
                                    get);
          }));
    // tables.patch and tables.update differ in which fields BigQuery keeps when the request leaves
    // them out; see UpdateTableMetadata. The emulator keeps the schema and view for both.
    const auto update_table = [this](bool patch) {
      return Json([this, patch](const httplib::Request& request, httplib::Response&) {
        const TableReference table = TableFromPath(request);
        const TableUpdateRequest update = ParseTableUpdate(ParseBody(request), patch);
        TableMetadata metadata = emulator_.GetTable(table, /*include_row_count=*/false).metadata;
        // Clients that send back the whole resource, as tables.update takes it, repeat the
        // definition of an external table, which the emulator does not change.
        if (const auto& config = update.external_data_configuration) {
          std::optional<GcsExternalData> given =
              TableMetadataFromJson(json{{"externalDataConfiguration", *config}}).external_data;
          if (given.has_value() && metadata.external_data.has_value()) {
            given->given_schema = metadata.external_data->given_schema;
          }
          if (given != metadata.external_data) {
            throw ApiError::Unsupported("changing externalDataConfiguration");
          }
        }
        UpdateTableMetadata(metadata, update.resource, patch);
        return TableResource(emulator_.UpdateTable(
            table, update.schema, update.view, metadata,
            update.resource.value("defaultRoundingMode", json()) == "ROUNDING_MODE_UNSPECIFIED"));
      });
    };
    // Both ignore autodetect_schema.
    Route("bigquery.tables.patch", {"autodetect_schema"}, update_table(/*patch=*/true));
    Route("bigquery.tables.update", {"autodetect_schema"}, update_table(/*patch=*/false));
    Route("bigquery.tables.delete", {}, NoContent([this](const httplib::Request& request) {
            emulator_.DeleteTable(TableFromPath(request));
          }));
    Route("bigquery.routines.insert", {},
          Json([this](const httplib::Request& request, httplib::Response&) {
            return RoutineResource(emulator_.WriteRoutine(
                ParseRoutine(DatasetFromPath(request), ParseBody(request), "routines.insert"),
                /*update=*/false));
          }));
    Route("bigquery.routines.update", {},
          Json([this](const httplib::Request& request, httplib::Response&) {
            if (request.has_header("If-Match")) {
              throw ApiError::Unsupported("conditional routine updates");
            }
            const RoutineReference reference = RoutineFromPath(request);
            Routine routine = ParseRoutine(
                {.project_id = reference.project_id, .dataset_id = reference.dataset_id},
                ParseBody(request), "routines.update");
            if (routine.reference.routine_id != reference.routine_id) {
              throw ApiError::Invalid("Routine reference does not match the request path");
            }
            return RoutineResource(emulator_.WriteRoutine(std::move(routine), /*update=*/true));
          }));
    Route("bigquery.routines.list", {"maxResults", "pageToken", "filter", "readMask"},
          Json([this](const httplib::Request& request, httplib::Response&) {
            return RoutineList(emulator_.ListRoutines(DatasetFromPath(request)),
                               ParseRoutineList(request));
          }));
    Route("bigquery.routines.get", {},
          Json([this](const httplib::Request& request, httplib::Response&) {
            return RoutineResource(emulator_.GetRoutine(RoutineFromPath(request)));
          }));
    Route("bigquery.routines.delete", {}, NoContent([this](const httplib::Request& request) {
            emulator_.DeleteRoutine(RoutineFromPath(request));
          }));

    // rowAccessPolicies: insert and update take grantees, which BigQuery keeps in IAM rather than
    // in the resource; update replaces them, with none when it leaves them out.
    const auto policy_path = [](const httplib::Request& request) {
      return std::pair(TableFromPath(request), Param(request, "policyId"));
    };
    const auto write_policy = [this, policy_path](bool update) {
      return PolicyJson(
          [this, policy_path, update](const httplib::Request& request, httplib::Response&) {
            const TableReference table = TableFromPath(request);
            const json body = ParseBody(request);
            const json reference = body.value("rowAccessPolicyReference", json::object());
            const std::string policy_id =
                update ? policy_path(request).second : reference.value("policyId", "");
            if (policy_id.empty()) {
              throw ApiError::Required("rowAccessPolicyReference.policyId");
            }
            // BigQuery writes the policy as DDL, which a missing filter makes a syntax error.
            return RowAccessPolicyJson(
                table, emulator_.WriteRowAccessPolicy(
                           table, policy_id, body.value("filterPredicate", std::string()),
                           body.value("grantees", std::vector<std::string>{}), update));
          });
    };
    Route("bigquery.rowAccessPolicies.insert", {}, write_policy(/*update=*/false));
    Route("bigquery.rowAccessPolicies.update", {}, write_policy(/*update=*/true));
    Route("bigquery.rowAccessPolicies.list", {"pageSize", "pageToken"},
          PolicyJson([this](const httplib::Request& request, httplib::Response&) {
            const TableReference table = TableFromPath(request);
            return RowAccessPolicyList(table, emulator_.ListRowAccessPolicies(table),
                                       ParseRowAccessPolicyList(request));
          }));
    Route("bigquery.rowAccessPolicies.get", {},
          PolicyJson([this, policy_path](const httplib::Request& request, httplib::Response&) {
            const auto [table, policy_id] = policy_path(request);
            return RowAccessPolicyJson(table, emulator_.GetRowAccessPolicy(table, policy_id));
          }));
    Route("bigquery.rowAccessPolicies.delete", {"force"},
          PolicyJson([this, policy_path](const httplib::Request& request, httplib::Response&) {
            const auto [table, policy_id] = policy_path(request);
            emulator_.DeleteRowAccessPolicies(table, {policy_id}, QueryParamBool(request, "force"));
            return json::object();
          }));
    Route("bigquery.rowAccessPolicies.batchDelete", {},
          PolicyJson([this](const httplib::Request& request, httplib::Response&) {
            const json body = ParseBody(request);
            const auto ids = body.value("policyIds", std::vector<std::string>{});
            if (ids.empty()) {
              throw ApiError::Required("policyIds");
            }
            emulator_.DeleteRowAccessPolicies(TableFromPath(request), ids,
                                              body.value("force", false));
            return json::object();
          }));

    // Ignores formatOptions.timestampOutputFormat.
    Route("bigquery.tabledata.list",
          {
              "formatOptions.timestampOutputFormat",
              "formatOptions.useInt64Timestamp",
              "maxResults",
              "pageToken",
              "selectedFields",
              "startIndex",
          },
          Json([this](const httplib::Request& request, httplib::Response&) {
            const TableReference table = TableFromPath(request);
            const ResultPage page = ParseResultPage(request);
            const auto data = emulator_.ListTableData(table, page.start_index, page.max_results,
                                                      request.get_param_value("selectedFields"));
            return TableDataList(data.result, data.total_rows, page);
          }));
    Route("bigquery.tabledata.insertAll", {},
          Json([this](const httplib::Request& request, httplib::Response&) {
            const InsertAllRequest insert = ParseInsertAll(ParseBody(request));
            return InsertAllResponse(emulator_.InsertTableData(TableFromPath(request), insert.rows,
                                                               insert.skip_invalid_rows,
                                                               insert.ignore_unknown_values));
          }));
  }

  std::shared_ptr<const Job> Run(const QueryRequest& request) {
    return emulator_.RunQuery(request);
  }
  std::shared_ptr<const Job> Run(const LoadRequest& request) { return emulator_.RunLoad(request); }
  std::shared_ptr<const Job> Run(const CopyRequest& request) { return emulator_.RunCopy(request); }
  std::shared_ptr<const Job> Run(const ExtractRequest& request) {
    return emulator_.RunExtract(request);
  }

  // Loads `content`, the media of an upload, as `request` describes.
  json RunUploadedLoad(LoadRequest request, std::string_view content) {
    TemporaryFiles files;
    request.load.configuration["sourceUris"] = json::array({files.Write(content)});
    return JobResource(*emulator_.RunLoad(request));
  }

  // Opens a resumable upload session for the load job `metadata` and points the client at it.
  json StartResumableUpload(const std::string& project, const json& metadata,
                            httplib::Response& response) {
    LoadRequest request = ParseLoadInsert(project, metadata);
    std::string id;
    {
      absl::MutexLock const lock(uploads_mutex_);
      id = std::to_string(next_upload_id_++);
      uploads_.emplace(id, std::move(request));
    }
    response.set_header("Location",
                        server_.root_url() + std::string(kResumablePath) + project + "/jobs/" + id);
    return json::object();
  }

  // Closes the request's upload session and returns the load job it was opened for.
  LoadRequest TakeResumableUpload(const httplib::Request& request) {
    const std::string project = emulator_.ResolveProject(Param(request, "projectId"));
    const std::string id = Param(request, "upload");
    absl::MutexLock const lock(uploads_mutex_);
    const auto it = uploads_.find(id);
    if (it == uploads_.end() || it->second.project_id != project) {
      throw ApiError::NotFound("Upload session not found");
    }
    LoadRequest load = std::move(it->second);
    uploads_.erase(it);
    return load;
  }

  Emulator& emulator_;
  RestServer& server_;
  httplib::Server http_;
  // The number of requests read so far, which identifies each in the log.
  std::atomic<uint64_t> requests_ = 0;
  absl::Mutex uploads_mutex_;
  std::unordered_map<std::string, LoadRequest> uploads_;
  uint64_t next_upload_id_ = 1;
};

RestServer::RestServer(Emulator& emulator, std::string host, int port)
    : impl_(std::make_unique<Impl>(emulator, *this)),
      host_(std::move(host)),
      requested_port_(port) {}

RestServer::~RestServer() = default;

bool RestServer::Bind() {
  if (requested_port_ < 0 || requested_port_ > 65535) {
    return false;
  }
  if (requested_port_ == 0) {
    port_ = impl_->http().bind_to_any_port(host_);
    return port_ > 0;
  }
  if (!impl_->http().bind_to_port(host_, requested_port_)) {
    return false;
  }
  port_ = requested_port_;
  return true;
}

bool RestServer::Serve() {
  try {
    return impl_->http().listen_after_bind();
  } catch (...) {
    impl_->http().decommission();
    throw;
  }
}

bool RestServer::WaitUntilReady() {
  impl_->http().wait_until_ready();
  return impl_->http().is_running();
}

void RestServer::Stop() { impl_->http().stop(); }

std::string RestServer::root_url() const {
  std::string host = host_;
  if (host == "0.0.0.0") {
    host = "127.0.0.1";
  }
  if (host == "::") {
    host = "::1";
  }
  if (host.find(':') != std::string::npos && !host.starts_with('[')) {
    host = "[" + host + "]";
  }
  return "http://" + host + ":" + std::to_string(port_);
}

}  // namespace bigquery_emulator_duckdb
