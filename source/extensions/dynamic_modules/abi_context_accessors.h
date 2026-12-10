#pragma once

#include <optional>

#include "envoy/common/optref.h"
#include "envoy/formatter/http_formatter_context.h"
#include "envoy/http/header_map.h"
#include "envoy/stream_info/stream_info.h"

#include "source/extensions/dynamic_modules/abi/abi.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

using HeadersMapOptConstRef = OptRef<const Http::HeaderMap>;

// A module buffer is valid when its pointer is non-null or its length is zero. A null pointer with
// a non-zero length violates the ABI contract, so callbacks reject it instead of dereferencing it.
inline bool isValidModuleBuffer(envoy_dynamic_module_type_module_buffer buffer) {
  return buffer.ptr != nullptr || buffer.length == 0;
}

/**
 * Shared context accessors used by Dynamic Module extensions to expose Envoy request and
 * response state across the C ABI boundary. The access logger and formatter extensions both wrap
 * these helpers in their own callbacks, so the generic attribute, header, metadata, and local reply
 * body logic lives in a single place.
 *
 * All buffers returned point into Envoy-owned memory that is valid for the duration of the
 * originating callback. The helpers never allocate or copy.
 */
class ContextAccessor {
public:
  struct HttpAttributeContext {
    const Http::RequestHeaderMap* request_headers{};
    const Http::ResponseHeaderMap* response_headers{};
    const Http::ResponseTrailerMap* response_trailers{};
    const Http::RequestTrailerMap* request_trailers{};
  };

  // Resolve the header map for the given type from the formatting context. Supported types are
  // RequestHeader, RequestTrailer, ResponseHeader, and ResponseTrailer.
  static HeadersMapOptConstRef headerMapByType(const Formatter::Context& context,
                                               envoy_dynamic_module_type_http_header_type type);

  // Fill result_headers with all entries of the resolved header map. The array must be
  // pre-allocated with at least map->size() entries.
  static bool getHeaders(HeadersMapOptConstRef map,
                         envoy_dynamic_module_type_envoy_http_header* result_headers);

  // Look up a single header value by key. index selects the value for multi-value headers and
  // total_count_out, when non-null, receives the total number of values for the key.
  static bool getHeaderValue(HeadersMapOptConstRef map, envoy_dynamic_module_type_module_buffer key,
                             envoy_dynamic_module_type_envoy_buffer* result, size_t index,
                             size_t* total_count_out);

  // Get a string attribute from the stream info. Returns false when the attribute is unavailable or
  // not a string.
  static bool getAttributeString(const StreamInfo::StreamInfo& stream_info,
                                 envoy_dynamic_module_type_attribute_id attribute_id,
                                 envoy_dynamic_module_type_envoy_buffer* result);

  // Get an integer attribute from the stream info. Returns false when the attribute is unavailable
  // or not an integer.
  static bool getAttributeInt(const StreamInfo::StreamInfo& stream_info,
                              envoy_dynamic_module_type_attribute_id attribute_id, uint64_t* result,
                              const HttpAttributeContext* http_context = nullptr);

  // Get an integer attribute using the formatting context for HTTP header state. HTTP-only
  // attributes are unavailable for non-HTTP streams.
  static bool getAttributeInt(const StreamInfo::StreamInfo& stream_info,
                              const Formatter::Context& context,
                              envoy_dynamic_module_type_attribute_id attribute_id,
                              uint64_t* result);

  // Get a boolean attribute from the stream info. Returns false when the attribute is unavailable
  // or not a boolean.
  static bool getAttributeBool(const StreamInfo::StreamInfo& stream_info,
                               envoy_dynamic_module_type_attribute_id attribute_id, bool* result);

  // fill timing_out with the stream's timing snapshot, using -1 for unavailable values
  static void getTimingInfo(const StreamInfo::StreamInfo* stream_info,
                            envoy_dynamic_module_type_timing_info* timing_out);
  static void getTimingInfoV2(const StreamInfo::StreamInfo* stream_info,
                              envoy_dynamic_module_type_timing_info_v2* timing_out);

  // Get a string value from dynamic metadata by filter name and dotted key path. Returns false
  // when the path is absent or the value is not a string.
  static bool getDynamicMetadata(const StreamInfo::StreamInfo& stream_info,
                                 envoy_dynamic_module_type_module_buffer filter_name,
                                 envoy_dynamic_module_type_module_buffer path,
                                 envoy_dynamic_module_type_envoy_buffer* result);

  // Get a number value from dynamic metadata by filter name and dotted key path. Returns false
  // when the path is absent or the value is not a number.
  static bool getDynamicMetadataNumber(const StreamInfo::StreamInfo& stream_info,
                                       envoy_dynamic_module_type_module_buffer filter_name,
                                       envoy_dynamic_module_type_module_buffer path,
                                       double* result);

  // Get a bool value from dynamic metadata by filter name and dotted key path. Returns false when
  // the path is absent or the value is not a bool.
  static bool getDynamicMetadataBool(const StreamInfo::StreamInfo& stream_info,
                                     envoy_dynamic_module_type_module_buffer filter_name,
                                     envoy_dynamic_module_type_module_buffer path, bool* result);

  // Get a bytes value from filter state by key. Only objects stored as Router::StringAccessor,
  // which is what setFilterStateBytes() creates, are readable. Returns false when the key is absent
  // or holds a different object type. Takes a const StreamInfo because FilterState::getDataReadOnly
  // is const, so read-only contexts can use it too.
  static bool getFilterStateBytes(const StreamInfo::StreamInfo& stream_info,
                                  envoy_dynamic_module_type_module_buffer key,
                                  envoy_dynamic_module_type_envoy_buffer* result);

  // Get a field of the filter state object stored under key, without serializing the object. The
  // source selects the stream's own filter state or the filter state of the connection used by its
  // selected upstream attempt. Returns monostate when the source is unknown or has no filter state,
  // when no object is stored under key, when the object has no field support, or when it has no
  // value for field.
  static StreamInfo::FilterState::Object::FieldType
  getFilterStateField(const StreamInfo::StreamInfo& stream_info,
                      envoy_dynamic_module_type_filter_state_source source,
                      envoy_dynamic_module_type_module_buffer key,
                      envoy_dynamic_module_type_module_buffer field);

  // Get the local reply body from the formatting context. Returns false when there is no body.
  static bool getLocalReplyBody(const Formatter::Context& context,
                                envoy_dynamic_module_type_envoy_buffer* result);

  // Set a string value in dynamic metadata, merging into the named filter namespace.
  static void setDynamicMetadataString(StreamInfo::StreamInfo& stream_info,
                                       absl::string_view filter_name, absl::string_view key,
                                       absl::string_view value);

  // Set a number value in dynamic metadata, merging into the named filter namespace.
  static void setDynamicMetadataNumber(StreamInfo::StreamInfo& stream_info,
                                       absl::string_view filter_name, absl::string_view key,
                                       double value);

  // Set multiple string values in dynamic metadata, merging into the named filter namespace once.
  // An empty array is a no-op and does not create the namespace.
  static void
  setDynamicMetadataStringBatch(StreamInfo::StreamInfo& stream_info, absl::string_view filter_name,
                                const envoy_dynamic_module_type_module_key_value_pair* entries,
                                size_t entries_size);

  // Set dynamic metadata from a serialized google.protobuf.Struct, merging into the named filter
  // namespace. An empty struct is a no-op and does not create the namespace. Returns false when
  // the buffer does not parse.
  static bool setDynamicMetadataStruct(StreamInfo::StreamInfo& stream_info,
                                       absl::string_view filter_name,
                                       absl::string_view serialized_struct);

  // Set typed dynamic metadata from a serialized google.protobuf.Any, replacing the entry of the
  // named filter namespace. Returns false when the buffer does not parse or has no type URL.
  static bool setDynamicTypedMetadata(StreamInfo::StreamInfo& stream_info,
                                      absl::string_view filter_name,
                                      absl::string_view serialized_any);

  // Whether filter state would store key at life_span, logging at debug when it would not.
  // FilterState refuses, with an ENVOY_BUG, a key already stored at a different life span.
  static bool canSetFilterState(const StreamInfo::FilterStateSharedPtr& filter_state,
                                absl::string_view key, StreamInfo::FilterState::LifeSpan life_span);

  // Set a string value in filter state. When life_span or stream_sharing is set, it is passed to
  // setData. Returns false when there is no filter state or canSetFilterState refuses the key.
  static bool setFilterStateBytes(
      StreamInfo::StreamInfo& stream_info, absl::string_view key, absl::string_view value,
      std::optional<StreamInfo::FilterState::LifeSpan> life_span = std::nullopt,
      std::optional<StreamInfo::StreamSharingMayImpactPooling> stream_sharing = std::nullopt);

  // Set a typed filter state object from serialized bytes using the registered ObjectFactory.
  // Returns false when no factory is registered for key, it rejects value, or canSetFilterState
  // refuses the key.
  static bool
  setFilterStateTyped(StreamInfo::StreamInfo& stream_info, absl::string_view key,
                      absl::string_view value,
                      std::optional<StreamInfo::FilterState::LifeSpan> life_span = std::nullopt);

  // Convert an Envoy access log type to the ABI enum. Unknown values map to NotSet so that only
  // valid enumerators ever cross the ABI boundary.
  static envoy_dynamic_module_type_access_log_type
  accessLogTypeToAbi(Formatter::AccessLogType log_type);
};

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
