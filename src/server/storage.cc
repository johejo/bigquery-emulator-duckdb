#include "src/server/storage.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "absl/log/absl_log.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_join.h"
#include "absl/synchronization/mutex.h"
#include "google/cloud/bigquery/storage/v1/storage.grpc.pb.h"
#include "google/cloud/bigquery/storage/v1/storage.pb.h"
#include "google/cloud/bigquery/storage/v1/stream.pb.h"
#include "google/cloud/bigquery/storage/v1/table.pb.h"
#include "google/protobuf/descriptor.pb.h"
#include "google/protobuf/timestamp.pb.h"
#include "google/protobuf/util/time_util.h"
#include "grpc/impl/channel_arg_names.h"
#include "grpcpp/security/server_credentials.h"
#include "grpcpp/server.h"
#include "grpcpp/server_builder.h"
#include "grpcpp/server_context.h"
#include "grpcpp/support/status.h"
#include "grpcpp/support/sync_stream.h"
#include "nlohmann/json.hpp"
#include "src/api_error.h"
#include "src/change_data_capture.h"
#include "src/emulator.h"
#include "src/field_schema.h"
#include "src/project.h"
#include "src/references.h"
#include "src/server/storage_arrow.h"
#include "src/server/storage_codec.h"
#include "src/storage_read_codec.h"
#include "src/storage_snapshot.h"

namespace bigquery_emulator_duckdb {
namespace {

namespace pb = google::cloud::bigquery::storage::v1;
using nlohmann::json;
using Clock = std::chrono::system_clock;

class RpcError : public std::runtime_error {
 public:
  RpcError(grpc::StatusCode code, const std::string& message)
      : std::runtime_error(message), code_(code) {}
  [[nodiscard]] grpc::Status status() const { return {code_, what()}; }

 private:
  grpc::StatusCode code_;
};

// An error that ends an AppendRows connection rather than answering one of its requests, as
// BigQuery ends one whose destination cannot be appended to.
class ConnectionError : public RpcError {
 public:
  using RpcError::RpcError;
};

// The name of the first REQUIRED field holding NULL in a decoded row, searching the fields of
// each non-NULL STRUCT. BigQuery names a nested field without its parents. What it reports in a
// repeated STRUCT is not known, so those are left to the destination's own checks.
std::optional<std::string> RequiredNull(const json& row, const std::vector<FieldSchema>& schema) {
  for (const auto& field : schema) {
    const auto found = row.find(field.name);
    if (found == row.end()) {
      continue;
    }
    if (found->is_null()) {
      if (field.mode == FieldMode::kRequired) {
        return field.name;
      }
    } else if (field.type == FieldType::kRecord && field.mode != FieldMode::kRepeated) {
      if (auto nested = RequiredNull(*found, field.fields)) {
        return nested;
      }
    }
  }
  return std::nullopt;
}

[[noreturn]] void Fail(grpc::StatusCode code, const std::string& message) {
  throw RpcError(code, message);
}

template <typename F>
grpc::Status Guard(F&& body) {
  try {
    std::forward<F>(body)();
    return grpc::Status::OK;
  } catch (const RpcError& error) {
    return error.status();
  } catch (const ApiError& error) {
    const std::string message = error.what();
    const grpc::StatusCode code = error.http_status() == 404   ? grpc::StatusCode::NOT_FOUND
                                  : error.http_status() == 409 ? grpc::StatusCode::ALREADY_EXISTS
                                  : error.http_status() == 403 ? grpc::StatusCode::PERMISSION_DENIED
                                  : error.http_status() >= 500 ? grpc::StatusCode::INTERNAL
                                  : message.find("does not support") != std::string::npos
                                      ? grpc::StatusCode::UNIMPLEMENTED
                                      : grpc::StatusCode::INVALID_ARGUMENT;
    if (code == grpc::StatusCode::INTERNAL) {
      ABSL_LOG(ERROR) << message;
    }
    return {code, message};
  } catch (const std::exception& error) {
    ABSL_LOG(ERROR) << error.what();
    return {grpc::StatusCode::INTERNAL, error.what()};
  }
}

std::vector<std::string> Parts(std::string_view name) {
  std::vector<std::string> parts;
  while (true) {
    const size_t slash = name.find('/');
    const auto part = name.substr(0, slash);
    if (part.empty()) {
      Fail(grpc::StatusCode::INVALID_ARGUMENT, "Invalid resource name");
    }
    parts.emplace_back(part);
    if (slash == std::string_view::npos) {
      break;
    }
    name.remove_prefix(slash + 1);
  }
  return parts;
}

TableReference ParseTable(const Emulator& emulator, std::string_view name) {
  const auto parts = Parts(name);
  if (parts.size() != 6 || parts.at(0) != "projects" || parts.at(2) != "datasets" ||
      parts.at(4) != "tables") {
    Fail(grpc::StatusCode::INVALID_ARGUMENT,
         "Expected projects/{project}/datasets/{dataset}/tables/{table}");
  }
  return {
      .project_id = emulator.ResolveProject(parts.at(1)),
      .dataset_id = parts.at(3),
      .table_id = parts.at(5),
  };
}

// The error of an AppendRows response whose rows `stream` rejects, as BigQuery words it.
std::string RowErrors(const std::string& stream) {
  return "Errors found while processing rows. Please refer to the row_errors field for details. "
         "The list may not be complete because of the size limitations. Entity: " +
         stream;
}

std::string TablePath(const TableReference& table) {
  return "projects/" + table.project_id + "/datasets/" + table.dataset_id + "/tables/" +
         table.table_id;
}

void Timestamp(google::protobuf::Timestamp* out, Clock::time_point time) {
  const auto micros =
      std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count();
  out->set_seconds(micros / 1000000);
  out->set_nanos(static_cast<int32_t>((micros % 1000000) * 1000));
}

std::string NewId() {
  std::random_device random;
  std::string result;
  constexpr char hex[] = "0123456789abcdef";
  for (int i = 0; i < 4; ++i) {
    const auto word = random();
    for (unsigned shift = 0; shift < 32; shift += 4) {
      result += hex[(word >> shift) & 15U];
    }
  }
  return result;
}

// Retained rows and older writer descriptors remain valid after additions and relaxation.
// Other changes need explicit handling rather than silently discarding or converting fields.
void CheckSchemaChange(const std::vector<FieldSchema>& before,
                       const std::vector<FieldSchema>& after) {
  for (const auto& field : before) {
    const auto found = std::ranges::find(after, field.name, &FieldSchema::name);
    if (found == after.end() || found->type != field.type ||
        found->max_length != field.max_length ||
        (found->mode != field.mode &&
         (field.mode != FieldMode::kRequired || found->mode != FieldMode::kNullable))) {
      Fail(grpc::StatusCode::UNIMPLEMENTED,
           "Storage Write does not support this destination schema change");
    }
    CheckSchemaChange(field.fields, found->fields);
  }
  for (const auto& field : after) {
    if (field.mode == FieldMode::kRequired &&
        std::ranges::find(before, field.name, &FieldSchema::name) == before.end()) {
      Fail(grpc::StatusCode::UNIMPLEMENTED,
           "Storage Write does not support adding required destination fields");
    }
  }
}

// Rows staged before a field was added have no decoder-provided value. Freeze their
// NULL/empty-array values before publication, even if the new column later gains a default.
void CompleteRepeatedFields(json& row, const std::vector<FieldSchema>& schema) {
  for (const auto& field : schema) {
    const auto value = row.find(field.name);
    if (value == row.end()) {
      row[field.name] = field.mode == FieldMode::kRepeated ? json::array() : json(nullptr);
      continue;
    }
    if (field.type != FieldType::kRecord || value->is_null()) {
      continue;
    }
    if (field.mode == FieldMode::kRepeated) {
      for (auto& element : *value) {
        CompleteRepeatedFields(element, field.fields);
      }
    } else {
      CompleteRepeatedFields(*value, field.fields);
    }
  }
}

struct Snapshot {
  std::shared_ptr<const StorageSnapshot> rows;
  std::string schema;
  bool arrow = false;
  bool response_compression = false;
  StorageReadCompression buffer_compression = StorageReadCompression::kNone;
  Clock::time_point expiry;
};

struct ReadStream {
  std::shared_ptr<const Snapshot> snapshot;
  size_t begin = 0;
  size_t end = 0;
};

class ReadService final : public pb::BigQueryRead::Service {
 public:
  explicit ReadService(Emulator& emulator) : emulator_(emulator) {}

  grpc::Status CreateReadSession(grpc::ServerContext* /*context*/,
                                 const pb::CreateReadSessionRequest* request,
                                 pb::ReadSession* response) override {
    return Guard([&] {
      const auto parent = Parts(request->parent());
      if (parent.size() != 2 || parent.at(0) != "projects") {
        Fail(grpc::StatusCode::INVALID_ARGUMENT, "Expected projects/{project}");
      }
      const std::string project = emulator_.ResolveProject(parent.at(1));
      const auto& session = request->read_session();
      if (session.data_format() != pb::ARROW && session.data_format() != pb::AVRO) {
        Fail(grpc::StatusCode::INVALID_ARGUMENT, "data_format must be ARROW or AVRO");
      }
      if (request->max_stream_count() < 0 || request->max_stream_count() > 1000 ||
          request->preferred_min_stream_count() < 0 ||
          request->preferred_min_stream_count() > 1000 ||
          (request->max_stream_count() != 0 &&
           request->preferred_min_stream_count() > request->max_stream_count())) {
        Fail(grpc::StatusCode::INVALID_ARGUMENT, "Invalid read stream count");
      }
      if (session.trace_id().size() > 256) {
        Fail(grpc::StatusCode::INVALID_ARGUMENT, "trace_id exceeds 256 bytes");
      }
      std::optional<int64_t> snapshot_micros;
      if (session.table_modifiers().has_snapshot_time()) {
        using google::protobuf::util::TimeUtil;
        const auto& time = session.table_modifiers().snapshot_time();
        if (!TimeUtil::IsTimestampValid(time)) {
          Fail(grpc::StatusCode::INVALID_ARGUMENT, "Invalid Storage Read snapshot_time");
        }
        snapshot_micros = TimeUtil::TimestampToMicroseconds(time);
      }
      const auto& options = session.read_options();
      if ((session.data_format() == pb::ARROW && options.has_avro_serialization_options()) ||
          (session.data_format() == pb::AVRO && options.has_arrow_serialization_options())) {
        Fail(grpc::StatusCode::INVALID_ARGUMENT, "Serialization options do not match data_format");
      }
      if (options.arrow_serialization_options().picos_timestamp_precision() != 0 ||
          options.avro_serialization_options().picos_timestamp_precision() != 0) {
        Fail(grpc::StatusCode::UNIMPLEMENTED,
             "Storage Read does not support timestamp precision options");
      }
      const auto response_codec = options.response_compression_codec();
      const auto buffer_codec = options.arrow_serialization_options().buffer_compression();
      if ((response_codec != 0 &&
           response_codec != pb::ReadSession::TableReadOptions::RESPONSE_COMPRESSION_CODEC_LZ4) ||
          !pb::ArrowSerializationOptions::CompressionCodec_IsValid(buffer_codec)) {
        Fail(grpc::StatusCode::INVALID_ARGUMENT, "Invalid Storage Read compression codec");
      }
      if (response_codec != 0 && buffer_codec != 0) {
        Fail(grpc::StatusCode::INVALID_ARGUMENT,
             "Arrow buffer compression and response compression cannot be combined");
      }
      if (options.has_sample_percentage() ||
          options.avro_serialization_options().enable_display_name_attribute()) {
        Fail(grpc::StatusCode::UNIMPLEMENTED,
             "Storage Read does not support sampling or Avro display names");
      }
      const auto table = ParseTable(emulator_, session.table());
      const auto snapshot = std::make_shared<Snapshot>();
      snapshot->rows = emulator_.ReadStorageTable(
          table, {options.selected_fields().begin(), options.selected_fields().end()},
          options.row_restriction(), snapshot_micros);
      snapshot->arrow = session.data_format() == pb::ARROW;
      snapshot->response_compression = response_codec != 0;
      snapshot->buffer_compression = buffer_codec == pb::ArrowSerializationOptions::LZ4_FRAME
                                         ? StorageReadCompression::kLz4Frame
                                     : buffer_codec == pb::ArrowSerializationOptions::ZSTD
                                         ? StorageReadCompression::kZstd
                                         : StorageReadCompression::kNone;
      snapshot->schema = StorageReadSchema(snapshot->rows->schema(), snapshot->arrow);
      snapshot->expiry = Clock::now() + std::chrono::hours(6);
      const std::string location = emulator_
                                       .GetDataset(DatasetReference{
                                           .project_id = table.project_id,
                                           .dataset_id = table.dataset_id,
                                       })
                                       .Location();
      response->set_name("projects/" + project + "/locations/" + location + "/sessions/" + NewId());
      response->set_table(TablePath(table));
      response->set_data_format(session.data_format());
      *response->mutable_read_options() = options;
      if (session.has_table_modifiers()) {
        *response->mutable_table_modifiers() = session.table_modifiers();
      }
      response->set_trace_id(session.trace_id());
      Timestamp(response->mutable_expire_time(), snapshot->expiry);
      response->set_estimated_row_count(static_cast<int64_t>(snapshot->rows->row_count()));
      if (snapshot->arrow) {
        response->mutable_arrow_schema()->set_serialized_schema(snapshot->schema);
      } else {
        response->mutable_avro_schema()->set_schema(snapshot->schema);
      }
      const size_t count = std::min<size_t>(std::max(1, request->max_stream_count()),
                                            std::max<size_t>(1, snapshot->rows->row_count()));
      absl::MutexLock const lock(mutex_);
      std::erase_if(streams_, [](const auto& stream) {
        return stream.second.snapshot->expiry <= Clock::now();
      });
      for (size_t i = 0; i < count; ++i) {
        const std::string name = response->name() + "/streams/" + std::to_string(i);
        response->add_streams()->set_name(name);
        streams_.emplace(name, ReadStream{
                                   .snapshot = snapshot,
                                   .begin = snapshot->rows->row_count() * i / count,
                                   .end = snapshot->rows->row_count() * (i + 1) / count,
                               });
      }
    });
  }

  grpc::Status ReadRows(grpc::ServerContext* context, const pb::ReadRowsRequest* request,
                        grpc::ServerWriter<pb::ReadRowsResponse>* writer) override {
    return Guard([&] {
      ReadStream stream;
      {
        absl::MutexLock const lock(mutex_);
        stream = Lookup(request->read_stream());
      }
      if (request->has_arrow_serialization_options()) {
        Fail(grpc::StatusCode::UNIMPLEMENTED,
             "Storage Read does not support ReadRows serialization options");
      }
      const size_t length = stream.end - stream.begin;
      if (request->offset() < 0 || std::cmp_greater(request->offset(), length)) {
        Fail(grpc::StatusCode::OUT_OF_RANGE, "Read offset is outside the stream");
      }
      size_t position = stream.begin + static_cast<size_t>(request->offset());
      bool first = true;
      while (first || position < stream.end) {
        if (context->IsCancelled()) {
          Fail(grpc::StatusCode::CANCELLED, "ReadRows cancelled");
        }
        size_t count = std::min<size_t>(1024, stream.end - position);
        std::string bytes;
        while (true) {
          try {
            bytes = stream.snapshot->rows->ReadRows(position, count, stream.snapshot->arrow,
                                                    stream.snapshot->buffer_compression);
          } catch (const std::range_error& error) {
            Fail(grpc::StatusCode::OUT_OF_RANGE, "there was an error operating on '" +
                                                     request->read_stream() + "': " + error.what());
          }
          if (bytes.size() <= size_t{4} * 1024 * 1024 || count <= 1) {
            break;
          }
          count /= 2;
        }
        if (bytes.size() > size_t{128} * 1024 * 1024) {
          Fail(grpc::StatusCode::RESOURCE_EXHAUSTED, "A row exceeds the 128 MB ReadRows limit");
        }
        pb::ReadRowsResponse response;
        response.set_row_count(static_cast<int64_t>(count));
        if (stream.snapshot->response_compression) {
          std::string compressed = CompressStorageReadResponse(bytes);
          response.set_uncompressed_byte_size(
              compressed.empty() ? -1 : static_cast<int64_t>(bytes.size()));
          if (!compressed.empty()) {
            bytes = std::move(compressed);
          }
        }
        if (stream.snapshot->arrow) {
          response.mutable_arrow_record_batch()->set_serialized_record_batch(std::move(bytes));
          if (first) {
            response.mutable_arrow_schema()->set_serialized_schema(stream.snapshot->schema);
          }
        } else {
          response.mutable_avro_rows()->set_serialized_binary_rows(std::move(bytes));
          if (first) {
            response.mutable_avro_schema()->set_schema(stream.snapshot->schema);
          }
        }
        auto* progress = response.mutable_stats()->mutable_progress();
        progress->set_at_response_start(length == 0 ? 1
                                                    : static_cast<double>(position - stream.begin) /
                                                          static_cast<double>(length));
        progress->set_at_response_end(length == 0
                                          ? 1
                                          : static_cast<double>(position + count - stream.begin) /
                                                static_cast<double>(length));
        response.mutable_throttle_state()->set_throttle_percent(0);
        if (!writer->Write(response)) {
          Fail(grpc::StatusCode::CANCELLED, "ReadRows closed");
        }
        first = false;
        position += count;
      }
    });
  }

  grpc::Status SplitReadStream(grpc::ServerContext* /*context*/,
                               const pb::SplitReadStreamRequest* request,
                               pb::SplitReadStreamResponse* response) override {
    return Guard([&] {
      if (!std::isfinite(request->fraction()) || request->fraction() <= 0 ||
          request->fraction() >= 1) {
        Fail(grpc::StatusCode::INVALID_ARGUMENT, "Split fraction must be between zero and one");
      }
      absl::MutexLock const lock(mutex_);
      const ReadStream stream = Lookup(request->name());
      const size_t length = stream.end - stream.begin;
      if (length < 2) {
        return;
      }
      const size_t middle =
          stream.begin +
          std::clamp<size_t>(static_cast<size_t>(static_cast<double>(length) * request->fraction()),
                             1, length - 1);
      const std::string parent = request->name().substr(0, request->name().rfind('/') + 1);
      const std::string primary = parent + NewId();
      const std::string remainder = parent + NewId();
      streams_.emplace(
          primary, ReadStream{.snapshot = stream.snapshot, .begin = stream.begin, .end = middle});
      streams_.emplace(remainder,
                       ReadStream{.snapshot = stream.snapshot, .begin = middle, .end = stream.end});
      response->mutable_primary_stream()->set_name(primary);
      response->mutable_remainder_stream()->set_name(remainder);
    });
  }

 private:
  ReadStream Lookup(const std::string& name) {
    const auto stream = streams_.find(name);
    if (stream == streams_.end() || stream->second.snapshot->expiry <= Clock::now()) {
      Fail(grpc::StatusCode::NOT_FOUND, "Read stream not found or expired: " + name);
    }
    return stream->second;
  }
  Emulator& emulator_;
  absl::Mutex mutex_;
  std::unordered_map<std::string, ReadStream> streams_;
};

pb::TableFieldSchema::Type StorageType(FieldType type) {
  switch (type) {
    case FieldType::kString:
      return pb::TableFieldSchema::STRING;
    case FieldType::kBytes:
      return pb::TableFieldSchema::BYTES;
    case FieldType::kInteger:
      return pb::TableFieldSchema::INT64;
    case FieldType::kFloat:
      return pb::TableFieldSchema::DOUBLE;
    case FieldType::kBoolean:
      return pb::TableFieldSchema::BOOL;
    case FieldType::kNumeric:
      return pb::TableFieldSchema::NUMERIC;
    case FieldType::kBigNumeric:
      return pb::TableFieldSchema::BIGNUMERIC;
    case FieldType::kDate:
      return pb::TableFieldSchema::DATE;
    case FieldType::kTime:
      return pb::TableFieldSchema::TIME;
    case FieldType::kDatetime:
      return pb::TableFieldSchema::DATETIME;
    case FieldType::kTimestamp:
      return pb::TableFieldSchema::TIMESTAMP;
    case FieldType::kRecord:
      return pb::TableFieldSchema::STRUCT;
    case FieldType::kGeography:
      return pb::TableFieldSchema::GEOGRAPHY;
    case FieldType::kJson:
      return pb::TableFieldSchema::JSON;
    case FieldType::kInterval:
      return pb::TableFieldSchema::INTERVAL;
    case FieldType::kRange:
      return pb::TableFieldSchema::RANGE;
  }
  Fail(grpc::StatusCode::INTERNAL, "Unknown table field type");
}

void StorageField(pb::TableFieldSchema* out, const FieldSchema& field) {
  out->set_name(field.name);
  out->set_type(StorageType(field.type));
  out->set_mode(field.mode == FieldMode::kRepeated   ? pb::TableFieldSchema::REPEATED
                : field.mode == FieldMode::kRequired ? pb::TableFieldSchema::REQUIRED
                                                     : pb::TableFieldSchema::NULLABLE);
  out->set_description(field.description);
  if (field.max_length) {
    out->set_max_length(*field.max_length);
  }
  if (field.precision) {
    out->set_precision(*field.precision);
  }
  if (field.scale) {
    out->set_scale(*field.scale);
  }
  out->set_default_value_expression(field.default_value_expression);
  if (field.range_element_type) {
    out->mutable_range_element_type()->set_type(StorageType(*field.range_element_type));
  }
  for (const auto& child : field.fields) {
    StorageField(out->add_fields(), child);
  }
}

struct WriteState {
  pb::WriteStream metadata;
  TableReference table;
  std::vector<FieldSchema> schema;
  int64_t storage_id = 0;
  int64_t count = 0;
  int64_t published = 0;
  json staged = json::array();
  bool finalized = false;
  bool active = false;
};

class WriteService final : public pb::BigQueryWrite::Service {
 public:
  explicit WriteService(Emulator& emulator) : emulator_(emulator) {}

  grpc::Status CreateWriteStream(grpc::ServerContext* /*context*/,
                                 const pb::CreateWriteStreamRequest* request,
                                 pb::WriteStream* response) override {
    return Guard([&] {
      const auto type = request->write_stream().type();
      if (type != pb::WriteStream::COMMITTED && type != pb::WriteStream::PENDING &&
          type != pb::WriteStream::BUFFERED) {
        Fail(grpc::StatusCode::INVALID_ARGUMENT,
             "Write stream type must be COMMITTED, PENDING or BUFFERED");
      }
      if (request->write_stream().write_mode() != pb::WriteStream::WRITE_MODE_UNSPECIFIED &&
          request->write_stream().write_mode() != pb::WriteStream::INSERT) {
        Fail(grpc::StatusCode::UNIMPLEMENTED, "Storage Write does not support this write_mode");
      }
      const auto table = ParseTable(emulator_, request->parent());
      const auto info = DestinationInfo(table);
      auto state = NewStream(info, TablePath(table) + "/streams/" + NewId(), type);
      *response = state->metadata;
      absl::MutexLock const lock(mutex_);
      streams_.emplace(state->metadata.name(), std::move(state));
    });
  }

  grpc::Status GetWriteStream(grpc::ServerContext* /*context*/,
                              const pb::GetWriteStreamRequest* request,
                              pb::WriteStream* response) override {
    return Guard([&] {
      if (request->view() != pb::WRITE_STREAM_VIEW_UNSPECIFIED && request->view() != pb::BASIC &&
          request->view() != pb::FULL) {
        Fail(grpc::StatusCode::INVALID_ARGUMENT, "Invalid write stream view");
      }
      absl::MutexLock const lock(mutex_);
      const auto state = Get(request->name());
      if (IsDefault(state->metadata.name()) && !state->metadata.has_create_time()) {
        Fail(grpc::StatusCode::UNIMPLEMENTED,
             "Creation time is unknown for this table from an older emulator version");
      }
      *response = state->metadata;
      if (request->view() != pb::FULL) {
        response->clear_table_schema();
      } else {
        response->mutable_table_schema()->clear_fields();
        const auto info = DestinationInfo(state->table);
        for (const auto& field : info.schema) {
          StorageField(response->mutable_table_schema()->add_fields(), field);
        }
      }
    });
  }

  grpc::Status AppendRows(
      grpc::ServerContext* context,
      grpc::ServerReaderWriter<pb::AppendRowsResponse, pb::AppendRowsRequest>* rpc) override {
    Connection connection(*this);
    pb::AppendRowsRequest request;
    while (rpc->Read(&request)) {
      pb::AppendRowsResponse response;
      bool ends = false;
      grpc::Status status = Guard([&] {
        try {
          Append(request, connection, response);
        } catch (const ConnectionError&) {
          ends = true;
          throw;
        }
      });
      if (ends) {
        return status;
      }
      if (!status.ok()) {
        response.mutable_error()->set_code(status.error_code());
        response.mutable_error()->set_message(status.error_message());
      }
      // BigQuery names the stream only in answers to requests that name it.
      response.set_write_stream(request.write_stream());
      if (!rpc->Write(response)) {
        return {grpc::StatusCode::CANCELLED, "AppendRows closed"};
      }
      request.Clear();
    }
    return context->IsCancelled()
               ? grpc::Status(grpc::StatusCode::CANCELLED, "AppendRows cancelled")
               : grpc::Status::OK;
  }

  grpc::Status FinalizeWriteStream(grpc::ServerContext* /*context*/,
                                   const pb::FinalizeWriteStreamRequest* request,
                                   pb::FinalizeWriteStreamResponse* response) override {
    return Guard([&] {
      absl::MutexLock const lock(mutex_);
      const auto state = Get(request->name());
      if (IsDefault(state->metadata.name())) {
        Fail(grpc::StatusCode::INVALID_ARGUMENT, "Cannot finalize the default stream");
      }
      state->finalized = true;
      response->set_row_count(state->count);
    });
  }

  grpc::Status FlushRows(grpc::ServerContext* /*context*/, const pb::FlushRowsRequest* request,
                         pb::FlushRowsResponse* response) override {
    return Guard([&] {
      absl::MutexLock const lock(mutex_);
      const auto state = Get(request->write_stream());
      if (state->metadata.type() != pb::WriteStream::BUFFERED) {
        Fail(grpc::StatusCode::INVALID_ARGUMENT, "FlushRows requires a BUFFERED stream");
      }
      const int64_t offset = request->has_offset() ? request->offset().value() : state->count - 1;
      if (offset < -1 || offset >= state->count || (request->has_offset() && offset < 0)) {
        Fail(grpc::StatusCode::OUT_OF_RANGE, "Flush offset is outside the stream");
      }
      if (offset >= state->published) {
        const auto size = static_cast<size_t>(offset + 1 - state->published);
        json rows = json::array_t(state->staged.begin(),
                                  state->staged.begin() + static_cast<json::difference_type>(size));
        const auto errors =
            emulator_.WriteStorageRows(state->table, state->schema, rows, state->storage_id);
        if (!errors.empty()) {
          Fail(grpc::StatusCode::INVALID_ARGUMENT, errors.front().message);
        }
        state->staged.erase(state->staged.begin(),
                            state->staged.begin() + static_cast<json::difference_type>(size));
        state->published = offset + 1;
      }
      response->set_offset(state->published - 1);
    });
  }

  grpc::Status BatchCommitWriteStreams(grpc::ServerContext* /*context*/,
                                       const pb::BatchCommitWriteStreamsRequest* request,
                                       pb::BatchCommitWriteStreamsResponse* response) override {
    return Guard([&] {
      const auto table = ParseTable(emulator_, request->parent());
      const auto info = DestinationInfo(table);
      if (request->write_streams().empty()) {
        Fail(grpc::StatusCode::INVALID_ARGUMENT, "write_streams must not be empty");
      }
      absl::MutexLock const lock(mutex_);
      std::vector<std::shared_ptr<WriteState>> states;
      std::unordered_map<std::string, bool> seen;
      for (const auto& name : request->write_streams()) {
        std::shared_ptr<WriteState> state;
        const auto status = Guard([&] { state = Get(name); });
        auto code = pb::StorageError::STORAGE_ERROR_CODE_UNSPECIFIED;
        std::string message;
        if (!status.ok()) {
          code = pb::StorageError::STREAM_NOT_FOUND;
          message = status.error_message();
        } else if (TablePath(state->table) != TablePath(table)) {
          code = pb::StorageError::INVALID_STREAM_STATE;
          message = "Stream belongs to another table";
        } else if (state->metadata.type() != pb::WriteStream::PENDING) {
          code = pb::StorageError::INVALID_STREAM_TYPE;
          message = "Only PENDING streams can be committed";
        } else if (state->metadata.has_commit_time()) {
          code = pb::StorageError::STREAM_ALREADY_COMMITTED;
          message = "Stream was already committed";
        } else if (!state->finalized) {
          code = pb::StorageError::INVALID_STREAM_STATE;
          message = "Stream must be finalized before commit";
        }
        if (!seen.emplace(state ? state->metadata.name() : name, true).second) {
          Fail(grpc::StatusCode::INVALID_ARGUMENT, "Duplicate stream in commit request");
        }
        if (code != pb::StorageError::STORAGE_ERROR_CODE_UNSPECIFIED) {
          auto* error = response->add_stream_errors();
          error->set_entity(name);
          error->set_code(code);
          error->set_error_message(message);
        } else {
          states.push_back(std::move(state));
        }
      }
      if (!response->stream_errors().empty()) {
        return;
      }
      json rows = json::array();
      for (const auto& state : states) {
        for (const auto& row : state->staged) {
          rows.push_back(row);
        }
      }
      const auto errors = emulator_.WriteStorageRows(table, info.schema, rows, info.storage_id);
      if (!errors.empty()) {
        Fail(grpc::StatusCode::INVALID_ARGUMENT, errors.front().message);
      }
      Timestamp(response->mutable_commit_time(), Clock::now());
      for (const auto& state : states) {
        *state->metadata.mutable_commit_time() = response->commit_time();
        state->published = state->count;
        state->staged.clear();
      }
    });
  }

 private:
  static bool IsDefault(std::string_view name) { return name.ends_with("/streams/_default"); }

  struct Connection {
    explicit Connection(WriteService& owner) : service(owner) {}
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    ~Connection() {
      if (lease) {
        absl::MutexLock const lock(service.mutex_);
        lease->active = false;
      }
    }
    WriteService& service;
    std::string name;
    google::protobuf::DescriptorProto descriptor;
    std::string schema;
    int64_t storage_id = 0;
    bool default_missing = false;
    std::unique_ptr<StorageProtoDecoder> decoder;
    std::string arrow_schema;
    std::unique_ptr<StorageArrowDecoder> arrow_decoder;
    std::shared_ptr<WriteState> lease;
    // Whether the connection writes UPSERT and DELETE rows rather than inserts, once its first
    // row decided it.
    std::optional<bool> upserts;
  };

  // The table that a stream writes to, or the default stream `appended` appends to. BigQuery names
  // a snapshot by its project number in the messages that reject it, and ends the AppendRows
  // connection that appends to one.
  TableInfo DestinationInfo(const TableReference& table, const std::string& appended = "") {
    TableInfo info = emulator_.GetTable(table, false);
    if (info.view_query) {
      Fail(grpc::StatusCode::INVALID_ARGUMENT, "Cannot write to a logical view");
    }
    if (info.metadata.external_data) {
      Fail(grpc::StatusCode::UNIMPLEMENTED, "Storage Write of external tables is not supported");
    }
    if (info.metadata.snapshot.has_value()) {
      const std::string name =
          ProjectNumber(table.project_id) + ":" + table.dataset_id + "." + table.table_id;
      if (!appended.empty()) {
        throw ConnectionError(
            grpc::StatusCode::INVALID_ARGUMENT,
            "The destination table `" + name + "` is non-appendable Entity: " + appended);
      }
      Fail(grpc::StatusCode::INVALID_ARGUMENT,
           "Can not create stream metadata for table " + name +
               " with type SNAPSHOT. Allowed type: TABLE, BIGLAKE with streaming. Entity: " +
               TablePath(table));
    }
    return info;
  }

  // The project number of `project`, or its ID for a project registered without one.
  [[nodiscard]] std::string ProjectNumber(const std::string& project) const {
    const std::vector<Project>& projects = emulator_.ListProjects();
    const auto registered = std::ranges::find(projects, project, &Project::project_id);
    return registered != projects.end() && registered->numeric_id.has_value()
               ? *registered->numeric_id
               : project;
  }

  static std::shared_ptr<WriteState> NewStream(const TableInfo& info, const std::string& name,
                                               pb::WriteStream::Type type) {
    auto state = std::make_shared<WriteState>();
    state->table = info.reference;
    state->schema = info.schema;
    state->storage_id = info.storage_id;
    state->metadata.set_name(name);
    state->metadata.set_type(type);
    state->metadata.set_write_mode(pb::WriteStream::INSERT);
    state->metadata.set_location(info.location);
    if (!IsDefault(name)) {
      Timestamp(state->metadata.mutable_create_time(), Clock::now());
    } else if (info.metadata.creation_time != 0) {
      Timestamp(state->metadata.mutable_create_time(),
                Clock::time_point(std::chrono::milliseconds(info.metadata.creation_time)));
    }
    if (type == pb::WriteStream::COMMITTED && state->metadata.has_create_time()) {
      *state->metadata.mutable_commit_time() = state->metadata.create_time();
    }
    for (const auto& field : info.schema) {
      StorageField(state->metadata.mutable_table_schema()->add_fields(), field);
    }
    return state;
  }

  // Caller holds mutex_. Re-check destination identity so an old stream cannot write into a
  // new table that reused the same name, and a recreated table gets a fresh default stream.
  std::shared_ptr<WriteState> Get(const std::string& name) {
    const auto parts = Parts(name);
    if (parts.size() != 8 || parts.at(6) != "streams") {
      Fail(grpc::StatusCode::INVALID_ARGUMENT, "Invalid write stream name");
    }
    const auto table = ParseTable(emulator_, name.substr(0, name.rfind("/streams/")));
    const std::string canonical = TablePath(table) + "/streams/" + parts.at(7);
    const auto info = DestinationInfo(table, canonical);
    auto found = streams_.find(canonical);
    if (IsDefault(canonical) &&
        (found == streams_.end() || found->second->storage_id != info.storage_id)) {
      streams_[canonical] = NewStream(info, canonical, pb::WriteStream::COMMITTED);
      found = streams_.find(canonical);
    }
    if (found == streams_.end() || found->second->storage_id != info.storage_id) {
      Fail(grpc::StatusCode::NOT_FOUND, "Write stream not found: " + name);
    }
    if (SchemaToJson(found->second->schema) != SchemaToJson(info.schema)) {
      CheckSchemaChange(found->second->schema, info.schema);
      for (auto& row : found->second->staged) {
        CompleteRepeatedFields(row, info.schema);
      }
      found->second->schema = info.schema;
    }
    return found->second;
  }

  // Checks the `_CHANGE_TYPE` of each of `rows`, third_party/bigquery_docs/change-data-capture.md,
  // against the connection's mode: its first row decides whether a default stream connection
  // writes inserts, as rows without a `_CHANGE_TYPE` do, or UPSERT and DELETE rows, which need a
  // primary key; an explicit stream writes only inserts. Returns whether `rows` are changes,
  // UPSERT and DELETE rows or INSERT rows with sequence numbers, whose `_CHANGE_TYPE` it spells in
  // capitals, and otherwise removes the pseudocolumns.
  bool CheckChangeTypes(json& rows, bool arrow, Connection& connection, const WriteState& state,
                        pb::AppendRowsResponse& response) {
    const std::string& name = state.metadata.name();
    const bool typed = !arrow && connection.decoder->WritesChanges();
    if (!arrow && connection.decoder->HasChangeColumns() && !typed) {
      Fail(grpc::StatusCode::UNIMPLEMENTED,
           "Storage Write does not support _CHANGE_SEQUENCE_NUMBER without _CHANGE_TYPE");
    }
    if (arrow && connection.upserts.value_or(false)) {
      Fail(grpc::StatusCode::UNIMPLEMENTED,
           "Storage Write does not support Arrow rows in a connection that writes UPSERT and "
           "DELETE rows");
    }
    const auto keyed = [&] { return !DestinationInfo(state.table).metadata.primary_key.empty(); };
    const auto require_key = [&] {
      if (!keyed()) {
        throw ConnectionError(grpc::StatusCode::INVALID_ARGUMENT,
                              "Create UPSERT stream is not supported for primary key disabled "
                              "table: " +
                                  ProjectNumber(state.table.project_id) + ":" +
                                  state.table.dataset_id + "." + state.table.table_id +
                                  " for now. Entity: " + name);
      }
    };
    if (connection.upserts.value_or(false)) {
      require_key();
    }
    for (size_t index = 0; index < rows.size(); ++index) {
      json& row = rows.at(index);
      const auto found = row.find(kChangeTypeColumn);
      const std::string value =
          found != row.end() && found->is_string() ? found->get<std::string>() : "";
      const std::optional<ChangeType> type =
          value.empty() ? ChangeType::kInsert : ParseChangeType(value);
      std::string error;
      if (!type.has_value()) {
        error = "The given value is not a valid CHANGE_TYPE: " + value;
      } else {
        if (!connection.upserts.has_value()) {
          connection.upserts = IsDefault(name) && *type != ChangeType::kInsert;
          if (*connection.upserts) {
            require_key();
          } else if (typed && !keyed()) {
            // What an explicit stream answers for an UPSERT or DELETE row here is not known.
            if (*type != ChangeType::kInsert) {
              Fail(grpc::StatusCode::UNIMPLEMENTED,
                   "Storage Write does not support UPSERT and DELETE rows in explicit streams of "
                   "tables without a primary key");
            }
            // A table without a primary key has no pseudocolumns, so BigQuery takes them for
            // fields its schema lacks.
            std::vector<std::string> extra;
            for (const auto& field : connection.descriptor.field()) {
              if (field.name() == kChangeTypeColumn || field.name() == kChangeSequenceColumn) {
                extra.push_back(absl::AsciiStrToLower(field.name()));
              }
            }
            throw ConnectionError(grpc::StatusCode::INVALID_ARGUMENT,
                                  "Input schema has more fields than BigQuery schema, extra "
                                  "fields: '" +
                                      absl::StrJoin(extra, ",") + "' Entity: " + name);
          }
        }
        if (*connection.upserts && *type == ChangeType::kInsert) {
          error = value.empty()
                      ? "Field value of _change_type cannot be empty."
                      : "The given value is not a valid CHANGE_TYPE in upsert mode: " + value;
        } else if (!*connection.upserts && *type != ChangeType::kInsert) {
          error = "The given value is not a valid CHANGE_TYPE in insert mode: " + value;
        } else if (*connection.upserts) {
          *found = *type == ChangeType::kUpsert ? "UPSERT" : "DELETE";
        }
      }
      if (!error.empty()) {
        auto* row_error = response.add_row_errors();
        row_error->set_index(static_cast<int64_t>(index));
        row_error->set_code(pb::RowError::FIELDS_ERROR);
        row_error->set_message(error);
      }
    }
    if (!response.row_errors().empty()) {
      Fail(grpc::StatusCode::INVALID_ARGUMENT, RowErrors(name));
    }
    if (connection.upserts.value_or(false)) {
      return true;
    }
    // BigQuery checks an INSERT row's sequence number and records it to order later changes to
    // its key.
    bool sequenced = false;
    for (size_t index = 0; index < rows.size(); ++index) {
      json& row = rows.at(index);
      if (const auto sequence = row.find(kChangeSequenceColumn);
          sequence != row.end() && sequence->is_string()) {
        const auto parsed = ParseChangeSequence(sequence->get<std::string>());
        if (const auto* message = std::get_if<std::string>(&parsed)) {
          auto* row_error = response.add_row_errors();
          row_error->set_index(static_cast<int64_t>(index));
          row_error->set_code(pb::RowError::FIELDS_ERROR);
          row_error->set_message(*message);
        }
        sequenced = true;
      }
    }
    if (!response.row_errors().empty()) {
      Fail(grpc::StatusCode::INVALID_ARGUMENT, RowErrors(name));
    }
    if (sequenced) {
      if (state.metadata.type() != pb::WriteStream::COMMITTED) {
        Fail(grpc::StatusCode::UNIMPLEMENTED,
             "Storage Write does not support _CHANGE_SEQUENCE_NUMBER in PENDING and BUFFERED "
             "streams");
      }
      for (json& row : rows) {
        row[std::string(kChangeTypeColumn)] = "INSERT";
      }
      return true;
    }
    for (json& row : rows) {
      row.erase(kChangeTypeColumn);
      row.erase(kChangeSequenceColumn);
    }
    return false;
  }

  // Appends one request's rows.
  void Append(const pb::AppendRowsRequest& request, Connection& connection,
              pb::AppendRowsResponse& response) {
    if (request.ByteSizeLong() >= size_t{20} * 1024 * 1024) {
      Fail(grpc::StatusCode::INVALID_ARGUMENT, "AppendRowsRequest must be smaller than 20 MB");
    }
    const bool arrow = request.has_arrow_rows();
    if (!arrow && !request.has_proto_rows()) {
      Fail(grpc::StatusCode::INVALID_ARGUMENT, "AppendRows requires row data");
    }
    absl::MutexLock const lock(mutex_);
    if (connection.name.empty() && request.write_stream().empty()) {
      Fail(grpc::StatusCode::INVALID_ARGUMENT, "The first request must specify write_stream");
    }
    const auto state =
        Get(request.write_stream().empty() ? connection.name : request.write_stream());
    const std::string& name = state->metadata.name();
    // BigQuery ends the connection when a later Arrow request sends a writer schema without
    // write_stream; whether it does so for one that repeats the schema is not known.
    if (arrow && request.write_stream().empty() && request.arrow_rows().has_writer_schema()) {
      throw ConnectionError(grpc::StatusCode::INVALID_ARGUMENT,
                            "Invalid stream name. Entity: " + name);
    }
    const bool changing = !connection.name.empty() && connection.name != name;
    if (changing && (!IsDefault(connection.name) || !IsDefault(name))) {
      Fail(grpc::StatusCode::INVALID_ARGUMENT,
           "Only default streams can switch destinations in an AppendRows connection");
    }
    if (state->finalized) {
      Fail(grpc::StatusCode::FAILED_PRECONDITION, "Write stream is finalized");
    }
    if (IsDefault(name) && request.has_offset()) {
      Fail(grpc::StatusCode::INVALID_ARGUMENT, "Offsets are not allowed on the default stream");
    }
    if (request.has_offset()) {
      const int64_t offset = request.offset().value();
      if (offset < 0 || offset > state->count) {
        Fail(grpc::StatusCode::OUT_OF_RANGE, "Append offset is outside the stream");
      }
      if (offset < state->count) {
        Fail(grpc::StatusCode::ALREADY_EXISTS, "Append offset was already written");
      }
    }
    if (request.default_missing_value_interpretation() !=
            pb::AppendRowsRequest::MISSING_VALUE_INTERPRETATION_UNSPECIFIED &&
        request.default_missing_value_interpretation() != pb::AppendRowsRequest::NULL_VALUE &&
        request.default_missing_value_interpretation() != pb::AppendRowsRequest::DEFAULT_VALUE) {
      Fail(grpc::StatusCode::INVALID_ARGUMENT, "Invalid missing value interpretation");
    }
    for (const auto& [field, interpretation] : request.missing_value_interpretations()) {
      const bool known = std::ranges::any_of(
          state->schema, [&](const auto& entry) { return entry.name == field; });
      if (!known || (interpretation != pb::AppendRowsRequest::NULL_VALUE &&
                     interpretation != pb::AppendRowsRequest::DEFAULT_VALUE)) {
        Fail(grpc::StatusCode::INVALID_ARGUMENT,
             "Invalid missing value interpretation for " + field);
      }
    }
    const bool first = connection.name.empty() || changing;
    if (!first && arrow != (connection.arrow_decoder != nullptr)) {
      Fail(grpc::StatusCode::UNIMPLEMENTED, "Changing row format for the current destination");
    }
    // BigQuery ends the RPC successfully, without answering or appending, at a later Arrow request
    // that changes the writer schema; clients reconnect with the new one.
    if (!first && arrow && request.arrow_rows().has_writer_schema() &&
        request.arrow_rows().writer_schema().serialized_schema() != connection.arrow_schema) {
      throw ConnectionError(grpc::StatusCode::OK, "");
    }
    if (first) {
      if (arrow ? !request.arrow_rows().has_writer_schema()
                : !request.proto_rows().has_writer_schema()) {
        Fail(grpc::StatusCode::INVALID_ARGUMENT, "The first request must include writer_schema");
      }
      if (!IsDefault(name) && state->active) {
        Fail(grpc::StatusCode::ALREADY_EXISTS,
             "A write stream can have only one active connection");
      }
    }
    const std::string schema = SchemaToJson(state->schema).dump();
    const bool schema_changed = !first && connection.schema != schema;
    if (arrow) {
      const auto& input = request.arrow_rows();
      const auto& wire = input.has_writer_schema() ? input.writer_schema().serialized_schema()
                                                   : connection.arrow_schema;
      if (first || schema_changed || wire != connection.arrow_schema) {
        try {
          auto decoder = std::make_unique<StorageArrowDecoder>(wire, state->schema);
          connection.arrow_schema = wire;
          connection.arrow_decoder = std::move(decoder);
        } catch (const StorageFieldMismatch& error) {
          // Unlike a protobuf mismatch, BigQuery answers this request and keeps the connection.
          Fail(grpc::StatusCode::INVALID_ARGUMENT,
               "The Arrow field mismatched with BigQuery field at '" + error.field +
                   "', the Arrow field type " + error.proto_type + ", BigQuery field type " +
                   std::string(FieldTypeName(error.type)) + " Entity: " + name);
        }
      }
    } else if (first || schema_changed ||
               (request.proto_rows().has_writer_schema() &&
                request.proto_rows().writer_schema().proto_descriptor().SerializeAsString() !=
                    connection.descriptor.SerializeAsString())) {
      const auto& descriptor = request.proto_rows().has_writer_schema()
                                   ? request.proto_rows().writer_schema().proto_descriptor()
                                   : connection.descriptor;
      try {
        auto decoder = std::make_unique<StorageProtoDecoder>(descriptor, state->schema);
        connection.descriptor = descriptor;
        connection.decoder = std::move(decoder);
        connection.arrow_decoder.reset();
      } catch (const StorageFieldMismatch& error) {
        throw ConnectionError(grpc::StatusCode::INVALID_ARGUMENT,
                              "The proto field mismatched with BigQuery field at " + error.field +
                                  ", the proto field type " + error.proto_type +
                                  ", BigQuery field type " +
                                  std::string(FieldTypeName(error.type)) + " Entity: " + name);
      }
    }
    if (first) {
      connection.name = name;
      connection.storage_id = state->storage_id;
      if (!IsDefault(name)) {
        state->active = true;
        connection.lease = state;
      }
    }
    if (schema_changed) {
      for (const auto& field : state->schema) {
        StorageField(response.mutable_updated_schema()->add_fields(), field);
      }
    }
    connection.schema = schema;
    if (connection.storage_id != state->storage_id) {
      Fail(grpc::StatusCode::NOT_FOUND, "The destination table was replaced");
    }
    if (request.default_missing_value_interpretation() !=
        pb::AppendRowsRequest::MISSING_VALUE_INTERPRETATION_UNSPECIFIED) {
      connection.default_missing =
          request.default_missing_value_interpretation() == pb::AppendRowsRequest::DEFAULT_VALUE;
    }
    std::unordered_map<std::string, bool> missing;
    for (const auto& [field, interpretation] : request.missing_value_interpretations()) {
      missing.emplace(field, interpretation == pb::AppendRowsRequest::DEFAULT_VALUE);
    }
    json rows = json::array();
    if (arrow) {
      rows = connection.arrow_decoder->Decode(request.arrow_rows().rows().serialized_record_batch(),
                                              connection.default_missing, missing);
      // BigQuery reports a NULL left in a REQUIRED field of an Arrow batch without a code.
      for (size_t i = 0; i < rows.size(); ++i) {
        if (const auto null = RequiredNull(rows.at(i), state->schema)) {
          auto* error = response.add_row_errors();
          error->set_index(static_cast<int64_t>(i));
          error->set_message("Error found in field (or sub-field) '" + *null + "': Field '" +
                             *null + "' is required but has null value.");
        }
      }
    }
    for (int i = 0; i < request.proto_rows().rows().serialized_rows_size(); ++i) {
      try {
        rows.push_back(connection.decoder->Decode(request.proto_rows().rows().serialized_rows(i),
                                                  connection.default_missing, missing));
      } catch (const ApiError& error) {
        auto* row = response.add_row_errors();
        row->set_index(i);
        row->set_code(pb::RowError::FIELDS_ERROR);
        row->set_message(error.what());
      }
    }
    if (!response.row_errors().empty()) {
      Fail(grpc::StatusCode::INVALID_ARGUMENT, RowErrors(name));
    }
    const bool upserts = CheckChangeTypes(rows, arrow, connection, *state, response);
    const bool staging = state->metadata.type() != pb::WriteStream::COMMITTED;
    const auto errors = upserts ? emulator_.WriteStorageChanges(state->table, state->schema, rows,
                                                                state->storage_id)
                                : emulator_.WriteStorageRows(state->table, state->schema, rows,
                                                             state->storage_id, staging);
    for (const auto& error : errors) {
      auto* row = response.add_row_errors();
      row->set_index(static_cast<int64_t>(error.index));
      row->set_code(pb::RowError::FIELDS_ERROR);
      row->set_message(error.message);
    }
    if (!errors.empty()) {
      Fail(grpc::StatusCode::INVALID_ARGUMENT, RowErrors(name));
    }
    if (!IsDefault(name)) {
      response.mutable_append_result()->mutable_offset()->set_value(state->count);
    } else {
      (void)response.mutable_append_result();
    }
    if (staging) {
      for (auto& row : rows) {
        state->staged.push_back(std::move(row));
      }
    }
    state->count += static_cast<int64_t>(rows.size());
    if (!staging) {
      state->published = state->count;
    }
  }

  Emulator& emulator_;
  absl::Mutex mutex_;
  std::unordered_map<std::string, std::shared_ptr<WriteState>> streams_;
};

std::string Endpoint(const std::string& host, int port) {
  const std::string address = host == "0.0.0.0" ? "127.0.0.1" : host == "::" ? "::1" : host;
  return (address.find(':') == std::string::npos ? address : "[" + address + "]") + ":" +
         std::to_string(port);
}

}  // namespace

class StorageServer::Impl {
 public:
  Impl(Emulator& emulator, std::string address, int requested)
      : read(emulator), write(emulator), host(std::move(address)), requested_port(requested) {}
  ReadService read;
  WriteService write;
  std::string host;
  int requested_port;
  int port = 0;
  std::unique_ptr<grpc::Server> server;
};

StorageServer::StorageServer(Emulator& emulator, std::string host, int port)
    : impl_(std::make_unique<Impl>(emulator, std::move(host), port)) {}

StorageServer::~StorageServer() {
  Stop();
  Wait();
}

bool StorageServer::Start() {
  if (impl_->requested_port < 0 || impl_->requested_port > 65535 || impl_->server) {
    return false;
  }
  grpc::ServerBuilder builder;
  builder.AddChannelArgument(GRPC_ARG_ALLOW_REUSEPORT, 0);
  builder.SetMaxReceiveMessageSize((20 * 1024 * 1024) + 1);
  builder.SetMaxSendMessageSize((128 * 1024 * 1024) + (1024 * 1024));
  const std::string address =
      (impl_->host.find(':') == std::string::npos ? impl_->host : "[" + impl_->host + "]") + ":" +
      std::to_string(impl_->requested_port);
  builder.AddListeningPort(address, grpc::InsecureServerCredentials(), &impl_->port);
  builder.RegisterService(&impl_->read);
  builder.RegisterService(&impl_->write);
  impl_->server = builder.BuildAndStart();
  return impl_->server != nullptr;
}

void StorageServer::Stop() {
  if (impl_->server) {
    impl_->server->Shutdown(Clock::now());
  }
}

void StorageServer::Wait() {
  if (impl_->server) {
    impl_->server->Wait();
  }
}

int StorageServer::port() const { return impl_->port; }
std::string StorageServer::endpoint() const { return Endpoint(impl_->host, impl_->port); }

}  // namespace bigquery_emulator_duckdb
