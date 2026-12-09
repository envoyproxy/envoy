#include "source/common/formatter/stream_info_formatter.h"

#include <string>

#include "source/common/common/random_generator.h"
#include "source/common/config/metadata.h"
#include "source/common/http/header_utility.h"
#include "source/common/http/headers.h"
#include "source/common/http/utility.h"
#include "source/common/json/json_utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stream_info/utility.h"
#include "source/common/version/version.h"

#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_replace.h"
#include "re2/re2.h"

namespace Envoy {
namespace Formatter {

namespace {

static const std::string DefaultUnspecifiedValueString = "-";

// Helper function to format a list of attempted upstream hosts.
// The extractor function converts each host to a string representation.
using HostStringExtractor =
    std::function<std::optional<std::string>(const Upstream::HostDescriptionConstSharedPtr&)>;

std::optional<std::string> formatUpstreamHostsAttempted(const StreamInfo::StreamInfo& stream_info,
                                                        const HostStringExtractor& extractor) {
  const auto opt_ref = stream_info.upstreamInfo();
  if (!opt_ref.has_value()) {
    return std::nullopt;
  }
  const auto& attempted_hosts = opt_ref->upstreamHostsAttempted();
  if (attempted_hosts.empty()) {
    return std::nullopt;
  }
  std::vector<std::string> results;
  results.reserve(attempted_hosts.size());
  for (const auto& host : attempted_hosts) {
    auto result = extractor(host);
    if (result.has_value() && !result->empty()) {
      results.push_back(std::move(*result));
    }
  }
  if (results.empty()) {
    return std::nullopt;
  }
  return absl::StrJoin(results, ",");
}

const re2::RE2& getSystemTimeFormatNewlinePattern() {
  CONSTRUCT_ON_FIRST_USE(re2::RE2, "%[-_0^#]*[1-9]*(E|O)?n");
}

absl::string_view detectedCloseTypeToString(StreamInfo::DetectedCloseType type) {
  switch (type) {
  case StreamInfo::DetectedCloseType::LocalReset:
    return "LocalReset";
  case StreamInfo::DetectedCloseType::RemoteReset:
    return "RemoteReset";
  case StreamInfo::DetectedCloseType::Normal:
    return "Normal";
  }
  return "";
}

Network::Address::InstanceConstSharedPtr
getUpstreamRemoteAddress(const StreamInfo::StreamInfo& stream_info) {
  auto opt_ref = stream_info.upstreamInfo();
  if (!opt_ref.has_value()) {
    return nullptr;
  }

  if (auto addr = opt_ref->upstreamRemoteAddress(); addr != nullptr) {
    return addr;
  }
  return nullptr;
}

} // namespace

MetadataFormatter::MetadataFormatter(absl::string_view filter_namespace,
                                     const std::vector<absl::string_view>& path,
                                     std::optional<size_t> max_length,
                                     MetadataFormatter::GetMetadataFunction get_func)
    : filter_namespace_(filter_namespace), path_(path.begin(), path.end()), max_length_(max_length),
      get_func_(get_func),
      only_truncate_string_(Runtime::runtimeFeatureEnabled(
          "envoy.reloadable_features.metadata_formatter_only_truncate_string")) {}

std::optional<std::string>
MetadataFormatter::formatMetadata(const envoy::config::core::v3::Metadata& metadata) const {
  Protobuf::Value value = formatMetadataValue(metadata);
  if (value.kind_case() == Protobuf::Value::kNullValue) {
    return std::nullopt;
  }

  std::string str;
  str.reserve(256);
  if (value.kind_case() == Protobuf::Value::kStringValue) {
    str = value.string_value();
  } else {
    Json::Utility::appendValueToString(value, str);
  }
  SubstitutionFormatUtils::truncate(str, max_length_);
  return str;
}

Protobuf::Value
MetadataFormatter::formatMetadataValue(const envoy::config::core::v3::Metadata& metadata) const {
  if (path_.empty()) {
    const auto filter_it = metadata.filter_metadata().find(filter_namespace_);
    if (filter_it == metadata.filter_metadata().end()) {
      return SubstitutionFormatUtils::unspecifiedValue();
    }
    Protobuf::Value output;
    output.mutable_struct_value()->CopyFrom(filter_it->second);
    return output;
  }

  const Protobuf::Value& val = Config::Metadata::metadataValue(&metadata, filter_namespace_, path_);
  if (val.kind_case() == Protobuf::Value::KindCase::KIND_NOT_SET) {
    return SubstitutionFormatUtils::unspecifiedValue();
  }

  if (max_length_.has_value()) {
    // Only string values are truncated. Structs and lists keep their structure, and non-string
    // scalars (numbers, booleans) keep their type because truncating their rendered form would
    // only produce a string that no longer represents the original value.
    const bool truncatable = only_truncate_string_
                                 ? val.kind_case() == Protobuf::Value::kStringValue
                                 : (val.kind_case() != Protobuf::Value::kStructValue &&
                                    val.kind_case() != Protobuf::Value::kListValue);

    if (truncatable) {
      std::string str;
      if (val.kind_case() == Protobuf::Value::kStringValue) {
        str = val.string_value();
      } else {
        Json::Utility::appendValueToString(val, str);
      }
      if (SubstitutionFormatUtils::truncate(str, max_length_)) {
        Protobuf::Value output;
        output.set_string_value(str);
        return output;
      }
    }
  }

  return val;
}

std::optional<std::string>
MetadataFormatter::format(const Context&, const StreamInfo::StreamInfo& stream_info) const {
  auto metadata = get_func_(stream_info);
  return (metadata != nullptr) ? formatMetadata(*metadata) : std::nullopt;
}

Protobuf::Value MetadataFormatter::formatValue(const Context&,
                                               const StreamInfo::StreamInfo& stream_info) const {
  auto metadata = get_func_(stream_info);
  if (metadata == nullptr) {
    return SubstitutionFormatUtils::unspecifiedValue();
  }
  return formatMetadataValue(*metadata);
}

bool MetadataFormatter::formatTo(std::string& sink, const Context& context,
                                 const StreamInfo::StreamInfo& stream_info) const {
  // TODO(wbpcode): To optimize the implementation in the future to avoid
  // unnecessary string copy or memory allocation.
  const auto value = format(context, stream_info);
  if (!value.has_value()) {
    return false;
  }
  sink.append(*value);
  return true;
}

void MetadataFormatter::formatValueTo(ValueSink& sink, const Context& context,
                                      const StreamInfo::StreamInfo& stream_info) const {
  // TODO(wbpcode): To optimize the implementation in the future to avoid
  // unnecessary string copy or memory allocation.
  const auto value = formatValue(context, stream_info);
  if (value.kind_case() == Protobuf::Value::kNullValue ||
      value.kind_case() == Protobuf::Value::KIND_NOT_SET) {
    return;
  }
  sink.addValue(value);
}

// TODO(glicht): Consider adding support for route/listener/cluster metadata as suggested by
// @htuch. See: https://github.com/envoyproxy/envoy/issues/3006
DynamicMetadataFormatter::DynamicMetadataFormatter(absl::string_view filter_namespace,
                                                   const std::vector<absl::string_view>& path,
                                                   std::optional<size_t> max_length)
    : MetadataFormatter(filter_namespace, path, max_length,
                        [](const StreamInfo::StreamInfo& stream_info) {
                          return &stream_info.dynamicMetadata();
                        }) {}

ClusterMetadataFormatter::ClusterMetadataFormatter(absl::string_view filter_namespace,
                                                   const std::vector<absl::string_view>& path,
                                                   std::optional<size_t> max_length)
    : MetadataFormatter(filter_namespace, path, max_length,
                        [](const StreamInfo::StreamInfo& stream_info)
                            -> const envoy::config::core::v3::Metadata* {
                          const auto cluster_info = stream_info.upstreamClusterInfo();
                          if (!cluster_info) {
                            return nullptr;
                          }
                          return &cluster_info->metadata();
                        }) {}

UpstreamHostMetadataFormatter::UpstreamHostMetadataFormatter(
    absl::string_view filter_namespace, const std::vector<absl::string_view>& path,
    std::optional<size_t> max_length)
    : MetadataFormatter(filter_namespace, path, max_length,
                        [](const StreamInfo::StreamInfo& stream_info)
                            -> const envoy::config::core::v3::Metadata* {
                          if (!stream_info.upstreamInfo().has_value()) {
                            return nullptr;
                          }
                          Upstream::HostDescriptionConstSharedPtr host =
                              stream_info.upstreamInfo()->upstreamHost();
                          if (host == nullptr) {
                            return nullptr;
                          }
                          return host->metadata().get();
                        }) {}

absl::StatusOr<std::unique_ptr<FilterStateFormatter>>
FilterStateFormatter::create(absl::string_view format, std::optional<size_t> max_length,
                             bool is_upstream) {
  absl::string_view key, serialize_type, field_name;
  static constexpr absl::string_view PLAIN_SERIALIZATION{"PLAIN"};
  static constexpr absl::string_view TYPED_SERIALIZATION{"TYPED"};
  static constexpr absl::string_view FIELD_SERIALIZATION{"FIELD"};

  SubstitutionFormatUtils::parseSubcommand(format, ':', key, serialize_type, field_name);
  if (key.empty()) {
    return absl::InvalidArgumentError("Invalid filter state configuration, key cannot be empty.");
  }

  if (serialize_type.empty()) {
    serialize_type = TYPED_SERIALIZATION;
  }
  if (serialize_type != PLAIN_SERIALIZATION && serialize_type != TYPED_SERIALIZATION &&
      serialize_type != FIELD_SERIALIZATION) {
    return absl::InvalidArgumentError("Invalid filter state serialize type, only "
                                      "support PLAIN/TYPED/FIELD.");
  }
  if ((serialize_type == FIELD_SERIALIZATION) ^ !field_name.empty()) {
    return absl::InvalidArgumentError("Invalid filter state serialize type, FIELD "
                                      "should be used with the field name.");
  }

  const bool serialize_as_string = serialize_type == PLAIN_SERIALIZATION;

  return std::unique_ptr<FilterStateFormatter>(
      new FilterStateFormatter(key, max_length, serialize_as_string, is_upstream, field_name));
}

absl::StatusOr<std::unique_ptr<FilterStateFormatter>>
FilterStateFormatter::createForTest(absl::string_view key, std::optional<size_t> max_length,
                                    bool serialize_as_string, bool is_upstream,
                                    absl::string_view field_name) {
  return std::unique_ptr<FilterStateFormatter>(
      new FilterStateFormatter(key, max_length, serialize_as_string, is_upstream, field_name));
}

FilterStateFormatter::FilterStateFormatter(absl::string_view key, std::optional<size_t> max_length,
                                           bool serialize_as_string, bool is_upstream,
                                           absl::string_view field_name)
    : key_(key), max_length_(max_length), is_upstream_(is_upstream) {
  if (!field_name.empty()) {
    format_ = FilterStateFormat::Field;
    field_name_ = std::string(field_name);
  } else if (serialize_as_string) {
    format_ = FilterStateFormat::String;
  } else {
    format_ = FilterStateFormat::Proto;
  }
}

const Envoy::StreamInfo::FilterState::Object*
FilterStateFormatter::filterState(const StreamInfo::StreamInfo& stream_info) const {
  const StreamInfo::FilterState* filter_state = nullptr;
  if (is_upstream_) {
    const OptRef<const StreamInfo::UpstreamInfo> upstream_info = stream_info.upstreamInfo();
    if (upstream_info) {
      filter_state = upstream_info->upstreamFilterState().get();
    }
  } else {
    filter_state = &stream_info.filterState();
  }

  if (filter_state) {
    return filter_state->getDataReadOnly<StreamInfo::FilterState::Object>(key_);
  }

  return nullptr;
}

struct StringFieldVisitor {
  std::optional<std::string> operator()(int64_t val) { return absl::StrCat(val); }
  std::optional<std::string> operator()(absl::string_view val) { return std::string(val); }
  std::optional<std::string> operator()(absl::monostate) { return {}; }
};

std::optional<std::string>
FilterStateFormatter::format(const Context&, const StreamInfo::StreamInfo& stream_info) const {
  const Envoy::StreamInfo::FilterState::Object* state = filterState(stream_info);
  if (!state) {
    return std::nullopt;
  }

  switch (format_) {
  case FilterStateFormat::String: {
    std::optional<std::string> plain_value = state->serializeAsString();
    if (plain_value.has_value()) {
      SubstitutionFormatUtils::truncate(plain_value.value(), max_length_);
      return plain_value.value();
    }
    return std::nullopt;
  }
  case FilterStateFormat::Proto: {
    ProtobufTypes::MessagePtr proto = state->serializeAsProto();
    if (proto == nullptr) {
      return std::nullopt;
    }

#if defined(ENVOY_ENABLE_FULL_PROTOS)
    std::string value;
    const auto status = Protobuf::util::MessageToJsonString(*proto, &value);
    if (!status.ok()) {
      // If the message contains an unknown Any (from WASM or Lua), MessageToJsonString will fail.
      // TODO(lizan): add support of unknown Any.
      return std::nullopt;
    }

    SubstitutionFormatUtils::truncate(value, max_length_);
    return value;
#else
    PANIC("FilterStateFormatter::format requires full proto support");
    return std::nullopt;
#endif
  }
  case FilterStateFormat::Field: {
    auto field_value = state->getField(field_name_);
    auto string_value = absl::visit(StringFieldVisitor(), field_value);
    if (!string_value) {
      return std::nullopt;
    }
    SubstitutionFormatUtils::truncate(string_value.value(), max_length_);
    return string_value;
  }
  default:
    return std::nullopt;
  }
}

Protobuf::Value FilterStateFormatter::formatValue(const Context&,
                                                  const StreamInfo::StreamInfo& stream_info) const {
  const Envoy::StreamInfo::FilterState::Object* state = filterState(stream_info);
  if (!state) {
    return SubstitutionFormatUtils::unspecifiedValue();
  }

  switch (format_) {
  case FilterStateFormat::String: {
    std::optional<std::string> plain_value = state->serializeAsString();
    if (plain_value.has_value()) {
      SubstitutionFormatUtils::truncate(plain_value.value(), max_length_);
      return ValueUtil::stringValue(plain_value.value());
    }
    return SubstitutionFormatUtils::unspecifiedValue();
  }
  case FilterStateFormat::Proto: {
    ProtobufTypes::MessagePtr proto = state->serializeAsProto();
    if (!proto) {
      return SubstitutionFormatUtils::unspecifiedValue();
    }

#ifdef ENVOY_ENABLE_YAML
    Protobuf::Value val;
    if (MessageUtil::jsonConvertValue(*proto, val)) {
      return val;
    }
#endif
    return SubstitutionFormatUtils::unspecifiedValue();
  }
  case FilterStateFormat::Field: {
    auto field_value = state->getField(field_name_);
    auto string_value = absl::visit(StringFieldVisitor(), field_value);
    if (!string_value) {
      return SubstitutionFormatUtils::unspecifiedValue();
    }
    SubstitutionFormatUtils::truncate(string_value.value(), max_length_);
    return ValueUtil::stringValue(string_value.value());
  }
  default:
    return SubstitutionFormatUtils::unspecifiedValue();
  }
}

bool FilterStateFormatter::formatTo(std::string& sink, const Context& context,
                                    const StreamInfo::StreamInfo& stream_info) const {
  const std::optional<std::string> value = format(context, stream_info);
  if (!value.has_value()) {
    return false;
  }
  sink.append(*value);
  return true;
}

void FilterStateFormatter::formatValueTo(ValueSink& sink, const Context& context,
                                         const StreamInfo::StreamInfo& stream_info) const {
  // Filter state can serialize as a proto, so the value is handed to the sink as one and the
  // sink decides how to render it.
  const Protobuf::Value value = formatValue(context, stream_info);
  if (value.kind_case() == Protobuf::Value::kNullValue ||
      value.kind_case() == Protobuf::Value::KIND_NOT_SET) {
    // Keep the sink unmodified if no value is extracted and the caller can decide how to
    // handle the missing value.
    return;
  }
  sink.addValue(value);
}

const absl::flat_hash_map<absl::string_view, CommonDurationFormatter::TimePointGetter>
    CommonDurationFormatter::KnownTimePointGetters{
        {FirstDownstreamRxByteReceived,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           return stream_info.startTimeMonotonic();
         }},
        {LastDownstreamHeaderRxByteReceived,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           const auto downstream_timing = stream_info.downstreamTiming();
           if (downstream_timing.has_value()) {
             return downstream_timing->lastDownstreamHeaderRxByteReceived();
           }
           return {};
         }},
        {LastDownstreamRxByteReceived,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           const auto downstream_timing = stream_info.downstreamTiming();
           if (downstream_timing.has_value()) {
             return downstream_timing->lastDownstreamRxByteReceived();
           }
           return {};
         }},
        {DownstreamConnectionBegin,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           const auto downstream_timing = stream_info.downstreamTiming();
           if (downstream_timing.has_value()) {
             const auto connection_begin = downstream_timing->downstreamConnectionBegin();
             if (connection_begin.has_value()) {
               return connection_begin;
             }
           }
           return stream_info.startTimeMonotonic();
         }},
        {DownstreamConnectionEnd,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           const auto downstream_timing = stream_info.downstreamTiming();
           if (downstream_timing.has_value()) {
             return downstream_timing->downstreamConnectionEnd();
           }
           return {};
         }},
        {UpstreamConnectStart,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           const auto upstream_info = stream_info.upstreamInfo();
           if (upstream_info.has_value()) {
             return upstream_info->upstreamTiming().upstream_connect_start_;
           }
           return {};
         }},
        {UpstreamConnectEnd,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           const auto upstream_info = stream_info.upstreamInfo();
           if (upstream_info.has_value()) {
             return upstream_info->upstreamTiming().upstream_connect_complete_;
           }
           return {};
         }},
        {UpstreamTLSConnectEnd,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           const auto upstream_info = stream_info.upstreamInfo();
           if (upstream_info.has_value()) {
             return upstream_info->upstreamTiming().upstream_handshake_complete_;
           }
           return {};
         }},
        {FirstUpstreamTxByteSent,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           const auto upstream_info = stream_info.upstreamInfo();
           if (upstream_info.has_value()) {
             return upstream_info->upstreamTiming().first_upstream_tx_byte_sent_;
           }
           return {};
         }},
        {LastUpstreamTxByteSent,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           const auto upstream_info = stream_info.upstreamInfo();
           if (upstream_info.has_value()) {
             return upstream_info->upstreamTiming().last_upstream_tx_byte_sent_;
           }
           return {};
         }},
        {FirstUpstreamRxByteReceived,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           const auto upstream_info = stream_info.upstreamInfo();
           if (upstream_info.has_value()) {
             return upstream_info->upstreamTiming().first_upstream_rx_byte_received_;
           }
           return {};
         }},
        {FirstUpstreamRxBodyReceived,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           const auto upstream_info = stream_info.upstreamInfo();
           if (upstream_info.has_value()) {
             return upstream_info->upstreamTiming().first_upstream_rx_body_byte_received_;
           }
           return {};
         }},
        {LastUpstreamRxByteReceived,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           const auto upstream_info = stream_info.upstreamInfo();
           if (upstream_info.has_value()) {
             return upstream_info->upstreamTiming().last_upstream_rx_byte_received_;
           }
           return {};
         }},
        {FirstDownstreamTxByteSent,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           const auto downstream_timing = stream_info.downstreamTiming();
           if (downstream_timing.has_value()) {
             return downstream_timing->firstDownstreamTxByteSent();
           }
           return {};
         }},
        {LastDownstreamTxByteSent,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           const auto downstream_timing = stream_info.downstreamTiming();
           if (downstream_timing.has_value()) {
             return downstream_timing->lastDownstreamTxByteSent();
           }
           return {};
         }},
        {DownstreamHandshakeStart,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           const auto downstream_timing = stream_info.downstreamTiming();
           if (downstream_timing.has_value()) {
             return downstream_timing->downstreamHandshakeStart();
           }
           return {};
         }},
        {DownstreamHandshakeEnd,
         [](const StreamInfo::StreamInfo& stream_info) -> std::optional<MonotonicTime> {
           const auto downstream_timing = stream_info.downstreamTiming();
           if (downstream_timing.has_value()) {
             return downstream_timing->downstreamHandshakeComplete();
           }
           return {};
         }},
    };

CommonDurationFormatter::TimePointGetter
CommonDurationFormatter::getTimePointGetterByName(absl::string_view name) {
  auto it = KnownTimePointGetters.find(name);
  if (it != KnownTimePointGetters.end()) {
    return it->second;
  }

  return [key = std::string(name)](const StreamInfo::StreamInfo& info) {
    const auto downstream_timing = info.downstreamTiming();
    if (downstream_timing.has_value()) {
      return downstream_timing->getValue(key);
    }
    return std::optional<MonotonicTime>{};
  };
}

absl::StatusOr<std::unique_ptr<CommonDurationFormatter>>
CommonDurationFormatter::create(absl::string_view sub_command) {
  // Split the sub_command by ':'.
  absl::InlinedVector<absl::string_view, 3> parsed_sub_commands = absl::StrSplit(sub_command, ':');

  if (parsed_sub_commands.size() < 2 || parsed_sub_commands.size() > 3) {
    return absl::InvalidArgumentError(
        fmt::format("Invalid common duration configuration: {}.", sub_command));
  }

  absl::string_view start = parsed_sub_commands[0];
  absl::string_view end = parsed_sub_commands[1];

  // Milliseconds is the default precision.
  DurationPrecision precision = DurationPrecision::Milliseconds;

  if (parsed_sub_commands.size() == 3) {
    absl::string_view precision_str = parsed_sub_commands[2];
    if (precision_str == MillisecondsPrecision) {
      precision = DurationPrecision::Milliseconds;
    } else if (precision_str == MicrosecondsPrecision) {
      precision = DurationPrecision::Microseconds;
    } else if (precision_str == NanosecondsPrecision) {
      precision = DurationPrecision::Nanoseconds;
    } else {
      return absl::InvalidArgumentError(
          fmt::format("Invalid common duration precision: {}.", precision_str));
    }
  }

  TimePointGetter start_getter = getTimePointGetterByName(start);
  TimePointGetter end_getter = getTimePointGetterByName(end);

  return std::unique_ptr<CommonDurationFormatter>(
      new CommonDurationFormatter(std::move(start_getter), std::move(end_getter), precision));
}

std::optional<uint64_t>
CommonDurationFormatter::getDurationCount(const StreamInfo::StreamInfo& info) const {
  auto time_point_beg = time_point_beg_(info);
  auto time_point_end = time_point_end_(info);

  if (!time_point_beg.has_value() || !time_point_end.has_value()) {
    return std::nullopt;
  }

  if (time_point_end.value() < time_point_beg.value()) {
    return std::nullopt;
  }

  auto duration = time_point_end.value() - time_point_beg.value();

  switch (duration_precision_) {
  case DurationPrecision::Milliseconds:
    return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
  case DurationPrecision::Microseconds:
    return std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
  case DurationPrecision::Nanoseconds:
    return std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
  }
  PANIC("Invalid duration precision");
}

std::optional<std::string>
CommonDurationFormatter::format(const Context&, const StreamInfo::StreamInfo& info) const {
  auto duration = getDurationCount(info);
  if (!duration.has_value()) {
    return std::nullopt;
  }
  return fmt::format_int(duration.value()).str();
}
Protobuf::Value CommonDurationFormatter::formatValue(const Context&,
                                                     const StreamInfo::StreamInfo& info) const {
  auto duration = getDurationCount(info);
  if (!duration.has_value()) {
    return SubstitutionFormatUtils::unspecifiedValue();
  }
  return ValueUtil::numberValue(duration.value());
}

bool CommonDurationFormatter::formatTo(std::string& sink, const Context&,
                                       const StreamInfo::StreamInfo& info) const {
  auto duration = getDurationCount(info);
  if (!duration.has_value()) {
    return false;
  }
  const fmt::format_int formatted(duration.value());
  sink.append(formatted.data(), formatted.size());
  return true;
}

void CommonDurationFormatter::formatValueTo(ValueSink& sink, const Context&,
                                            const StreamInfo::StreamInfo& info) const {
  auto duration = getDurationCount(info);
  if (!duration.has_value()) {
    // Keep the sink unmodified if no value is extracted and the caller can decide how to
    // handle the missing value.
    return;
  }
  sink.addNumber(duration.value());
}

// A SystemTime formatter that extracts the startTime from StreamInfo. Must be provided
// an access log command that starts with `START_TIME`.
StartTimeFormatter::StartTimeFormatter(absl::string_view format)
    : SystemTimeFormatter(
          format, std::make_unique<SystemTimeFormatter::TimeFieldExtractor>(
                      [](const StreamInfo::StreamInfo& stream_info) -> std::optional<SystemTime> {
                        return stream_info.startTime();
                      })) {}

DownstreamPeerCertVStartFormatter::DownstreamPeerCertVStartFormatter(absl::string_view format)
    : SystemTimeFormatter(
          format, std::make_unique<SystemTimeFormatter::TimeFieldExtractor>(
                      [](const StreamInfo::StreamInfo& stream_info) -> std::optional<SystemTime> {
                        const auto connection_info =
                            stream_info.downstreamAddressProvider().sslConnection();
                        return connection_info != nullptr
                                   ? connection_info->validFromPeerCertificate()
                                   : std::optional<SystemTime>();
                      })) {}
DownstreamPeerCertVEndFormatter::DownstreamPeerCertVEndFormatter(absl::string_view format)
    : SystemTimeFormatter(
          format, std::make_unique<SystemTimeFormatter::TimeFieldExtractor>(
                      [](const StreamInfo::StreamInfo& stream_info) -> std::optional<SystemTime> {
                        const auto connection_info =
                            stream_info.downstreamAddressProvider().sslConnection();
                        return connection_info != nullptr
                                   ? connection_info->expirationPeerCertificate()
                                   : std::optional<SystemTime>();
                      })) {}
UpstreamPeerCertVStartFormatter::UpstreamPeerCertVStartFormatter(absl::string_view format)
    : SystemTimeFormatter(
          format, std::make_unique<SystemTimeFormatter::TimeFieldExtractor>(
                      [](const StreamInfo::StreamInfo& stream_info) -> std::optional<SystemTime> {
                        return stream_info.upstreamInfo() &&
                                       stream_info.upstreamInfo()->upstreamSslConnection() !=
                                           nullptr
                                   ? stream_info.upstreamInfo()
                                         ->upstreamSslConnection()
                                         ->validFromPeerCertificate()
                                   : std::optional<SystemTime>();
                      })) {}
UpstreamPeerCertVEndFormatter::UpstreamPeerCertVEndFormatter(absl::string_view format)
    : SystemTimeFormatter(
          format, std::make_unique<SystemTimeFormatter::TimeFieldExtractor>(
                      [](const StreamInfo::StreamInfo& stream_info) -> std::optional<SystemTime> {
                        return stream_info.upstreamInfo() &&
                                       stream_info.upstreamInfo()->upstreamSslConnection() !=
                                           nullptr
                                   ? stream_info.upstreamInfo()
                                         ->upstreamSslConnection()
                                         ->expirationPeerCertificate()
                                   : std::optional<SystemTime>();
                      })) {}

absl::Status SystemTimeFormatter::checkConstructPreconditions(absl::string_view format) {
  // Validate the input specifier here. The formatted string may be destined for a header, and
  // should not contain invalid characters {NUL, LR, CF}.
  if (RE2::PartialMatch(format, getSystemTimeFormatNewlinePattern())) {
    return absl::InvalidArgumentError(
        "Invalid header configuration. Format string contains newline.");
  }
  return absl::OkStatus();
}

SystemTimeFormatter::SystemTimeFormatter(absl::string_view format, TimeFieldExtractorPtr f,
                                         bool local_time)
    : date_formatter_(format, local_time), time_field_extractor_(std::move(f)),
      local_time_(local_time) {
  // Sanity checking that pre-constructor validation was not skipped.
  ASSERT(checkConstructPreconditions(format).ok());
}

std::optional<std::string>
SystemTimeFormatter::format(const Context&, const StreamInfo::StreamInfo& stream_info) const {
  const auto time_field = (*time_field_extractor_)(stream_info);
  if (!time_field.has_value()) {
    return std::nullopt;
  }
  if (date_formatter_.formatString().empty()) {
    return AccessLogDateTimeFormatter::fromTime(time_field.value(), local_time_);
  }
  return date_formatter_.fromTime(time_field.value());
}

bool SystemTimeFormatter::formatTo(std::string& sink, const Context&,
                                   const StreamInfo::StreamInfo& stream_info) const {
  const auto time_field = (*time_field_extractor_)(stream_info);
  if (!time_field.has_value()) {
    return false;
  }
  if (date_formatter_.formatString().empty()) {
    sink.append(AccessLogDateTimeFormatter::fromTime(time_field.value(), local_time_));
  } else {
    sink.append(date_formatter_.fromTime(time_field.value()));
  }
  return true;
}

Protobuf::Value SystemTimeFormatter::formatValue(const Context& context,
                                                 const StreamInfo::StreamInfo& stream_info) const {
  return ValueUtil::optionalStringValue(format(context, stream_info));
}

void SystemTimeFormatter::formatValueTo(ValueSink& sink, const Context&,
                                        const StreamInfo::StreamInfo& stream_info) const {
  const auto time_field = (*time_field_extractor_)(stream_info);
  if (!time_field.has_value()) {
    // Keep the sink unmodified if no value is extracted and the caller can decide how to
    // handle the missing value.
    return;
  }
  sink.addString(date_formatter_.formatString().empty()
                     ? AccessLogDateTimeFormatter::fromTime(time_field.value(), local_time_)
                     : date_formatter_.fromTime(time_field.value()));
}

EnvironmentFormatter::EnvironmentFormatter(absl::string_view key,
                                           std::optional<size_t> max_length) {
  ASSERT(!key.empty());

  const std::string key_str = std::string(key);
  const char* env_value = std::getenv(key_str.c_str());
  if (env_value != nullptr) {
    std::string env_string = env_value;
    SubstitutionFormatUtils::truncate(env_string, max_length);
    str_.set_string_value(env_string);
    return;
  }
  str_.set_string_value(DefaultUnspecifiedValueString);
}

std::optional<std::string> EnvironmentFormatter::format(const Context&,
                                                        const StreamInfo::StreamInfo&) const {
  return str_.string_value();
}
Protobuf::Value EnvironmentFormatter::formatValue(const Context&,
                                                  const StreamInfo::StreamInfo&) const {
  return str_;
}

bool EnvironmentFormatter::formatTo(std::string& sink, const Context&,
                                    const StreamInfo::StreamInfo&) const {
  sink.append(str_.string_value());
  return true;
}

void EnvironmentFormatter::formatValueTo(ValueSink& sink, const Context&,
                                         const StreamInfo::StreamInfo&) const {
  sink.addString(str_.string_value());
}

RequestedServerNameFormatter::RequestedServerNameFormatter(HostFormatterSource source,
                                                           HostFormatterOption option)
    : source_(source), option_(option) {}

absl::StatusOr<std::unique_ptr<RequestedServerNameFormatter>>
RequestedServerNameFormatter::create(absl::string_view source, absl::string_view option) {
  HostFormatterSource host_source = SNI;
  HostFormatterOption option_enum = OriginalHostOrHost;

  if (source == "SNI_ONLY") {
    host_source = SNI;
  } else if (source == "SNI_FIRST") {
    host_source = SNIFirst;
  } else if (source == "HOST_FIRST") {
    host_source = HostFirst;
  } else if (source.empty()) {
    host_source = SNI;
  } else {
    return absl::InvalidArgumentError(
        fmt::format("Invalid REQUESTED_SERVER_NAME option: '{}', only "
                    "'SNI_ONLY'/'SNI_FIRST'/'HOST_FIRST' are allowed",
                    source));
  }

  if (option == "ORIG_OR_HOST") {
    option_enum = OriginalHostOrHost;
  } else if (option == "HOST") {
    option_enum = HostOnly;
  } else if (option == "ORIG") {
    option_enum = OriginalHostOnly;
  } else if (option.empty()) {
    option_enum = OriginalHostOrHost;
  } else {
    return absl::InvalidArgumentError(
        fmt::format("Invalid REQUESTED_SERVER_NAME option: '{}', only "
                    "'ORIG_OR_HOST'/'HOST'/'ORIG' are allowed",
                    option));
  }
  return std::unique_ptr<RequestedServerNameFormatter>(
      new RequestedServerNameFormatter(host_source, option_enum));
}

std::optional<std::string>
RequestedServerNameFormatter::format(const Context&,
                                     const StreamInfo::StreamInfo& stream_info) const {
  std::optional<std::string> result;
  switch (source_) {
  case SNI:
    result = getSNIFromStreamInfo(stream_info);
    break;
  case SNIFirst:
    result = getSNIFromStreamInfo(stream_info);
    if (!result.has_value()) {
      result = getHostFromHeaders(stream_info);
    }
    break;
  case HostFirst:
    result = getHostFromHeaders(stream_info);
    if (!result.has_value()) {
      result = getSNIFromStreamInfo(stream_info);
    }
    break;
  }
  return result;
}

std::optional<std::string> RequestedServerNameFormatter::getSNIFromStreamInfo(
    const StreamInfo::StreamInfo& stream_info) const {
  std::optional<std::string> result;
  if (!stream_info.downstreamAddressProvider().requestedServerName().empty()) {
    result = StringUtil::sanitizeInvalidHostname(
        stream_info.downstreamAddressProvider().requestedServerName());
  }
  return result;
}

std::optional<std::string>
RequestedServerNameFormatter::getHostFromHeaders(const StreamInfo::StreamInfo& stream_info) const {
  std::optional<std::string> result;
  const auto* headers = stream_info.getRequestHeaders();
  if (headers != nullptr) {
    switch (option_) {
    case HostOnly: {
      if (auto host = headers->Host(); host != nullptr) {
        result = host->value().getStringView();
      }
      break;
    }
    case OriginalHostOnly: {
      if (auto orig = headers->EnvoyOriginalHost(); orig != nullptr) {
        result = orig->value().getStringView();
      }
      break;
    }
    case OriginalHostOrHost: {
      if (auto orig = headers->EnvoyOriginalHost(); orig != nullptr) {
        result = orig->value().getStringView();
      } else if (auto host = headers->Host(); host != nullptr) {
        result = host->value().getStringView();
      }
      break;
    }
    }
  }
  return result;
}

Protobuf::Value
RequestedServerNameFormatter::formatValue(const Context& context,
                                          const StreamInfo::StreamInfo& stream_info) const {
  return ValueUtil::optionalStringValue(format(context, stream_info));
}

bool RequestedServerNameFormatter::formatTo(std::string& sink, const Context& context,
                                            const StreamInfo::StreamInfo& stream_info) const {
  auto result = format(context, stream_info);
  if (!result.has_value()) {
    return false;
  }
  sink.append(result.value());
  return true;
}

void RequestedServerNameFormatter::formatValueTo(ValueSink& sink, const Context& context,
                                                 const StreamInfo::StreamInfo& stream_info) const {
  auto result = formatValue(context, stream_info);
  if (result.kind_case() == Protobuf::Value::kNullValue ||
      result.kind_case() == Protobuf::Value::KIND_NOT_SET) {
    // Keep the sink unmodified if no value is extracted and the caller can decide how to
    // handle the missing value.
    return;
  }
  sink.addValue(result);
}

// StreamInfo std::string formatter provider.
class StreamInfoStringFormatterProvider : public StreamInfoFormatterProvider {
public:
  using FieldExtractor = std::function<std::optional<std::string>(const StreamInfo::StreamInfo&)>;

  StreamInfoStringFormatterProvider(FieldExtractor f) : field_extractor_(f) {}

  // StreamInfoFormatterProvider
  std::optional<std::string> format(const Context&,
                                    const StreamInfo::StreamInfo& stream_info) const override {
    return field_extractor_(stream_info);
  }
  bool formatTo(std::string& sink, const Context&,
                const StreamInfo::StreamInfo& stream_info) const override {
    const auto value = field_extractor_(stream_info);
    if (!value.has_value()) {
      return false;
    }
    sink.append(*value);
    return true;
  }
  Protobuf::Value formatValue(const Context&,
                              const StreamInfo::StreamInfo& stream_info) const override {
    return ValueUtil::optionalStringValue(field_extractor_(stream_info));
  }
  void formatValueTo(ValueSink& sink, const Context&,
                     const StreamInfo::StreamInfo& stream_info) const override {
    const auto value = field_extractor_(stream_info);
    if (!value.has_value()) {
      // Keep the sink unmodified if no value is extracted and the caller can decide how to
      // handle the missing value.
      return;
    }
    sink.addString(*value);
  }

private:
  FieldExtractor field_extractor_;
};

// StreamInfo string view formatter provider.
class StreamInfoStringViewFormatterProvider : public StreamInfoFormatterProvider {
public:
  // NOTE: the returned view must stay valid until the extractor is called again. Use
  // StreamInfoStringFormatterProvider instead for any command that builds its value on the fly.
  using FieldExtractor =
      std::function<std::optional<absl::string_view>(const StreamInfo::StreamInfo&)>;

  StreamInfoStringViewFormatterProvider(FieldExtractor f) : field_extractor_(std::move(f)) {}

  // StreamInfoFormatterProvider
  std::optional<std::string> format(const Context&,
                                    const StreamInfo::StreamInfo& stream_info) const override {
    const auto value = field_extractor_(stream_info);
    if (!value.has_value()) {
      return std::nullopt;
    }
    return std::string(*value);
  }
  bool formatTo(std::string& sink, const Context&,
                const StreamInfo::StreamInfo& stream_info) const override {
    const auto value = field_extractor_(stream_info);
    if (!value.has_value()) {
      return false;
    }
    sink.append(*value);
    return true;
  }
  Protobuf::Value formatValue(const Context&,
                              const StreamInfo::StreamInfo& stream_info) const override {
    const auto value = field_extractor_(stream_info);
    if (!value.has_value()) {
      return SubstitutionFormatUtils::unspecifiedValue();
    }
    return ValueUtil::stringValue(std::string(*value));
  }
  void formatValueTo(ValueSink& sink, const Context&,
                     const StreamInfo::StreamInfo& stream_info) const override {
    const auto value = field_extractor_(stream_info);
    if (!value.has_value()) {
      // Keep the sink unmodified if no value is extracted and the caller can decide how to
      // handle the missing value.
      return;
    }
    sink.addString(*value);
  }

private:
  FieldExtractor field_extractor_;
};

// StreamInfo std::chrono_nanoseconds field extractor.
class StreamInfoDurationFormatterProvider : public StreamInfoFormatterProvider {
public:
  using FieldExtractor =
      std::function<std::optional<std::chrono::nanoseconds>(const StreamInfo::StreamInfo&)>;

  StreamInfoDurationFormatterProvider(FieldExtractor f,
                                      DurationPrecision precision = DurationPrecision::Milliseconds)
      : field_extractor_(f), precision_(precision) {}

  // StreamInfoFormatterProvider
  std::optional<std::string> format(const Context&,
                                    const StreamInfo::StreamInfo& stream_info) const override {
    const auto duration = extractDuration(stream_info);
    if (!duration) {
      return std::nullopt;
    }

    return fmt::format_int(duration.value()).str();
  }
  bool formatTo(std::string& sink, const Context&,
                const StreamInfo::StreamInfo& stream_info) const override {
    const auto duration = extractDuration(stream_info);
    if (!duration) {
      return false;
    }

    const fmt::format_int formatted(duration.value());
    sink.append(formatted.data(), formatted.size());
    return true;
  }
  Protobuf::Value formatValue(const Context&,
                              const StreamInfo::StreamInfo& stream_info) const override {
    const auto duration = extractDuration(stream_info);
    if (!duration) {
      return SubstitutionFormatUtils::unspecifiedValue();
    }

    return ValueUtil::numberValue(duration.value());
  }
  void formatValueTo(ValueSink& sink, const Context&,
                     const StreamInfo::StreamInfo& stream_info) const override {
    const auto duration = extractDuration(stream_info);
    if (!duration) {
      // Keep the sink unmodified if no value is extracted and the caller can decide how to
      // handle the missing value.
      return;
    }

    sink.addNumber(duration.value());
  }

private:
  std::optional<int64_t> extractDuration(const StreamInfo::StreamInfo& stream_info) const {
    const auto time = field_extractor_(stream_info);
    if (!time) {
      return std::nullopt;
    }
    switch (precision_) {
    case DurationPrecision::Milliseconds:
      return std::chrono::duration_cast<std::chrono::milliseconds>(time.value()).count();
    case DurationPrecision::Microseconds:
      return std::chrono::duration_cast<std::chrono::microseconds>(time.value()).count();
    case DurationPrecision::Nanoseconds:
      return std::chrono::duration_cast<std::chrono::nanoseconds>(time.value()).count();
    }
    PANIC("Invalid duration precision");
  }

  FieldExtractor field_extractor_;
  DurationPrecision precision_;
};

// StreamInfo uint64_t field extractor.
class StreamInfoUInt64FormatterProvider : public StreamInfoFormatterProvider {
public:
  using FieldExtractor = std::function<uint64_t(const StreamInfo::StreamInfo&)>;

  StreamInfoUInt64FormatterProvider(FieldExtractor f) : field_extractor_(f) {}

  // StreamInfoFormatterProvider
  std::optional<std::string> format(const Context&,
                                    const StreamInfo::StreamInfo& stream_info) const override {
    return fmt::format_int(field_extractor_(stream_info)).str();
  }
  bool formatTo(std::string& sink, const Context&,
                const StreamInfo::StreamInfo& stream_info) const override {
    const fmt::format_int formatted(field_extractor_(stream_info));
    sink.append(formatted.data(), formatted.size());
    return true;
  }
  Protobuf::Value formatValue(const Context&,
                              const StreamInfo::StreamInfo& stream_info) const override {
    return ValueUtil::numberValue(field_extractor_(stream_info));
  }
  void formatValueTo(ValueSink& sink, const Context&,
                     const StreamInfo::StreamInfo& stream_info) const override {
    // The extractor always yields a value, so the sink is always consumed.
    sink.addNumber(field_extractor_(stream_info));
  }

private:
  FieldExtractor field_extractor_;
};

// StreamInfo optional uint64_t field extractor.
class StreamInfoOptionalUInt64FormatterProvider : public StreamInfoFormatterProvider {
public:
  using FieldExtractor = std::function<std::optional<uint64_t>(const StreamInfo::StreamInfo&)>;

  StreamInfoOptionalUInt64FormatterProvider(FieldExtractor f) : field_extractor_(std::move(f)) {}

  // StreamInfoFormatterProvider
  std::optional<std::string> format(const Context&,
                                    const StreamInfo::StreamInfo& stream_info) const override {
    const auto value = field_extractor_(stream_info);
    if (!value.has_value()) {
      return std::nullopt;
    }
    return fmt::format_int(*value).str();
  }
  bool formatTo(std::string& sink, const Context&,
                const StreamInfo::StreamInfo& stream_info) const override {
    const auto value = field_extractor_(stream_info);
    if (!value.has_value()) {
      return false;
    }
    const fmt::format_int formatted(*value);
    sink.append(formatted.data(), formatted.size());
    return true;
  }
  Protobuf::Value formatValue(const Context&,
                              const StreamInfo::StreamInfo& stream_info) const override {
    const auto value = field_extractor_(stream_info);
    if (!value.has_value()) {
      return ValueUtil::nullValue();
    }
    return ValueUtil::numberValue(*value);
  }
  void formatValueTo(ValueSink& sink, const Context&,
                     const StreamInfo::StreamInfo& stream_info) const override {
    const auto value = field_extractor_(stream_info);
    if (!value.has_value()) {
      return;
    }
    sink.addNumber(*value);
  }

private:
  FieldExtractor field_extractor_;
};

// StreamInfo Network::Address::InstanceConstSharedPtr field extractor.
class StreamInfoAddressFormatterProvider : public StreamInfoFormatterProvider {
public:
  using FieldExtractor =
      std::function<Network::Address::InstanceConstSharedPtr(const StreamInfo::StreamInfo&)>;

  static std::unique_ptr<StreamInfoAddressFormatterProvider> withPort(FieldExtractor f) {
    return std::make_unique<StreamInfoAddressFormatterProvider>(
        f, StreamInfoAddressFieldExtractionType::WithPort);
  }

  static std::unique_ptr<StreamInfoAddressFormatterProvider>
  withoutPort(FieldExtractor f, std::optional<int> mask_prefix_len = std::nullopt) {
    return std::make_unique<StreamInfoAddressFormatterProvider>(
        f, StreamInfoAddressFieldExtractionType::WithoutPort, mask_prefix_len);
  }

  static std::unique_ptr<StreamInfoAddressFormatterProvider> justPort(FieldExtractor f) {
    return std::make_unique<StreamInfoAddressFormatterProvider>(
        f, StreamInfoAddressFieldExtractionType::JustPort);
  }

  static std::unique_ptr<StreamInfoAddressFormatterProvider> justEndpointId(FieldExtractor f) {
    return std::make_unique<StreamInfoAddressFormatterProvider>(
        f, StreamInfoAddressFieldExtractionType::JustEndpointId);
  }

  StreamInfoAddressFormatterProvider(FieldExtractor f,
                                     StreamInfoAddressFieldExtractionType extraction_type,
                                     std::optional<int> mask_prefix_len = std::nullopt)
      : field_extractor_(f), extraction_type_(extraction_type), mask_prefix_len_(mask_prefix_len) {}

  // StreamInfoFormatterProvider
  std::optional<std::string> format(const Context&,
                                    const StreamInfo::StreamInfo& stream_info) const override {
    Network::Address::InstanceConstSharedPtr address = field_extractor_(stream_info);
    if (!address) {
      return std::nullopt;
    }

    return toString(*address);
  }
  bool formatTo(std::string& sink, const Context&,
                const StreamInfo::StreamInfo& stream_info) const override {
    Network::Address::InstanceConstSharedPtr address = field_extractor_(stream_info);
    if (!address) {
      return false;
    }
    toSink(sink, *address);
    return true;
  }
  Protobuf::Value formatValue(const Context&,
                              const StreamInfo::StreamInfo& stream_info) const override {
    Network::Address::InstanceConstSharedPtr address = field_extractor_(stream_info);
    if (!address) {
      return SubstitutionFormatUtils::unspecifiedValue();
    }

    if (extraction_type_ == StreamInfoAddressFieldExtractionType::JustPort) {
      const auto port = StreamInfo::Utility::extractDownstreamAddressJustPort(*address);
      if (port) {
        return ValueUtil::numberValue(*port);
      }
      return SubstitutionFormatUtils::unspecifiedValue();
    }

    return ValueUtil::stringValue(toString(*address));
  }
  void formatValueTo(ValueSink& sink, const Context&,
                     const StreamInfo::StreamInfo& stream_info) const override {
    Network::Address::InstanceConstSharedPtr address = field_extractor_(stream_info);
    if (!address) {
      // Keep the sink unmodified if no value is extracted and the caller can decide how to
      // handle the missing value.
      return;
    }
    toValueSink(sink, *address);
  }

private:
  std::string toString(const Network::Address::Instance& address) const {
    switch (extraction_type_) {
    case StreamInfoAddressFieldExtractionType::WithoutPort:
      return StreamInfo::Utility::formatDownstreamAddressNoPort(address, mask_prefix_len_);
    case StreamInfoAddressFieldExtractionType::JustPort:
      return StreamInfo::Utility::formatDownstreamAddressJustPort(address);
    case StreamInfoAddressFieldExtractionType::JustEndpointId:
      return StreamInfo::Utility::formatDownstreamAddressJustEndpointId(address);
    case StreamInfoAddressFieldExtractionType::WithPort:
    default:
      return address.asString();
    }
  }
  void toSink(std::string& sink, const Network::Address::Instance& address) const {
    switch (extraction_type_) {
    case StreamInfoAddressFieldExtractionType::WithoutPort:
      sink.append(StreamInfo::Utility::formatDownstreamAddressNoPort(address, mask_prefix_len_));
      return;
    case StreamInfoAddressFieldExtractionType::JustPort:
      sink.append(StreamInfo::Utility::formatDownstreamAddressJustPort(address));
      return;
    case StreamInfoAddressFieldExtractionType::JustEndpointId:
      sink.append(StreamInfo::Utility::formatDownstreamAddressJustEndpointId(address));
      return;
    case StreamInfoAddressFieldExtractionType::WithPort:
    default:
      sink.append(address.asString());
      return;
    }
  }
  void toValueSink(ValueSink& sink, const Network::Address::Instance& address) const {
    switch (extraction_type_) {
    case StreamInfoAddressFieldExtractionType::WithoutPort:
      sink.addString(StreamInfo::Utility::formatDownstreamAddressNoPort(address, mask_prefix_len_));
      break;
    case StreamInfoAddressFieldExtractionType::JustPort: {
      const auto port = StreamInfo::Utility::extractDownstreamAddressJustPort(address);
      if (port) {
        sink.addNumber(static_cast<uint64_t>(*port));
      }
      break;
    }
    case StreamInfoAddressFieldExtractionType::JustEndpointId:
      sink.addString(StreamInfo::Utility::formatDownstreamAddressJustEndpointId(address));
      break;
    case StreamInfoAddressFieldExtractionType::WithPort:
    default:
      sink.addString(address.asString());
      break;
    }
  }

  FieldExtractor field_extractor_;
  const StreamInfoAddressFieldExtractionType extraction_type_;
  const std::optional<int> mask_prefix_len_;
};

// Ssl::ConnectionInfo field extractor. The `StringType` is either `std::string` for the fields
// that must be built on the fly, or `absl::string_view` for the fields that are backed by the
// connection info itself and needn't be copied. The `ConnectionInfoGetter` provides the SSL
// connection info (downstream or upstream) of the stream.
template <class StringType, class ConnectionInfoGetter>
class StreamInfoSslConnectionInfoFormatterProviderBase : public StreamInfoFormatterProvider {
public:
  // NOTE: if the `StringType` is `absl::string_view`, the returned view must be backed by the
  // connection info itself. Use the `std::string` variant for any command that builds its value
  // on the fly.
  using FieldExtractor = std::function<std::optional<StringType>(const Ssl::ConnectionInfo&)>;

  StreamInfoSslConnectionInfoFormatterProviderBase(FieldExtractor f)
      : field_extractor_(std::move(f)) {}

  // StreamInfoFormatterProvider
  std::optional<std::string> format(const Context&,
                                    const StreamInfo::StreamInfo& stream_info) const override {
    // Keep the connection info alive until the extracted value is consumed because the value
    // may only be a view of the connection info.
    const auto connection_info = ConnectionInfoGetter::get(stream_info);
    if (connection_info == nullptr) {
      return std::nullopt;
    }

    auto value = field_extractor_(*connection_info);
    if (!value.has_value() || value->empty()) {
      return std::nullopt;
    }

    return std::string(std::move(*value));
  }

  bool formatTo(std::string& sink, const Context&,
                const StreamInfo::StreamInfo& stream_info) const override {
    const auto connection_info = ConnectionInfoGetter::get(stream_info);
    if (connection_info == nullptr) {
      return false;
    }

    const auto value = field_extractor_(*connection_info);
    if (!value.has_value() || value->empty()) {
      return false;
    }

    sink.append(*value);
    return true;
  }

  Protobuf::Value formatValue(const Context&,
                              const StreamInfo::StreamInfo& stream_info) const override {
    const auto connection_info = ConnectionInfoGetter::get(stream_info);
    if (connection_info == nullptr) {
      return SubstitutionFormatUtils::unspecifiedValue();
    }

    const auto value = field_extractor_(*connection_info);
    if (!value.has_value() || value->empty()) {
      return SubstitutionFormatUtils::unspecifiedValue();
    }

    return ValueUtil::stringValue(*value);
  }

  void formatValueTo(ValueSink& sink, const Context&,
                     const StreamInfo::StreamInfo& stream_info) const override {
    const auto connection_info = ConnectionInfoGetter::get(stream_info);
    if (connection_info == nullptr) {
      // Keep the sink unmodified if no value is extracted and the caller can decide how to
      // handle the missing value.
      return;
    }

    const auto value = field_extractor_(*connection_info);
    if (!value.has_value() || value->empty()) {
      return;
    }

    sink.addString(*value);
  }

private:
  FieldExtractor field_extractor_;
};

struct DownstreamSslConnectionInfoGetter {
  static Ssl::ConnectionInfoConstSharedPtr get(const StreamInfo::StreamInfo& stream_info) {
    return stream_info.downstreamAddressProvider().sslConnection();
  }
};

struct UpstreamSslConnectionInfoGetter {
  static Ssl::ConnectionInfoConstSharedPtr get(const StreamInfo::StreamInfo& stream_info) {
    if (!stream_info.upstreamInfo()) {
      return nullptr;
    }
    return stream_info.upstreamInfo()->upstreamSslConnection();
  }
};

using StreamInfoSslConnectionInfoFormatterProvider =
    StreamInfoSslConnectionInfoFormatterProviderBase<std::string,
                                                     DownstreamSslConnectionInfoGetter>;
using StreamInfoSslConnectionInfoViewFormatterProvider =
    StreamInfoSslConnectionInfoFormatterProviderBase<absl::string_view,
                                                     DownstreamSslConnectionInfoGetter>;
using StreamInfoUpstreamSslConnectionInfoFormatterProvider =
    StreamInfoSslConnectionInfoFormatterProviderBase<std::string, UpstreamSslConnectionInfoGetter>;
using StreamInfoUpstreamSslConnectionInfoViewFormatterProvider =
    StreamInfoSslConnectionInfoFormatterProviderBase<absl::string_view,
                                                     UpstreamSslConnectionInfoGetter>;

using StreamInfoFormatterProviderLookupTable =
    absl::flat_hash_map<absl::string_view, std::pair<CommandSyntaxChecker::CommandSyntaxFlags,
                                                     StreamInfoFormatterProviderCreateFunc>>;

const StreamInfoFormatterProviderLookupTable& getKnownStreamInfoFormatterProviders() {
  CONSTRUCT_ON_FIRST_USE(StreamInfoFormatterProviderLookupTable,
                         {
                             {"REQUEST_DURATION",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoDurationFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       StreamInfo::TimingUtility timing(stream_info);
                                       return timing.lastDownstreamRxByteReceived();
                                     });
                               }}},
                             {"REQUEST_TX_DURATION",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoDurationFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       StreamInfo::TimingUtility timing(stream_info);
                                       return timing.lastUpstreamTxByteSent();
                                     });
                               }}},
                             {"RESPONSE_DURATION",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoDurationFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       StreamInfo::TimingUtility timing(stream_info);
                                       return timing.firstUpstreamRxByteReceived();
                                     });
                               }}},
                             {"RESPONSE_TX_DURATION",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoDurationFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       StreamInfo::TimingUtility timing(stream_info);
                                       auto downstream = timing.lastDownstreamTxByteSent();
                                       auto upstream = timing.firstUpstreamRxByteReceived();

                                       std::optional<std::chrono::nanoseconds> result;
                                       if (downstream && upstream) {
                                         result = downstream.value() - upstream.value();
                                       }

                                       return result;
                                     });
                               }}},
                             {"DOWNSTREAM_HANDSHAKE_DURATION",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoDurationFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       StreamInfo::TimingUtility timing(stream_info);
                                       return timing.downstreamHandshakeComplete();
                                     });
                               }}},
                             {"ROUNDTRIP_DURATION",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoDurationFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       StreamInfo::TimingUtility timing(stream_info);
                                       return timing.lastDownstreamAckReceived();
                                     });
                               }}},
                             {"DOWNSTREAM_CX_RTT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoDurationFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<std::chrono::nanoseconds> {
                                       const auto& rtt =
                                           stream_info.downstreamAddressProvider().roundTripTime();
                                       if (!rtt.has_value()) {
                                         return std::nullopt;
                                       }
                                       return std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           rtt.value());
                                     });
                               }}},
                             {"BYTES_RECEIVED",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.bytesReceived();
                                     });
                               }}},
                             {"BYTES_RETRANSMITTED",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.bytesRetransmitted();
                                     });
                               }}},
                             {"PACKETS_RETRANSMITTED",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.packetsRetransmitted();
                                     });
                               }}},
                             {"UPSTREAM_WIRE_BYTES_RECEIVED",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       const auto& bytes_meter =
                                           stream_info.getUpstreamBytesMeter();
                                       return bytes_meter ? bytes_meter->wireBytesReceived() : 0;
                                     });
                               }}},
                             {"UPSTREAM_HEADER_BYTES_RECEIVED",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       const auto& bytes_meter =
                                           stream_info.getUpstreamBytesMeter();
                                       return bytes_meter ? bytes_meter->headerBytesReceived() : 0;
                                     });
                               }}},
                             {"UPSTREAM_DECOMPRESSED_HEADER_BYTES_RECEIVED",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       const auto& bytes_meter =
                                           stream_info.getUpstreamBytesMeter();
                                       return bytes_meter
                                                  ? bytes_meter->decompressedHeaderBytesReceived()
                                                  : 0;
                                     });
                               }}},
                             {"DOWNSTREAM_WIRE_BYTES_RECEIVED",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       const auto& bytes_meter =
                                           stream_info.getDownstreamBytesMeter();
                                       return bytes_meter ? bytes_meter->wireBytesReceived() : 0;
                                     });
                               }}},
                             {"DOWNSTREAM_HEADER_BYTES_RECEIVED",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       const auto& bytes_meter =
                                           stream_info.getDownstreamBytesMeter();
                                       return bytes_meter ? bytes_meter->headerBytesReceived() : 0;
                                     });
                               }}},
                             {"DOWNSTREAM_DECOMPRESSED_HEADER_BYTES_RECEIVED",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       const auto& bytes_meter =
                                           stream_info.getDownstreamBytesMeter();
                                       return bytes_meter
                                                  ? bytes_meter->decompressedHeaderBytesReceived()
                                                  : 0;
                                     });
                               }}},
                             {"PROTOCOL",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringViewFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<absl::string_view> {
                                       // The protocol strings are static, so they can be viewed
                                       // directly.
                                       return SubstitutionFormatUtils::protocolToString(
                                           stream_info.protocol());
                                     });
                               }}},
                             {"UPSTREAM_PROTOCOL",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringViewFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<absl::string_view> {
                                       if (!stream_info.upstreamInfo()) {
                                         return std::nullopt;
                                       }
                                       // The protocol strings are static, so they can be viewed
                                       // directly.
                                       return SubstitutionFormatUtils::protocolToString(
                                           stream_info.upstreamInfo()->upstreamProtocol());
                                     });
                               }}},
                             {"RESPONSE_CODE",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.responseCode().value_or(0);
                                     });
                               }}},
                             {"RESPONSE_CODE_DETAILS",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL,
                               [](absl::string_view format, std::optional<size_t>) {
                                 bool allow_whitespaces = (format == "ALLOW_WHITESPACES");
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [allow_whitespaces](
                                         const StreamInfo::StreamInfo& stream_info) {
                                       if (allow_whitespaces ||
                                           !stream_info.responseCodeDetails().has_value()) {
                                         return stream_info.responseCodeDetails();
                                       }
                                       return std::optional<std::string>(
                                           StringUtil::replaceAllEmptySpace(
                                               stream_info.responseCodeDetails().value()));
                                     });
                               }}},
                             {"CONNECTION_TERMINATION_DETAILS",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringViewFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<absl::string_view> {
                                       // Owned by the stream info.
                                       const auto& details =
                                           stream_info.connectionTerminationDetails();
                                       if (!details.has_value()) {
                                         return std::nullopt;
                                       }
                                       return *details;
                                     });
                               }}},
                             {"BYTES_SENT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.bytesSent();
                                     });
                               }}},
                             {"UPSTREAM_WIRE_BYTES_SENT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       const auto& bytes_meter =
                                           stream_info.getUpstreamBytesMeter();
                                       return bytes_meter ? bytes_meter->wireBytesSent() : 0;
                                     });
                               }}},
                             {"UPSTREAM_HEADER_BYTES_SENT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       const auto& bytes_meter =
                                           stream_info.getUpstreamBytesMeter();
                                       return bytes_meter ? bytes_meter->headerBytesSent() : 0;
                                     });
                               }}},
                             {"UPSTREAM_DECOMPRESSED_HEADER_BYTES_SENT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       const auto& bytes_meter =
                                           stream_info.getUpstreamBytesMeter();
                                       return bytes_meter
                                                  ? bytes_meter->decompressedHeaderBytesSent()
                                                  : 0;
                                     });
                               }}},
                             {"DOWNSTREAM_WIRE_BYTES_SENT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       const auto& bytes_meter =
                                           stream_info.getDownstreamBytesMeter();
                                       return bytes_meter ? bytes_meter->wireBytesSent() : 0;
                                     });
                               }}},
                             {"DOWNSTREAM_HEADER_BYTES_SENT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       const auto& bytes_meter =
                                           stream_info.getDownstreamBytesMeter();
                                       return bytes_meter ? bytes_meter->headerBytesSent() : 0;
                                     });
                               }}},
                             {"DOWNSTREAM_DECOMPRESSED_HEADER_BYTES_SENT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       const auto& bytes_meter =
                                           stream_info.getDownstreamBytesMeter();
                                       return bytes_meter
                                                  ? bytes_meter->decompressedHeaderBytesSent()
                                                  : 0;
                                     });
                               }}},
                             {"DURATION",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoDurationFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.currentDuration();
                                     });
                               }}},
                             {"ROUTE_RESOLUTION_TIME_US",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoDurationFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<std::chrono::nanoseconds> {
                                       if (stream_info.routeResolutionCount() == 0) {
                                         return std::nullopt;
                                       }
                                       return stream_info.routeResolutionTime();
                                     },
                                     DurationPrecision::Microseconds);
                               }}},
                             {"ROUTE_RESOLUTION_COUNT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) -> uint64_t {
                                       return stream_info.routeResolutionCount();
                                     });
                               }}},
                             {"COMMON_DURATION",
                              {CommandSyntaxChecker::PARAMS_REQUIRED,
                               [](absl::string_view sub_command, std::optional<size_t>) {
                                 return CommonDurationFormatter::create(sub_command);
                               }}},
                             {"CUSTOM_FLAGS",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringViewFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<absl::string_view> {
                                       // Owned by the stream info.
                                       return stream_info.customFlags();
                                     });
                               }}},
                             {"RESPONSE_FLAGS",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return StreamInfo::ResponseFlagUtils::toShortString(
                                           stream_info);
                                     });
                               }}},
                             {"RESPONSE_FLAGS_LONG",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return StreamInfo::ResponseFlagUtils::toString(stream_info);
                                     });
                               }}},
                             {"UPSTREAM_HOST_NAME",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<std::string> {
                                       const auto opt_ref = stream_info.upstreamInfo();
                                       if (!opt_ref.has_value()) {
                                         return std::nullopt;
                                       }
                                       const auto host = opt_ref->upstreamHost();
                                       if (host == nullptr) {
                                         return std::nullopt;
                                       }
                                       std::string host_name = host->hostname();
                                       if (host_name.empty()) {
                                         // If no hostname is available, the main address is used.
                                         return host->address()->asString();
                                       }
                                       return std::make_optional<std::string>(std::move(host_name));
                                     });
                               }}},
                             {"UPSTREAM_HOST_NAME_WITHOUT_PORT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<std::string> {
                                       const auto opt_ref = stream_info.upstreamInfo();
                                       if (!opt_ref.has_value()) {
                                         return std::nullopt;
                                       }
                                       const auto host = opt_ref->upstreamHost();
                                       if (host == nullptr) {
                                         return std::nullopt;
                                       }
                                       std::string host_name = host->hostname();
                                       if (host_name.empty()) {
                                         // If no hostname is available, the main address is used.
                                         host_name = host->address()->asString();
                                       }
                                       Envoy::Http::HeaderUtility::stripPortFromHost(host_name);
                                       return std::make_optional<std::string>(std::move(host_name));
                                     });
                               }}},
                             {"UPSTREAM_HOST",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return StreamInfoAddressFormatterProvider::withPort(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> Network::Address::InstanceConstSharedPtr {
                                       const auto opt_ref = stream_info.upstreamInfo();
                                       if (!opt_ref.has_value()) {
                                         return nullptr;
                                       }
                                       const auto host = opt_ref->upstreamHost();
                                       if (host == nullptr) {
                                         return nullptr;
                                       }
                                       return host->address();
                                     });
                               }}},
                             {"UPSTREAM_HOSTS_ATTEMPTED",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return formatUpstreamHostsAttempted(
                                           stream_info,
                                           [](const Upstream::HostDescriptionConstSharedPtr& host)
                                               -> std::optional<std::string> {
                                             if (host == nullptr || host->address() == nullptr) {
                                               return std::nullopt;
                                             }
                                             return host->address()->asString();
                                           });
                                     });
                               }}},
                             {"UPSTREAM_HOSTS_ATTEMPTED_WITHOUT_PORT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return formatUpstreamHostsAttempted(
                                           stream_info,
                                           [](const Upstream::HostDescriptionConstSharedPtr& host)
                                               -> std::optional<std::string> {
                                             if (host == nullptr || host->address() == nullptr) {
                                               return std::nullopt;
                                             }
                                             return StreamInfo::Utility::
                                                 formatDownstreamAddressNoPort(*host->address());
                                           });
                                     });
                               }}},
                             {"UPSTREAM_HOST_NAMES_ATTEMPTED",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return formatUpstreamHostsAttempted(
                                           stream_info,
                                           [](const Upstream::HostDescriptionConstSharedPtr& host)
                                               -> std::optional<std::string> {
                                             if (host == nullptr) {
                                               return std::nullopt;
                                             }
                                             std::string host_name = host->hostname();
                                             if (host_name.empty() && host->address() != nullptr) {
                                               host_name = host->address()->asString();
                                             }
                                             return host_name.empty()
                                                        ? std::nullopt
                                                        : std::make_optional(host_name);
                                           });
                                     });
                               }}},
                             {"UPSTREAM_HOST_NAMES_ATTEMPTED_WITHOUT_PORT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return formatUpstreamHostsAttempted(
                                           stream_info,
                                           [](const Upstream::HostDescriptionConstSharedPtr& host)
                                               -> std::optional<std::string> {
                                             if (host == nullptr) {
                                               return std::nullopt;
                                             }
                                             std::string host_name = host->hostname();
                                             if (host_name.empty() && host->address() != nullptr) {
                                               host_name = host->address()->asString();
                                             }
                                             Envoy::Http::HeaderUtility::stripPortFromHost(
                                                 host_name);
                                             return host_name.empty()
                                                        ? std::nullopt
                                                        : std::make_optional(host_name);
                                           });
                                     });
                               }}},
                             {"UPSTREAM_CONNECTION_ID",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       uint64_t upstream_connection_id = 0;
                                       if (stream_info.upstreamInfo().has_value()) {
                                         upstream_connection_id = stream_info.upstreamInfo()
                                                                      ->upstreamConnectionId()
                                                                      .value_or(0);
                                       }
                                       return upstream_connection_id;
                                     });
                               }}},
                             {"UPSTREAM_CONNECTION_IDS_ATTEMPTED",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<std::string> {
                                       const auto opt_ref = stream_info.upstreamInfo();
                                       if (!opt_ref.has_value()) {
                                         return std::nullopt;
                                       }
                                       const auto& attempted_ids =
                                           opt_ref->upstreamConnectionIdsAttempted();
                                       if (attempted_ids.empty()) {
                                         return std::nullopt;
                                       }
                                       std::vector<std::string> ids;
                                       ids.reserve(attempted_ids.size());
                                       for (const auto& id : attempted_ids) {
                                         ids.push_back(std::to_string(id));
                                       }
                                       return absl::StrJoin(ids, ",");
                                     });
                               }}},
                             {"UPSTREAM_CLUSTER",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       std::string upstream_cluster_name;
                                       if (const auto cluster_info =
                                               stream_info.upstreamClusterInfo()) {
                                         upstream_cluster_name = cluster_info->observabilityName();
                                       }

                                       return upstream_cluster_name.empty()
                                                  ? std::nullopt
                                                  : std::make_optional<std::string>(
                                                        upstream_cluster_name);
                                     });
                               }}},
                             {"UPSTREAM_CLUSTER_RAW",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       std::string upstream_cluster_name;
                                       if (const auto cluster_info =
                                               stream_info.upstreamClusterInfo()) {
                                         upstream_cluster_name = cluster_info->name();
                                       }

                                       return upstream_cluster_name.empty()
                                                  ? std::nullopt
                                                  : std::make_optional<std::string>(
                                                        upstream_cluster_name);
                                     });
                               }}},
                             {"UPSTREAM_LOCAL_ADDRESS",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return StreamInfoAddressFormatterProvider::withPort(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> Network::Address::InstanceConstSharedPtr {
                                       if (stream_info.upstreamInfo().has_value()) {
                                         return stream_info.upstreamInfo()
                                             .value()
                                             .get()
                                             .upstreamLocalAddress();
                                       }
                                       return nullptr;
                                     });
                               }}},
                             {"UPSTREAM_LOCAL_ADDRESS_WITHOUT_PORT",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL,
                               [](absl::string_view format, std::optional<size_t>) {
                                 std::optional<int> mask_prefix_len;
                                 if (!format.empty()) {
                                   int len;
                                   if (absl::SimpleAtoi(format, &len)) {
                                     mask_prefix_len = len;
                                   }
                                 }
                                 return StreamInfoAddressFormatterProvider::withoutPort(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> Network::Address::InstanceConstSharedPtr {
                                       if (stream_info.upstreamInfo().has_value()) {
                                         return stream_info.upstreamInfo()
                                             .value()
                                             .get()
                                             .upstreamLocalAddress();
                                       }
                                       return nullptr;
                                     },
                                     mask_prefix_len);
                               }}},
                             {"UPSTREAM_LOCAL_PORT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return StreamInfoAddressFormatterProvider::justPort(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> Network::Address::InstanceConstSharedPtr {
                                       if (stream_info.upstreamInfo().has_value()) {
                                         return stream_info.upstreamInfo()
                                             .value()
                                             .get()
                                             .upstreamLocalAddress();
                                       }
                                       return nullptr;
                                     });
                               }}},
                             {"UPSTREAM_REMOTE_ADDRESS",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return StreamInfoAddressFormatterProvider::withPort(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> Network::Address::InstanceConstSharedPtr {
                                       return getUpstreamRemoteAddress(stream_info);
                                     });
                               }}},
                             {"UPSTREAM_REMOTE_ADDRESS_WITHOUT_PORT",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL,
                               [](absl::string_view format, std::optional<size_t>) {
                                 std::optional<int> mask_prefix_len;
                                 if (!format.empty()) {
                                   int len;
                                   if (absl::SimpleAtoi(format, &len)) {
                                     mask_prefix_len = len;
                                   }
                                 }
                                 return StreamInfoAddressFormatterProvider::withoutPort(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> Network::Address::InstanceConstSharedPtr {
                                       return getUpstreamRemoteAddress(stream_info);
                                     },
                                     mask_prefix_len);
                               }}},
                             {"UPSTREAM_REMOTE_PORT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return StreamInfoAddressFormatterProvider::justPort(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> Network::Address::InstanceConstSharedPtr {
                                       return getUpstreamRemoteAddress(stream_info);
                                     });
                               }}},
                             {"UPSTREAM_REMOTE_ADDRESS_ENDPOINT_ID",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return StreamInfoAddressFormatterProvider::justEndpointId(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> Network::Address::InstanceConstSharedPtr {
                                       return getUpstreamRemoteAddress(stream_info);
                                     });
                               }}},
                             {"UPSTREAM_REQUEST_ATTEMPT_COUNT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.attemptCount().value_or(0);
                                     });
                               }}},
                             {"UPSTREAM_TLS_CIPHER",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoUpstreamSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.ciphersuiteString();
                                     });
                               }}},
                             {"UPSTREAM_TLS_GROUP",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoUpstreamSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.tlsGroupString();
                                     });
                               }}},
                             {"UPSTREAM_TLS_VERSION",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoUpstreamSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.tlsVersion();
                                     });
                               }}},
                             {"UPSTREAM_TLS_SESSION_ID",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoUpstreamSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.sessionId();
                                     });
                               }}},
                             {"UPSTREAM_SERVER_NAME",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringViewFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<absl::string_view> {
                                       if (stream_info.upstreamInfo() &&
                                           stream_info.upstreamInfo()->upstreamSslConnection() !=
                                               nullptr) {
                                         // Owned by the SSL connection info.
                                         absl::string_view sni = stream_info.upstreamInfo()
                                                                     ->upstreamSslConnection()
                                                                     ->sni();
                                         if (!sni.empty()) {
                                           return sni;
                                         }
                                       }
                                       return std::nullopt;
                                     });
                               }}},
                             {"UPSTREAM_PEER_ISSUER",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoUpstreamSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.issuerPeerCertificate();
                                     });
                               }}},
                             {"UPSTREAM_PEER_CERT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoUpstreamSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.urlEncodedPemEncodedPeerCertificate();
                                     });
                               }}},
                             {"UPSTREAM_PEER_SUBJECT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoUpstreamSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.subjectPeerCertificate();
                                     });
                               }}},
                             {"DOWNSTREAM_LOCAL_ADDRESS",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return StreamInfoAddressFormatterProvider::withPort(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.downstreamAddressProvider()
                                           .localAddress();
                                     });
                               }}},
                             {"DOWNSTREAM_DETECTED_CLOSE_TYPE",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringViewFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<absl::string_view> {
                                       return detectedCloseTypeToString(
                                           stream_info.downstreamDetectedCloseType());
                                     });
                               }}},
                             {"DOWNSTREAM_DIRECT_LOCAL_ADDRESS",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return StreamInfoAddressFormatterProvider::withPort(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.downstreamAddressProvider()
                                           .directLocalAddress();
                                     });
                               }}},
                             {"DOWNSTREAM_LOCAL_ADDRESS_WITHOUT_PORT",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL,
                               [](absl::string_view format, std::optional<size_t>) {
                                 std::optional<int> mask_prefix_len;
                                 if (!format.empty()) {
                                   int len;
                                   if (absl::SimpleAtoi(format, &len)) {
                                     mask_prefix_len = len;
                                   }
                                 }
                                 return StreamInfoAddressFormatterProvider::withoutPort(
                                     [](const Envoy::StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.downstreamAddressProvider()
                                           .localAddress();
                                     },
                                     mask_prefix_len);
                               }}},
                             {"DOWNSTREAM_DIRECT_LOCAL_ADDRESS_WITHOUT_PORT",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL,
                               [](absl::string_view format, std::optional<size_t>) {
                                 std::optional<int> mask_prefix_len;
                                 if (!format.empty()) {
                                   int len;
                                   if (absl::SimpleAtoi(format, &len)) {
                                     mask_prefix_len = len;
                                   }
                                 }
                                 return StreamInfoAddressFormatterProvider::withoutPort(
                                     [](const Envoy::StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.downstreamAddressProvider()
                                           .directLocalAddress();
                                     },
                                     mask_prefix_len);
                               }}},
                             {"DOWNSTREAM_LOCAL_PORT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return StreamInfoAddressFormatterProvider::justPort(
                                     [](const Envoy::StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.downstreamAddressProvider()
                                           .localAddress();
                                     });
                               }}},
                             {"DOWNSTREAM_DIRECT_LOCAL_PORT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return StreamInfoAddressFormatterProvider::justPort(
                                     [](const Envoy::StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.downstreamAddressProvider()
                                           .directLocalAddress();
                                     });
                               }}},
                             {"DOWNSTREAM_LOCAL_ADDRESS_ENDPOINT_ID",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return StreamInfoAddressFormatterProvider::justEndpointId(
                                     [](const Envoy::StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.downstreamAddressProvider()
                                           .localAddress();
                                     });
                               }}},
                             {"DOWNSTREAM_DIRECT_LOCAL_ADDRESS_ENDPOINT_ID",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return StreamInfoAddressFormatterProvider::justEndpointId(
                                     [](const Envoy::StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.downstreamAddressProvider()
                                           .directLocalAddress();
                                     });
                               }}},
                             {"DOWNSTREAM_REMOTE_ADDRESS",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return StreamInfoAddressFormatterProvider::withPort(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.downstreamAddressProvider()
                                           .remoteAddress();
                                     });
                               }}},
                             {"DOWNSTREAM_REMOTE_ADDRESS_WITHOUT_PORT",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL,
                               [](absl::string_view format, std::optional<size_t>) {
                                 std::optional<int> mask_prefix_len;
                                 if (!format.empty()) {
                                   int len;
                                   if (absl::SimpleAtoi(format, &len)) {
                                     mask_prefix_len = len;
                                   }
                                 }
                                 return StreamInfoAddressFormatterProvider::withoutPort(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.downstreamAddressProvider()
                                           .remoteAddress();
                                     },
                                     mask_prefix_len);
                               }}},
                             {"DOWNSTREAM_REMOTE_PORT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return StreamInfoAddressFormatterProvider::justPort(
                                     [](const Envoy::StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.downstreamAddressProvider()
                                           .remoteAddress();
                                     });
                               }}},
                             {"DOWNSTREAM_DIRECT_REMOTE_ADDRESS",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return StreamInfoAddressFormatterProvider::withPort(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.downstreamAddressProvider()
                                           .directRemoteAddress();
                                     });
                               }}},
                             {"DOWNSTREAM_DIRECT_REMOTE_ADDRESS_WITHOUT_PORT",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL,
                               [](absl::string_view format, std::optional<size_t>) {
                                 std::optional<int> mask_prefix_len;
                                 if (!format.empty()) {
                                   int len;
                                   if (absl::SimpleAtoi(format, &len)) {
                                     mask_prefix_len = len;
                                   }
                                 }
                                 return StreamInfoAddressFormatterProvider::withoutPort(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.downstreamAddressProvider()
                                           .directRemoteAddress();
                                     },
                                     mask_prefix_len);
                               }}},
                             {"DOWNSTREAM_DIRECT_REMOTE_PORT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return StreamInfoAddressFormatterProvider::justPort(
                                     [](const Envoy::StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.downstreamAddressProvider()
                                           .directRemoteAddress();
                                     });
                               }}},
                             {"WORKER_ID",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoOptionalUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<uint64_t> {
                                       return stream_info.workerId();
                                     });
                               }}},
                             {"CONNECTION_ID",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoUInt64FormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       return stream_info.downstreamAddressProvider()
                                           .connectionID()
                                           .value_or(0);
                                     });
                               }}},
                             {"REQUESTED_SERVER_NAME",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL,
                               [](absl::string_view format, std::optional<size_t>) {
                                 absl::string_view fallback;
                                 absl::string_view option;
                                 SubstitutionFormatUtils::parseSubcommand(format, ':', fallback,
                                                                          option);
                                 return RequestedServerNameFormatter::create(fallback, option);
                               }}},
                             {"ROUTE_NAME",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringViewFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<absl::string_view> {
                                       // Owned by the stream info.
                                       absl::string_view route_name = stream_info.getRouteName();
                                       if (route_name.empty()) {
                                         return std::nullopt;
                                       }
                                       return route_name;
                                     });
                               }}},
                             {"UPSTREAM_PEER_URI_SAN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoUpstreamSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(connection_info.uriSanPeerCertificate(),
                                                            ",");
                                     });
                               }}},
                             {"UPSTREAM_PEER_DNS_SAN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoUpstreamSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(
                                           connection_info.dnsSansPeerCertificate(), ",");
                                     });
                               }}},
                             {"UPSTREAM_PEER_IP_SAN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoUpstreamSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(connection_info.ipSansPeerCertificate(),
                                                            ",");
                                     });
                               }}},
                             {"UPSTREAM_LOCAL_URI_SAN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoUpstreamSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(
                                           connection_info.uriSanLocalCertificate(), ",");
                                     });
                               }}},
                             {"UPSTREAM_LOCAL_DNS_SAN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoUpstreamSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(
                                           connection_info.dnsSansLocalCertificate(), ",");
                                     });
                               }}},
                             {"UPSTREAM_LOCAL_IP_SAN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoUpstreamSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(
                                           connection_info.ipSansLocalCertificate(), ",");
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_URI_SAN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(connection_info.uriSanPeerCertificate(),
                                                            ",");
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_DNS_SAN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(
                                           connection_info.dnsSansPeerCertificate(), ",");
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_IP_SAN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(connection_info.ipSansPeerCertificate(),
                                                            ",");
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_EMAIL_SAN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(
                                           connection_info.emailSansPeerCertificate(), ",");
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_OTHERNAME_SAN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(
                                           connection_info.othernameSansPeerCertificate(), ",");
                                     });
                               }}},
                             {"DOWNSTREAM_LOCAL_URI_SAN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(
                                           connection_info.uriSanLocalCertificate(), ",");
                                     });
                               }}},
                             {"DOWNSTREAM_LOCAL_DNS_SAN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(
                                           connection_info.dnsSansLocalCertificate(), ",");
                                     });
                               }}},
                             {"DOWNSTREAM_LOCAL_IP_SAN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(
                                           connection_info.ipSansLocalCertificate(), ",");
                                     });
                               }}},
                             {"DOWNSTREAM_LOCAL_EMAIL_SAN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(
                                           connection_info.emailSansLocalCertificate(), ",");
                                     });
                               }}},
                             {"DOWNSTREAM_LOCAL_OTHERNAME_SAN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(
                                           connection_info.othernameSansLocalCertificate(), ",");
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_SUBJECT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.subjectPeerCertificate();
                                     });
                               }}},
                             {"DOWNSTREAM_LOCAL_SUBJECT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.subjectLocalCertificate();
                                     });
                               }}},
                             {"DOWNSTREAM_TLS_SESSION_ID",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.sessionId();
                                     });
                               }}},
                             {"DOWNSTREAM_TLS_CIPHER",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.ciphersuiteString();
                                     });
                               }}},
                             {"DOWNSTREAM_TLS_GROUP",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.tlsGroupString();
                                     });
                               }}},
                             {"DOWNSTREAM_TLS_VERSION",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.tlsVersion();
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_FINGERPRINT_256",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.sha256PeerCertificateDigest();
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_FINGERPRINT_1",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.sha1PeerCertificateDigest();
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_SERIAL",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.serialNumberPeerCertificate();
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_CHAIN_FINGERPRINTS_256",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](const absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(
                                           connection_info.sha256PeerCertificateChainDigests(),
                                           ",");
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_CHAIN_FINGERPRINTS_1",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](const absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(
                                           connection_info.sha1PeerCertificateChainDigests(), ",");
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_CHAIN_SERIALS",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](const absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& connection_info) {
                                       return absl::StrJoin(
                                           connection_info.serialNumbersPeerCertificates(), ",");
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_ISSUER",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.issuerPeerCertificate();
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_ISSUER_FINGERPRINT_256",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.sha256PeerCertificateIssuerDigest();
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_ISSUER_SERIAL",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.serialNumberPeerCertificateIssuer();
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_CERT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.urlEncodedPemEncodedPeerCertificate();
                                     });
                               }}},
                             {"DOWNSTREAM_PEER_CERT_CHAIN",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<
                                     StreamInfoSslConnectionInfoViewFormatterProvider>(
                                     [](const Ssl::ConnectionInfo& info) -> absl::string_view {
                                       return info.urlEncodedPemEncodedPeerCertificateChain();
                                     });
                               }}},
                             {"DOWNSTREAM_TRANSPORT_FAILURE_REASON",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       std::optional<std::string> result;
                                       if (!stream_info.downstreamTransportFailureReason()
                                                .empty()) {
                                         result = absl::StrReplaceAll(
                                             stream_info.downstreamTransportFailureReason(),
                                             {{" ", "_"}});
                                       }
                                       return result;
                                     });
                               }}},
                             {"DOWNSTREAM_LOCAL_CLOSE_REASON",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       std::optional<std::string> result;
                                       if (!stream_info.downstreamLocalCloseReason().empty()) {
                                         result = absl::StrReplaceAll(
                                             stream_info.downstreamLocalCloseReason(),
                                             {{" ", "_"}});
                                       }
                                       return result;
                                     });
                               }}},
                             {"UPSTREAM_TRANSPORT_FAILURE_REASON",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       std::optional<std::string> result;
                                       if (stream_info.upstreamInfo().has_value() &&
                                           !stream_info.upstreamInfo()
                                                .value()
                                                .get()
                                                .upstreamTransportFailureReason()
                                                .empty()) {
                                         result = stream_info.upstreamInfo()
                                                      .value()
                                                      .get()
                                                      .upstreamTransportFailureReason();
                                       }
                                       if (result) {
                                         std::replace(result->begin(), result->end(), ' ', '_');
                                       }
                                       return result;
                                     });
                               }}},
                             {"UPSTREAM_DETECTED_CLOSE_TYPE",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringViewFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<absl::string_view> {
                                       if (stream_info.upstreamInfo().has_value()) {
                                         return detectedCloseTypeToString(
                                             stream_info.upstreamInfo()
                                                 ->upstreamDetectedCloseType());
                                       }
                                       return std::nullopt;
                                     });
                               }}},
                             {"UPSTREAM_LOCAL_CLOSE_REASON",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info) {
                                       std::optional<std::string> result;
                                       if (stream_info.upstreamInfo().has_value() &&
                                           !stream_info.upstreamInfo()
                                                .value()
                                                .get()
                                                .upstreamLocalCloseReason()
                                                .empty()) {
                                         result = std::string(stream_info.upstreamInfo()
                                                                  .value()
                                                                  .get()
                                                                  .upstreamLocalCloseReason());
                                       }
                                       if (result) {
                                         std::replace(result->begin(), result->end(), ' ', '_');
                                       }
                                       return result;
                                     });
                               }}},
                             {"HOSTNAME",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 std::optional<std::string> hostname =
                                     SubstitutionFormatUtils::getHostname();
                                 return std::make_unique<StreamInfoStringViewFormatterProvider>(
                                     [hostname](const StreamInfo::StreamInfo&)
                                         -> std::optional<absl::string_view> {
                                       // Owned by the captured optional, which lives as long as
                                       // the provider.
                                       if (!hostname.has_value()) {
                                         return std::nullopt;
                                       }
                                       return absl::string_view(*hostname);
                                     });
                               }}},
                             {"ENVOY_VERSION",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringViewFormatterProvider>(
                                     [](const StreamInfo::StreamInfo&)
                                         -> std::optional<absl::string_view> {
                                       // Static storage that lives for the process lifetime.
                                       return absl::string_view(VersionInfo::version());
                                     });
                               }}},
                             {"FILTER_CHAIN_NAME",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringViewFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<absl::string_view> {
                                       if (const auto info = stream_info.downstreamAddressProvider()
                                                                 .filterChainInfo();
                                           info.has_value()) {
                                         // Owned by the filter chain.
                                         if (!info->name().empty()) {
                                           return info->name();
                                         }
                                       }
                                       return std::nullopt;
                                     });
                               }}},
                             {"LISTENER_NAME",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringViewFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<absl::string_view> {
                                       const auto info =
                                           stream_info.downstreamAddressProvider().listenerInfo();
                                       // Owned by the listener.
                                       if (info.has_value() && !info->name().empty()) {
                                         return info->name();
                                       }
                                       return std::nullopt;
                                     });
                               }}},
                             {"VIRTUAL_CLUSTER_NAME",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringViewFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<absl::string_view> {
                                       // Owned by the stream info.
                                       const auto& name = stream_info.virtualClusterName();
                                       if (!name.has_value()) {
                                         return std::nullopt;
                                       }
                                       return absl::string_view(*name);
                                     });
                               }}},
                             {"TLS_JA3_FINGERPRINT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringViewFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<absl::string_view> {
                                       // Owned by the downstream socket.
                                       const absl::string_view hash =
                                           stream_info.downstreamAddressProvider().ja3Hash();
                                       if (hash.empty()) {
                                         return std::nullopt;
                                       }
                                       return hash;
                                     });
                               }}},
                             {"TLS_JA4_FINGERPRINT",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringViewFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<absl::string_view> {
                                       // Owned by the downstream socket.
                                       const absl::string_view hash =
                                           stream_info.downstreamAddressProvider().ja4Hash();
                                       if (hash.empty()) {
                                         return std::nullopt;
                                       }
                                       return hash;
                                     });
                               }}},
                             {"UNIQUE_ID",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, const std::optional<size_t>&) {
                                 return std::make_unique<StreamInfoStringFormatterProvider>(
                                     [](const StreamInfo::StreamInfo&)
                                         -> std::optional<std::string> {
                                       return std::make_optional<std::string>(
                                           Random::RandomUtility::uuid());
                                     });
                               }}},
                             {"STREAM_ID",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, std::optional<size_t>) {
                                 return std::make_unique<StreamInfoStringViewFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<absl::string_view> {
                                       auto provider = stream_info.getStreamIdProvider();
                                       if (!provider.has_value()) {
                                         return {};
                                       }
                                       // Owned by the stream id provider.
                                       return provider->toStringView();
                                     });
                               }}},
                             {"START_TIME",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL,
                               [](absl::string_view format, std::optional<size_t>) {
                                 return SystemTimeFormatter::make(
                                     format,
                                     std::make_unique<SystemTimeFormatter::TimeFieldExtractor>(
                                         [](const StreamInfo::StreamInfo& stream_info)
                                             -> std::optional<SystemTime> {
                                           return stream_info.startTime();
                                         }));
                               }}},
                             {"START_TIME_LOCAL",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL,
                               [](absl::string_view format, std::optional<size_t>) {
                                 return SystemTimeFormatter::make(
                                     format,
                                     std::make_unique<SystemTimeFormatter::TimeFieldExtractor>(
                                         [](const StreamInfo::StreamInfo& stream_info)
                                             -> std::optional<SystemTime> {
                                           return stream_info.startTime();
                                         }),
                                     true);
                               }}},
                             {"EMIT_TIME",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL,
                               [](absl::string_view format, std::optional<size_t>) {
                                 return SystemTimeFormatter::make(
                                     format,
                                     std::make_unique<SystemTimeFormatter::TimeFieldExtractor>(
                                         [](const StreamInfo::StreamInfo& stream_info)
                                             -> std::optional<SystemTime> {
                                           return stream_info.timeSource().systemTime();
                                         }));
                               }}},
                             {"EMIT_TIME_LOCAL",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL,
                               [](absl::string_view format, std::optional<size_t>) {
                                 return SystemTimeFormatter::make(
                                     format,
                                     std::make_unique<SystemTimeFormatter::TimeFieldExtractor>(
                                         [](const StreamInfo::StreamInfo& stream_info)
                                             -> std::optional<SystemTime> {
                                           return stream_info.timeSource().systemTime();
                                         }),
                                     true);
                               }}},
                             {"DYNAMIC_METADATA",
                              {CommandSyntaxChecker::PARAMS_REQUIRED |
                                   CommandSyntaxChecker::LENGTH_ALLOWED,
                               [](absl::string_view format, std::optional<size_t> max_length) {
                                 absl::string_view filter_namespace;
                                 std::vector<absl::string_view> path;

                                 SubstitutionFormatUtils::parseSubcommand(format, ':',
                                                                          filter_namespace, path);
                                 return std::make_unique<DynamicMetadataFormatter>(
                                     filter_namespace, path, max_length);
                               }}},

                             {"CLUSTER_METADATA",
                              {CommandSyntaxChecker::PARAMS_REQUIRED,
                               [](absl::string_view format, std::optional<size_t> max_length) {
                                 absl::string_view filter_namespace;
                                 std::vector<absl::string_view> path;

                                 SubstitutionFormatUtils::parseSubcommand(format, ':',
                                                                          filter_namespace, path);
                                 return std::make_unique<ClusterMetadataFormatter>(
                                     filter_namespace, path, max_length);
                               }}},
                             {"UPSTREAM_METADATA",
                              {CommandSyntaxChecker::PARAMS_REQUIRED,
                               [](absl::string_view format, std::optional<size_t> max_length) {
                                 absl::string_view filter_namespace;
                                 std::vector<absl::string_view> path;

                                 SubstitutionFormatUtils::parseSubcommand(format, ':',
                                                                          filter_namespace, path);
                                 return std::make_unique<UpstreamHostMetadataFormatter>(
                                     filter_namespace, path, max_length);
                               }}},
                             {"FILTER_STATE",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL |
                                   CommandSyntaxChecker::LENGTH_ALLOWED,
                               [](absl::string_view format, std::optional<size_t> max_length) {
                                 return FilterStateFormatter::create(format, max_length, false);
                               }}},
                             {"UPSTREAM_FILTER_STATE",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL |
                                   CommandSyntaxChecker::LENGTH_ALLOWED,
                               [](absl::string_view format, std::optional<size_t> max_length) {
                                 return FilterStateFormatter::create(format, max_length, true);
                               }}},
                             {"DOWNSTREAM_PEER_CERT_V_START",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL,
                               [](absl::string_view format, std::optional<size_t>) {
                                 return makeTimeFormatter<DownstreamPeerCertVStartFormatter>(
                                     format);
                               }}},
                             {"DOWNSTREAM_PEER_CERT_V_END",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL,
                               [](absl::string_view format, std::optional<size_t>) {
                                 return makeTimeFormatter<DownstreamPeerCertVEndFormatter>(format);
                               }}},
                             {"UPSTREAM_PEER_CERT_V_START",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL,
                               [](absl::string_view format, std::optional<size_t>) {
                                 return makeTimeFormatter<UpstreamPeerCertVStartFormatter>(format);
                               }}},
                             {"UPSTREAM_PEER_CERT_V_END",
                              {CommandSyntaxChecker::PARAMS_OPTIONAL,
                               [](absl::string_view format, std::optional<size_t>) {
                                 return makeTimeFormatter<UpstreamPeerCertVEndFormatter>(format);
                               }}},
                             {"ENVIRONMENT",
                              {CommandSyntaxChecker::PARAMS_REQUIRED |
                                   CommandSyntaxChecker::LENGTH_ALLOWED,
                               [](absl::string_view key, std::optional<size_t> max_length) {
                                 return std::make_unique<EnvironmentFormatter>(key, max_length);
                               }}},
                             {"UPSTREAM_CONNECTION_POOL_READY_DURATION",
                              {CommandSyntaxChecker::COMMAND_ONLY,
                               [](absl::string_view, const std::optional<size_t>&) {
                                 return std::make_unique<StreamInfoDurationFormatterProvider>(
                                     [](const StreamInfo::StreamInfo& stream_info)
                                         -> std::optional<std::chrono::nanoseconds> {
                                       if (auto upstream_info = stream_info.upstreamInfo();
                                           upstream_info.has_value()) {
                                         if (auto connection_pool_callback_latency =
                                                 upstream_info.value()
                                                     .get()
                                                     .upstreamTiming()
                                                     .connectionPoolCallbackLatency();
                                             connection_pool_callback_latency.has_value()) {
                                           return connection_pool_callback_latency;
                                         }
                                       }
                                       return std::nullopt;
                                     });
                               }}},
                         });
}

class BuiltInStreamInfoCommandParser : public CommandParser {
public:
  BuiltInStreamInfoCommandParser() = default;

  // CommandParser
  absl::StatusOr<FormatterProviderPtr> parse(absl::string_view command,
                                             absl::string_view sub_command,
                                             std::optional<size_t> max_length) const override {

    auto it = getKnownStreamInfoFormatterProviders().find(command);

    // No throw because the stream info command parser may not be the last parser and other
    // formatter parsers may be tried.
    if (it == getKnownStreamInfoFormatterProviders().end()) {
      return nullptr;
    }
    // Check flags for the command.
    RETURN_IF_NOT_OK(Envoy::Formatter::CommandSyntaxChecker::verifySyntax(
        (*it).second.first, command, sub_command, max_length));

    StreamInfoFormatterResult result = (*it).second.second(sub_command, max_length);
    RETURN_IF_NOT_OK_REF(result.status());

    return (std::move(result)).value();
  }
};

std::string DefaultBuiltInStreamInfoCommandParserFactory::name() const {
  return "envoy.built_in_formatters.stream_info.default";
}

CommandParserPtr DefaultBuiltInStreamInfoCommandParserFactory::createCommandParser() const {
  return std::make_unique<BuiltInStreamInfoCommandParser>();
}

REGISTER_FACTORY(DefaultBuiltInStreamInfoCommandParserFactory, BuiltInCommandParserFactory);

} // namespace Formatter
} // namespace Envoy
