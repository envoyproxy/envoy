#include <chrono>
#include <cstddef>
#include <cstdint>

#include "envoy/config/core/v3/socket_option.pb.h"
#include "envoy/registry/registry.h"

#include "source/common/http/header_map_impl.h"
#include "source/common/http/message_impl.h"
#include "source/common/http/utility.h"
#include "source/common/network/socket_option_impl.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/tracing/null_span_impl.h"
#include "source/common/tracing/tracer_impl.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/abi_context_accessors.h"
#include "source/extensions/dynamic_modules/abi_conversions.h"
#include "source/extensions/filters/http/dynamic_modules/filter.h"

#include "absl/base/attributes.h"

// NOLINT(namespace-envoy)

namespace {

using Envoy::enumToInt;
using Envoy::OptRef;
using Envoy::Extensions::DynamicModules::ContextAccessor;
using Envoy::Extensions::DynamicModules::HeadersMapOptConstRef;
using Envoy::Extensions::DynamicModules::narrowToInt;
using Envoy::Extensions::DynamicModules::HttpFilters::DynamicModuleHttpFilter;
using Envoy::Extensions::DynamicModules::HttpFilters::DynamicModuleHttpFilterConfig;
using Envoy::Extensions::DynamicModules::HttpFilters::DynamicModuleHttpFilterConfigScheduler;
using Envoy::Extensions::DynamicModules::HttpFilters::DynamicModuleHttpFilterConfigSharedPtr;
using Envoy::Extensions::DynamicModules::HttpFilters::DynamicModuleHttpFilterScheduler;
using Envoy::Extensions::DynamicModules::HttpFilters::DynamicModuleHttpPerRouteFilterConfig;
using Envoy::Extensions::DynamicModules::HttpFilters::ThreadLocalMetricVecCache;
using Envoy::Http::RequestHeaderMapImpl;
using Envoy::Http::RequestHeaderMapOptRef;
using Envoy::Http::RequestTrailerMapImpl;
using Envoy::Http::ResponseHeaderMap;
using Envoy::Http::ResponseHeaderMapImpl;
using Envoy::Http::ResponseTrailerMapImpl;
namespace Buffer = Envoy::Buffer;
namespace Grpc = Envoy::Grpc;
namespace Http = Envoy::Http;
namespace Network = Envoy::Network;
namespace Protobuf = Envoy::Protobuf;
namespace Router = Envoy::Router;
namespace Ssl = Envoy::Ssl;
namespace Stats = Envoy::Stats;
namespace StreamInfo = Envoy::StreamInfo;
namespace Tracing = Envoy::Tracing;
namespace Upstream = Envoy::Upstream;

using Envoy::Extensions::DynamicModules::MetricRegistry;

void bodyBufferToModule(const Buffer::Instance& buffer,
                        envoy_dynamic_module_type_envoy_buffer* result_buffer_vector) {
  auto raw_slices = buffer.getRawSlices(std::nullopt);
  auto counter = 0;
  for (const auto& slice : raw_slices) {
    result_buffer_vector[counter].length = slice.len_;
    result_buffer_vector[counter].ptr = static_cast<char*>(slice.mem_);
    counter++;
  }
}

// The pool keeps every label value it encodes until the pool is destroyed, and the scope copies the
// names it keeps, so callers pass a pool that lives only for the one record.
static Stats::StatNameTagVector buildTagsForModuleMetric(
    Stats::StatNameDynamicPool& stat_name_pool, const Stats::StatNameVec& label_names,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length) {

  ASSERT(label_values_length == label_names.size());
  Stats::StatNameTagVector tags;
  tags.reserve(label_values_length);
  for (size_t i = 0; i < label_values_length; i++) {
    absl::string_view label_value_view(label_values[i].ptr, label_values[i].length);
    auto label_value = stat_name_pool.add(label_value_view);
    tags.push_back(Stats::StatNameTag(label_names[i], label_value));
  }
  return tags;
}

// Returns the child of a labeled metric for one label value tuple. A tuple the calling thread has
// resolved before comes from the config's cache, which skips interning the label values and
// building the tagged name that the stats store looks up. It stays out of line, so the unlabeled
// path of each metric callback keeps its size.
template <class MetricType, class VecHandle>
ABSL_ATTRIBUTE_NOINLINE MetricType&
resolveLabeledMetric(DynamicModuleHttpFilter& filter, size_t id, const VecHandle& vec,
                     envoy_dynamic_module_type_module_buffer* label_values,
                     size_t label_values_length) {
  DynamicModuleHttpFilterConfig& config = *filter.getFilterConfigSharedPtr();
  ThreadLocalMetricVecCache* cache = config.metricVecCache();
  char key_buffer[ThreadLocalMetricVecCache::MaxKeyLength];
  absl::string_view key;
  if (cache != nullptr) {
    key = ThreadLocalMetricVecCache::makeKey(id, label_values, label_values_length, key_buffer);
    if (key.empty()) {
      // The tuple is too long to cache, or the metric ID is out of the key's range.
      cache = nullptr;
    } else if (MetricType* cached = cache->find<MetricType>(key); cached != nullptr) {
      return *cached;
    }
  }
  Stats::StatNameDynamicPool dynamic_pool(filter.symbolTable());
  auto tags =
      buildTagsForModuleMetric(dynamic_pool, vec.labelNames(), label_values, label_values_length);
  MetricType& metric = vec.resolve(config.metrics().scope(), tags);
  if (cache != nullptr && cache->insert(key, metric)) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "the labeled metric cache of filter {} on this thread is full at {} "
                        "entries, so a label value tuple it does not hold is resolved on every "
                        "record",
                        config.filterName(), ThreadLocalMetricVecCache::MaxEntries);
  }
  return metric;
}

bool skipEmptyBufferedAppend() {
  return ENVOY_RUNTIME_FEATURE_ENABLED(
      "envoy.reloadable_features.dynamic_modules_skip_empty_buffered_append");
}

bool emptySslAttributeIsAbsent() {
  return ENVOY_RUNTIME_FEATURE_ENABLED(
      "envoy.reloadable_features.dynamic_modules_http_empty_ssl_attribute_absent");
}

// Converts a module owned buffer to a string view, tolerating the null buffer that a module passes
// to mean "absent" rather than constructing a string view from a null pointer.
absl::string_view moduleBufferToStringView(envoy_dynamic_module_type_module_buffer buffer) {
  if (buffer.ptr == nullptr || buffer.length == 0) {
    return {};
  }
  return absl::string_view(buffer.ptr, buffer.length);
}

// Hands a subscribed secret's current value to the module, or reports that the ID is unknown.
bool secretToModuleBuffer(const std::string* secret,
                          envoy_dynamic_module_type_envoy_buffer* result) {
  if (secret == nullptr) {
    return false;
  }
  result->ptr = secret->data();
  result->length = secret->size();
  return true;
}

using HeadersMapOptConstRef = OptRef<const Http::HeaderMap>;
using HeadersMapOptRef = OptRef<Http::HeaderMap>;

HeadersMapOptRef getHeaderMapByType(DynamicModuleHttpFilter* filter,
                                    envoy_dynamic_module_type_http_header_type header_type) {
  switch (header_type) {
  case envoy_dynamic_module_type_http_header_type_RequestHeader:
    return filter->requestHeaders();
  case envoy_dynamic_module_type_http_header_type_RequestTrailer:
    return filter->requestTrailers();
  case envoy_dynamic_module_type_http_header_type_ResponseHeader:
    return filter->responseHeaders();
  case envoy_dynamic_module_type_http_header_type_ResponseTrailer:
    return filter->responseTrailers();
  default:
    return {};
  }
}

bool getHeaderValueImpl(HeadersMapOptConstRef map, envoy_dynamic_module_type_module_buffer key,
                        envoy_dynamic_module_type_envoy_buffer* result, size_t index,
                        size_t* optional_size) {
  if (!map.has_value()) {
    *result = {.ptr = nullptr, .length = 0};
    if (optional_size != nullptr) {
      *optional_size = 0;
    }
    return false;
  }
  absl::string_view key_view(key.ptr, key.length);

  // TODO: we might want to avoid copying the key here by trusting the key is already lower case.
  const auto values = map->get(Envoy::Http::LowerCaseString(key_view));
  if (optional_size != nullptr) {
    *optional_size = values.size();
  }

  if (index >= values.size()) {
    *result = {.ptr = nullptr, .length = 0};
    return false;
  }

  const auto value = values[index]->value().getStringView();
  *result = {.ptr = const_cast<char*>(value.data()), .length = value.size()};
  return true;
}

bool getHeaderValuesImpl(HeadersMapOptConstRef map, envoy_dynamic_module_type_module_buffer key,
                         envoy_dynamic_module_type_envoy_buffer* result_buffer) {
  if (!map.has_value()) {
    return false;
  }
  absl::string_view key_view(key.ptr, key.length);
  const auto values = map->get(Envoy::Http::LowerCaseString(key_view));
  for (size_t i = 0; i < values.size(); i++) {
    const auto value = values[i]->value().getStringView();
    result_buffer[i] = {.ptr = const_cast<char*>(value.data()), .length = value.size()};
  }
  return true;
}

bool addHeaderValueImpl(HeadersMapOptRef map, envoy_dynamic_module_type_module_buffer key,
                        envoy_dynamic_module_type_module_buffer value) {
  if (!map.has_value()) {
    return false;
  }
  if (value.ptr == nullptr || value.length == 0) {
    return false;
  }
  absl::string_view key_view(key.ptr, key.length);
  absl::string_view value_view(value.ptr, value.length);
  map->addCopy(Envoy::Http::LowerCaseString(key_view), value_view);
  return true;
}

bool setHeaderValueImpl(HeadersMapOptRef map, envoy_dynamic_module_type_module_buffer key,
                        envoy_dynamic_module_type_module_buffer value) {
  if (!map.has_value()) {
    return false;
  }
  absl::string_view key_view(key.ptr, key.length);
  if (value.ptr == nullptr || value.length == 0) {
    map->remove(Envoy::Http::LowerCaseString(key_view));
    return true;
  }
  absl::string_view value_view(value.ptr, value.length);
  // TODO: we might want to avoid copying the key here by trusting the key is already lower case.
  map->setCopy(Envoy::Http::LowerCaseString(key_view), value_view);
  return true;
}

bool getHeadersImpl(HeadersMapOptConstRef map,
                    envoy_dynamic_module_type_envoy_http_header* result_headers) {
  if (!map) {
    return false;
  }
  size_t i = 0;
  map->iterate([&i, &result_headers](const Http::HeaderEntry& header) -> Http::HeaderMap::Iterate {
    auto& key = header.key();
    result_headers[i].key_ptr = const_cast<char*>(key.getStringView().data());
    result_headers[i].key_length = key.size();
    auto& value = header.value();
    result_headers[i].value_ptr = const_cast<char*>(value.getStringView().data());
    result_headers[i].value_length = value.size();
    i++;
    return Http::HeaderMap::Iterate::Continue;
  });
  return true;
}

bool headerAsAttribute(HeadersMapOptConstRef map, const Envoy::Http::LowerCaseString& header,
                       envoy_dynamic_module_type_envoy_buffer* result) {
  if (!map.has_value()) {
    return false;
  }
  auto lower_header = header.get();
  return getHeaderValueImpl(map, {.ptr = lower_header.data(), .length = lower_header.size()},
                            result, 0, nullptr);
}

// A null entry means the header is absent, in which case we leave the attribute unset rather than
// reporting it as an empty string.
bool headerEntryAsAttribute(const Envoy::Http::HeaderEntry* entry,
                            envoy_dynamic_module_type_envoy_buffer* result) {
  if (entry == nullptr) {
    return false;
  }
  const absl::string_view value = entry->value().getStringView();
  *result = {.ptr = const_cast<char*>(value.data()), .length = value.size()};
  return true;
}

const Buffer::Instance* getBufferByType(DynamicModuleHttpFilter* filter,
                                        envoy_dynamic_module_type_http_body_type body_type) {
  switch (body_type) {
  case envoy_dynamic_module_type_http_body_type_ReceivedRequestBody:
    return filter->current_request_body_;
  case envoy_dynamic_module_type_http_body_type_BufferedRequestBody:
    return filter->decoder_callbacks_ != nullptr ? filter->decoder_callbacks_->decodingBuffer()
                                                 : nullptr;
  case envoy_dynamic_module_type_http_body_type_ReceivedResponseBody:
    return filter->current_response_body_;
  case envoy_dynamic_module_type_http_body_type_BufferedResponseBody:
    return filter->encoder_callbacks_ != nullptr ? filter->encoder_callbacks_->encodingBuffer()
                                                 : nullptr;
  default:
    return nullptr;
  }
}

bool getSslInfo(
    OptRef<const Network::Connection> connection,
    std::function<OptRef<const std::string>(const Ssl::ConnectionInfoConstSharedPtr)> get_san_func,
    envoy_dynamic_module_type_envoy_buffer* result) {
  if (!connection.has_value() || !connection->ssl()) {
    return false;
  }
  const Ssl::ConnectionInfoConstSharedPtr ssl = connection->ssl();
  OptRef<const std::string> ssl_attribute = get_san_func(ssl);
  if (!ssl_attribute.has_value()) {
    return false;
  }
  const std::string& attribute = ssl_attribute.value();
  // An empty value, such as the peer certificate subject on a connection whose peer sent no
  // certificate, reads as absent, as the shared context accessor reads it for other categories.
  if (attribute.empty() && emptySslAttributeIsAbsent()) {
    return false;
  }
  *result = {attribute.data(), attribute.size()};
  return true;
}

/**
 * Helper to get the metadata namespace from the metadata.
 * @param metadata is the metadata to search in.
 * @param ns is the namespace of the metadata.
 * @return the metadata namespace if it exists, nullptr otherwise.
 *
 * This will be reused by all envoy_dynamic_module_type_metadata_source where
 * each variant differs in the returned type of the metadata. For example, route metadata will
 * return OptRef vs upstream host metadata will return a shared pointer.
 */
const Protobuf::Struct* getMetadataNamespaceImpl(const envoy::config::core::v3::Metadata& metadata,
                                                 envoy_dynamic_module_type_module_buffer ns) {
  absl::string_view namespace_view{ns.ptr, ns.length};
  auto metadata_namespace = metadata.filter_metadata().find(namespace_view);
  if (metadata_namespace == metadata.filter_metadata().end()) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        fmt::format("namespace {} not found in metadata", namespace_view));
    return nullptr;
  }
  return &metadata_namespace->second;
}

/**
 * Helper to get the metadata object from the stream info.
 * @param filter_envoy_ptr is the pointer to the DynamicModuleHttpFilter object of the
 * corresponding HTTP filter.
 * @param metadata_source the location of the metadata to use.
 * @return the metadata object if it exists, nullptr otherwise.
 */
const envoy::config::core::v3::Metadata*
getMetadata(envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
            envoy_dynamic_module_type_metadata_source metadata_source) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto* callbacks = filter->callbacks();
  if (!callbacks) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "callbacks are not available");
    return nullptr;
  }
  auto& stream_info = callbacks->streamInfo();

  switch (metadata_source) {
  case envoy_dynamic_module_type_metadata_source_Dynamic: {
    return &stream_info.dynamicMetadata();
  }
  case envoy_dynamic_module_type_metadata_source_Route: {
    auto route = stream_info.route();
    if (route) {
      return &route->metadata();
    }
    break;
  }
  case envoy_dynamic_module_type_metadata_source_Cluster: {
    auto clusterInfo = callbacks->clusterInfo();
    if (clusterInfo) {
      return &clusterInfo->metadata();
    }
    break;
  }
  case envoy_dynamic_module_type_metadata_source_Host: {
    std::shared_ptr<StreamInfo::UpstreamInfo> upstreamInfo = stream_info.upstreamInfo();
    if (upstreamInfo) {
      Upstream::HostDescriptionConstSharedPtr hostInfo = upstreamInfo->upstreamHost();
      if (hostInfo) {
        Upstream::MetadataConstSharedPtr metadata = hostInfo->metadata();
        if (metadata) {
          return filter->metadata_scratch_.emplace_back(std::move(metadata)).get();
        }
      }
    }
    break;
  }
  case envoy_dynamic_module_type_metadata_source_HostLocality: {
    std::shared_ptr<StreamInfo::UpstreamInfo> upstreamInfo = stream_info.upstreamInfo();
    if (upstreamInfo) {
      Upstream::HostDescriptionConstSharedPtr hostInfo = upstreamInfo->upstreamHost();
      if (hostInfo) {
        Upstream::MetadataConstSharedPtr metadata = hostInfo->localityMetadata();
        if (metadata) {
          return filter->metadata_scratch_.emplace_back(std::move(metadata)).get();
        }
      }
    }
    break;
  }
  }
  ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                      "metadata is not available");
  return nullptr;
}

/**
 * Helper to get the metadata namespace from the stream info. Uses getMetadata() to resolve
 * the metadata source, then looks up the namespace within it.
 * @param filter_envoy_ptr is the pointer to the DynamicModuleHttpFilter object of the
 * corresponding HTTP filter.
 * @param metadata_source the location of the metadata to use.
 * @param ns is the namespace of the metadata.
 * @return the metadata namespace if it exists, nullptr otherwise.
 */
const Protobuf::Struct*
getMetadataNamespace(envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
                     envoy_dynamic_module_type_metadata_source metadata_source,
                     envoy_dynamic_module_type_module_buffer ns) {
  const auto* metadata = getMetadata(filter_envoy_ptr, metadata_source);
  if (!metadata) {
    return nullptr;
  }
  return getMetadataNamespaceImpl(*metadata, ns);
}

/**
 * Helper to get the dynamic metadata namespace from the stream info. if the namespace does not
 * exist, it will be create, assuming stream info is available.
 * @param filter_envoy_ptr is the pointer to the DynamicModuleHttpFilter object of the
 * corresponding HTTP filter.
 * @param namespace_ptr is the namespace of the dynamic metadata.
 * @param namespace_length is the length of the namespace.
 * @return the metadata namespace if it exists, nullptr otherwise.
 */
Protobuf::Struct*
getDynamicMetadataNamespace(envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
                            envoy_dynamic_module_type_module_buffer ns) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto stream_info = filter->streamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return nullptr;
  }
  auto metadata = stream_info->dynamicMetadata().mutable_filter_metadata();
  absl::string_view namespace_view{ns.ptr, ns.length};
  auto metadata_namespace = metadata->find(namespace_view);
  if (metadata_namespace == metadata->end()) {
    metadata_namespace = metadata->emplace(namespace_view, Protobuf::Struct{}).first;
  }
  return &metadata_namespace->second;
}

/**
 * Helper to get the metadata value from the metadata namespace.
 *
 * @param filter_envoy_ptr is the pointer to the DynamicModuleHttpFilter object of the
 * corresponding HTTP filter.
 * @param namespace_ptr is the namespace of the dynamic metadata.
 * @param namespace_length is the length of the namespace.
 * @param key_ptr is the key of the dynamic metadata.
 * @param key_length is the length of the key.
 * @return the metadata value if it exists, nullptr otherwise.
 */
const Protobuf::Value*
getMetadataValue(envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
                 envoy_dynamic_module_type_metadata_source metadata_source,
                 envoy_dynamic_module_type_module_buffer ns,
                 envoy_dynamic_module_type_module_buffer key) {
  auto metadata_namespace = getMetadataNamespace(filter_envoy_ptr, metadata_source, ns);
  if (!metadata_namespace) {
    return nullptr;
  }
  absl::string_view key_view(key.ptr, key.length);
  auto key_metadata = metadata_namespace->fields().find(key_view);
  if (key_metadata == metadata_namespace->fields().end()) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        fmt::format("key {} not found in metadata namespace", key_view));
    return nullptr;
  }
  return &key_metadata->second;
}

// Resolve a path through any combination of structs and lists.
const Protobuf::Value*
getMetadataValueByPath(envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
                       envoy_dynamic_module_type_metadata_source metadata_source,
                       envoy_dynamic_module_type_module_buffer ns,
                       const envoy_dynamic_module_type_module_metadata_path_component* path,
                       size_t path_length) {
  if (path_length == 0) {
    return nullptr;
  }
  auto& logger = Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules);
  if (path[0].kind != envoy_dynamic_module_type_metadata_path_component_kind_Key) {
    ENVOY_LOG_TO_LOGGER(logger, debug, "metadata path must start with a key");
    return nullptr;
  }
  const auto* value = getMetadataValue(filter_envoy_ptr, metadata_source, ns, path[0].key);
  if (value == nullptr) {
    return nullptr;
  }
  for (size_t i = 1; i < path_length; ++i) {
    const auto& component = path[i];
    switch (component.kind) {
    case envoy_dynamic_module_type_metadata_path_component_kind_Key: {
      const absl::string_view key(component.key.ptr, component.key.length);
      if (!value->has_struct_value()) {
        ENVOY_LOG_TO_LOGGER(logger, debug, "metadata path component {} needs a struct for key '{}'",
                            i, key);
        return nullptr;
      }
      const auto& fields = value->struct_value().fields();
      const auto it = fields.find(key);
      if (it == fields.end()) {
        ENVOY_LOG_TO_LOGGER(logger, debug, "metadata path component {} key '{}' not found", i, key);
        return nullptr;
      }
      value = &it->second;
      break;
    }
    case envoy_dynamic_module_type_metadata_path_component_kind_Index: {
      if (!value->has_list_value()) {
        ENVOY_LOG_TO_LOGGER(logger, debug, "metadata path component {} needs a list for index {}",
                            i, component.index);
        return nullptr;
      }
      const auto& list = value->list_value();
      if (component.index >= static_cast<size_t>(list.values_size())) {
        ENVOY_LOG_TO_LOGGER(logger, debug,
                            "metadata path component {} index {} out of range for list of size {}",
                            i, component.index, list.values_size());
        return nullptr;
      }
      value = &list.values(component.index);
      break;
    }
    default:
      ENVOY_LOG_TO_LOGGER(logger, debug, "metadata path component {} has unknown kind {}", i,
                          static_cast<int>(component.kind));
      return nullptr;
    }
  }
  return value;
}

/**
 * Helper to get the metadata list value from the metadata namespace.
 *
 * @param filter_envoy_ptr is the pointer to the DynamicModuleHttpFilter object of the
 * corresponding HTTP filter.
 * @param namespace_ptr is the namespace of the dynamic metadata.
 * @param namespace_length is the length of the namespace.
 * @param key_ptr is the key of the dynamic metadata.
 * @param key_length is the length of the key.
 * @return the metadata list value if it exists and is a list, nullptr otherwise.
 */
const Protobuf::ListValue*
getMetadataListValue(envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
                     envoy_dynamic_module_type_metadata_source metadata_source,
                     envoy_dynamic_module_type_module_buffer ns,
                     envoy_dynamic_module_type_module_buffer key) {
  auto* metadata_value = getMetadataValue(filter_envoy_ptr, metadata_source, ns, key);
  if (!metadata_value) {
    return nullptr;
  }
  if (!metadata_value->has_list_value()) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        fmt::format("metadata value for key {} is not a list",
                                    absl::string_view(key.ptr, key.length)));
    return nullptr;
  }
  return &metadata_value->list_value();
}

/**
 * Helper to get the dynamic metadata value from the stream info. if the key does not exist, it will
 * be created, assuming stream info is available.
 *
 * @param filter_envoy_ptr is the pointer to the DynamicModuleHttpFilter object of the
 * corresponding HTTP filter.
 * @param namespace_ptr is the namespace of the dynamic metadata.
 * @param namespace_length is the length of the namespace.
 * @param key_ptr is the key of the dynamic metadata.
 * @param key_length is the length of the key.
 * @return the metadata value if it exists or is created, nullptr if stream info is not available.
 */
Protobuf::Value*
getMutableDynamicMetadataValue(envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
                               envoy_dynamic_module_type_module_buffer ns,
                               envoy_dynamic_module_type_module_buffer key) {
  auto* metadata_namespace = getDynamicMetadataNamespace(filter_envoy_ptr, ns);
  if (!metadata_namespace) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        fmt::format("metadata namespace {} is not available",
                                    absl::string_view(ns.ptr, ns.length)));
    return nullptr;
  }
  absl::string_view key_view(key.ptr, key.length);
  return &(*metadata_namespace->mutable_fields())[key_view];
}

/**
 * Helper to get the dynamic metadata list value from the stream info. if the key does not exist, it
 * will be created as a list, assuming stream info is available.
 *
 * @param filter_envoy_ptr is the pointer to the DynamicModuleHttpFilter object of the
 * corresponding HTTP filter.
 * @param namespace_ptr is the namespace of the dynamic metadata.
 * @param namespace_length is the length of the namespace.
 * @param key_ptr is the key of the dynamic metadata.
 * @param key_length is the length of the key.
 * @return the metadata list value if it exists or is created as a list, nullptr if stream info is
 * not available or if an existing non-list value exists for the key.
 */
Protobuf::ListValue*
getMutableDynamicMetadataListValue(envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
                                   envoy_dynamic_module_type_module_buffer ns,
                                   envoy_dynamic_module_type_module_buffer key) {
  auto* metadata_value = getMutableDynamicMetadataValue(filter_envoy_ptr, ns, key);
  if (!metadata_value) {
    return nullptr;
  }

  if (metadata_value->kind_case() == Protobuf::Value::KindCase::KIND_NOT_SET ||
      metadata_value->has_list_value()) {
    return metadata_value->mutable_list_value();
  }
  // If the value is set and is not a list, log and return nullptr since we don't want to overwrite
  // existing non-list values.
  ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                      fmt::format("metadata value for key {} is not a list",
                                  absl::string_view(key.ptr, key.length)));
  return nullptr;
}

// Wraps an opaque, module-owned object in filter state and calls the module destructor exactly once
// on destruction. Non-serializable: it declines serialization and field support so it is never
// written to bytes. Holds a shared_ptr to the filter config so the module .so cannot unload while
// this live destructor pointer into it exists; a Connection-lifespan entry may outlive the stream.
class DynamicModuleFilterStateObject : public StreamInfo::FilterState::Object {
public:
  DynamicModuleFilterStateObject(
      DynamicModuleHttpFilterConfigSharedPtr config,
      envoy_dynamic_module_type_filter_state_object_module_ptr object,
      envoy_dynamic_module_type_filter_state_object_destructor destructor)
      : config_(std::move(config)), object_(object), destructor_(destructor) {}
  ~DynamicModuleFilterStateObject() override {
    if (destructor_ != nullptr) {
      destructor_(object_);
    }
  }
  envoy_dynamic_module_type_filter_state_object_module_ptr object() const { return object_; }

private:
  const DynamicModuleHttpFilterConfigSharedPtr config_;
  envoy_dynamic_module_type_filter_state_object_module_ptr object_;
  envoy_dynamic_module_type_filter_state_object_destructor destructor_;
};

StreamInfo::FilterState::LifeSpan
toFilterStateLifeSpan(envoy_dynamic_module_type_filter_state_life_span life_span) {
  switch (life_span) {
  case envoy_dynamic_module_type_filter_state_life_span_FilterChain:
    return StreamInfo::FilterState::LifeSpan::FilterChain;
  case envoy_dynamic_module_type_filter_state_life_span_Request:
    return StreamInfo::FilterState::LifeSpan::Request;
  case envoy_dynamic_module_type_filter_state_life_span_Connection:
    return StreamInfo::FilterState::LifeSpan::Connection;
  }
  IS_ENVOY_BUG("unknown filter state life_span");
  return StreamInfo::FilterState::LifeSpan::FilterChain;
}

StreamInfo::StreamSharingMayImpactPooling
toFilterStateStreamSharing(envoy_dynamic_module_type_filter_state_stream_sharing stream_sharing) {
  switch (stream_sharing) {
  case envoy_dynamic_module_type_filter_state_stream_sharing_None:
    return StreamInfo::StreamSharingMayImpactPooling::None;
  case envoy_dynamic_module_type_filter_state_stream_sharing_SharedWithUpstreamConnection:
    return StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection;
  case envoy_dynamic_module_type_filter_state_stream_sharing_SharedWithUpstreamConnectionOnce:
    return StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnectionOnce;
  }
  IS_ENVOY_BUG("unknown filter state stream_sharing");
  return StreamInfo::StreamSharingMayImpactPooling::None;
}

} // namespace

extern "C" {

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_http_filter_config_define_counter(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name,
    envoy_dynamic_module_type_module_buffer* label_names, size_t label_names_length,
    size_t* counter_id_ptr) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);
  // Acquire-load pairs with the release-store in the factory's
  // ``newDynamicModuleHttpFilterConfig``. See filter_config.h for the memory-order contract.
  if (filter_config->stat_creation_frozen_.load(std::memory_order_acquire)) {
    return envoy_dynamic_module_type_metrics_result_Frozen;
  }
  absl::string_view name_view(name.ptr, name.length);
  Stats::StatName main_stat_name = filter_config->metrics().statNamePool().add(name_view);

  // Handle the special case where the labels size is zero.
  if (label_names_length == 0) {
    Stats::Counter& c =
        Stats::Utility::counterFromStatNames(filter_config->metrics().scope(), {main_stat_name});
    *counter_id_ptr = filter_config->metrics().addCounter(MetricRegistry::CounterHandle(c));
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  Stats::StatNameVec label_names_vec;
  for (size_t i = 0; i < label_names_length; i++) {
    absl::string_view label_name_view(label_names[i].ptr, label_names[i].length);
    label_names_vec.push_back(filter_config->metrics().statNamePool().add(label_name_view));
  }
  *counter_id_ptr = filter_config->metrics().addCounterVec(
      MetricRegistry::CounterVecHandle(main_stat_name, std::move(label_names_vec)));
  filter_config->createMetricVecCache();
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_http_filter_increment_counter(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);

  // Handle the special case where the labels size is zero.
  if (label_values_length == 0) {
    auto counter = filter->getFilterConfig().metrics().getCounterById(id);
    if (!counter.has_value()) {
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    counter->add(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  auto counter = filter->getFilterConfig().metrics().getCounterVecById(id);
  if (!counter.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != counter->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  resolveLabeledMetric<Stats::Counter>(*filter, id, *counter, label_values, label_values_length)
      .add(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_http_filter_config_define_gauge(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name,
    envoy_dynamic_module_type_module_buffer* label_names, size_t label_names_length,
    size_t* gauge_id_ptr) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);
  // Acquire-load pairs with the release-store in the factory's
  // ``newDynamicModuleHttpFilterConfig``. See filter_config.h for the memory-order contract.
  if (filter_config->stat_creation_frozen_.load(std::memory_order_acquire)) {
    return envoy_dynamic_module_type_metrics_result_Frozen;
  }
  absl::string_view name_view(name.ptr, name.length);
  Stats::StatName main_stat_name = filter_config->metrics().statNamePool().add(name_view);
  Stats::Gauge::ImportMode import_mode =
      Stats::Gauge::ImportMode::Accumulate; // TODO: make this configurable?

  // Handle the special case where the labels size is zero.
  if (label_names_length == 0) {
    Stats::Gauge& g = Stats::Utility::gaugeFromStatNames(filter_config->metrics().scope(),
                                                         {main_stat_name}, import_mode);
    *gauge_id_ptr = filter_config->metrics().addGauge(MetricRegistry::GaugeHandle(g));
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  Stats::StatNameVec label_names_vec;
  for (size_t i = 0; i < label_names_length; i++) {
    absl::string_view label_name_view(label_names[i].ptr, label_names[i].length);
    label_names_vec.push_back(filter_config->metrics().statNamePool().add(label_name_view));
  }
  *gauge_id_ptr = filter_config->metrics().addGaugeVec(
      MetricRegistry::GaugeVecHandle(main_stat_name, std::move(label_names_vec), import_mode));
  filter_config->createMetricVecCache();
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result envoy_dynamic_module_callback_http_filter_increment_gauge(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  // Handle the special case where the labels size is zero.
  if (label_values_length == 0) {
    auto gauge = filter->getFilterConfig().metrics().getGaugeById(id);
    if (!gauge.has_value()) {
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    gauge->increase(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }
  auto gauge = filter->getFilterConfig().metrics().getGaugeVecById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != gauge->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  resolveLabeledMetric<Stats::Gauge>(*filter, id, *gauge, label_values, label_values_length)
      .add(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result envoy_dynamic_module_callback_http_filter_decrement_gauge(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  // Handle the special case where the labels size is zero.
  if (label_values_length == 0) {
    auto gauge = filter->getFilterConfig().metrics().getGaugeById(id);
    if (!gauge.has_value()) {
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    gauge->decrease(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }
  auto gauge = filter->getFilterConfig().metrics().getGaugeVecById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != gauge->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  resolveLabeledMetric<Stats::Gauge>(*filter, id, *gauge, label_values, label_values_length)
      .sub(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result envoy_dynamic_module_callback_http_filter_set_gauge(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  // Handle the special case where the labels size is zero.
  if (label_values_length == 0) {
    auto gauge = filter->getFilterConfig().metrics().getGaugeById(id);
    if (!gauge.has_value()) {
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    gauge->set(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }
  auto gauge = filter->getFilterConfig().metrics().getGaugeVecById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != gauge->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  resolveLabeledMetric<Stats::Gauge>(*filter, id, *gauge, label_values, label_values_length)
      .set(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_http_filter_config_define_histogram(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name,
    envoy_dynamic_module_type_module_buffer* label_names, size_t label_names_length,
    size_t* histogram_id_ptr) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);
  // Acquire-load pairs with the release-store in the factory's
  // ``newDynamicModuleHttpFilterConfig``. See filter_config.h for the memory-order contract.
  if (filter_config->stat_creation_frozen_.load(std::memory_order_acquire)) {
    return envoy_dynamic_module_type_metrics_result_Frozen;
  }
  absl::string_view name_view(name.ptr, name.length);
  Stats::StatName main_stat_name = filter_config->metrics().statNamePool().add(name_view);
  Stats::Histogram::Unit unit =
      Stats::Histogram::Unit::Unspecified; // TODO: make this configurable?

  // Handle the special case where the labels size is zero.
  if (label_names_length == 0) {
    Stats::Histogram& h = Stats::Utility::histogramFromStatNames(filter_config->metrics().scope(),
                                                                 {main_stat_name}, unit);
    *histogram_id_ptr = filter_config->metrics().addHistogram(MetricRegistry::HistogramHandle(h));
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  Stats::StatNameVec label_names_vec;
  for (size_t i = 0; i < label_names_length; i++) {
    absl::string_view label_name_view(label_names[i].ptr, label_names[i].length);
    label_names_vec.push_back(filter_config->metrics().statNamePool().add(label_name_view));
  }
  *histogram_id_ptr = filter_config->metrics().addHistogramVec(
      MetricRegistry::HistogramVecHandle(main_stat_name, std::move(label_names_vec), unit));
  filter_config->createMetricVecCache();
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_http_filter_record_histogram_value(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  // Handle the special case where the labels size is zero.
  if (label_values_length == 0) {
    auto hist = filter->getFilterConfig().metrics().getHistogramById(id);
    if (!hist.has_value()) {
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    hist->recordValue(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }
  auto hist = filter->getFilterConfig().metrics().getHistogramVecById(id);
  if (!hist.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != hist->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  resolveLabeledMetric<Stats::Histogram>(*filter, id, *hist, label_values, label_values_length)
      .recordValue(value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_http_filter_config_increment_counter(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);

  // Handle the special case where the labels size is zero.
  if (label_values_length == 0) {
    auto counter = filter_config->metrics().getCounterById(id);
    if (!counter.has_value()) {
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    counter->add(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }

  auto counter = filter_config->metrics().getCounterVecById(id);
  if (!counter.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != counter->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  Stats::StatNameDynamicPool dynamic_pool(filter_config->metrics().scope().symbolTable());
  auto tags = buildTagsForModuleMetric(dynamic_pool, counter->labelNames(), label_values,
                                       label_values_length);
  counter->add(filter_config->metrics().scope(), tags, value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_http_filter_config_increment_gauge(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);
  // Handle the special case where the labels size is zero.
  if (label_values_length == 0) {
    auto gauge = filter_config->metrics().getGaugeById(id);
    if (!gauge.has_value()) {
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    gauge->increase(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }
  auto gauge = filter_config->metrics().getGaugeVecById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != gauge->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  Stats::StatNameDynamicPool dynamic_pool(filter_config->metrics().scope().symbolTable());
  auto tags = buildTagsForModuleMetric(dynamic_pool, gauge->labelNames(), label_values,
                                       label_values_length);
  gauge->increase(filter_config->metrics().scope(), tags, value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_http_filter_config_decrement_gauge(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);
  // Handle the special case where the labels size is zero.
  if (label_values_length == 0) {
    auto gauge = filter_config->metrics().getGaugeById(id);
    if (!gauge.has_value()) {
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    gauge->decrease(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }
  auto gauge = filter_config->metrics().getGaugeVecById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != gauge->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  Stats::StatNameDynamicPool dynamic_pool(filter_config->metrics().scope().symbolTable());
  auto tags = buildTagsForModuleMetric(dynamic_pool, gauge->labelNames(), label_values,
                                       label_values_length);
  gauge->decrease(filter_config->metrics().scope(), tags, value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result envoy_dynamic_module_callback_http_filter_config_set_gauge(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);
  // Handle the special case where the labels size is zero.
  if (label_values_length == 0) {
    auto gauge = filter_config->metrics().getGaugeById(id);
    if (!gauge.has_value()) {
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    gauge->set(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }
  auto gauge = filter_config->metrics().getGaugeVecById(id);
  if (!gauge.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != gauge->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  Stats::StatNameDynamicPool dynamic_pool(filter_config->metrics().scope().symbolTable());
  auto tags = buildTagsForModuleMetric(dynamic_pool, gauge->labelNames(), label_values,
                                       label_values_length);
  gauge->set(filter_config->metrics().scope(), tags, value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

envoy_dynamic_module_type_metrics_result
envoy_dynamic_module_callback_http_filter_config_record_histogram_value(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_module_buffer* label_values, size_t label_values_length,
    uint64_t value) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);
  // Handle the special case where the labels size is zero.
  if (label_values_length == 0) {
    auto hist = filter_config->metrics().getHistogramById(id);
    if (!hist.has_value()) {
      return envoy_dynamic_module_type_metrics_result_MetricNotFound;
    }
    hist->recordValue(value);
    return envoy_dynamic_module_type_metrics_result_Success;
  }
  auto hist = filter_config->metrics().getHistogramVecById(id);
  if (!hist.has_value()) {
    return envoy_dynamic_module_type_metrics_result_MetricNotFound;
  }
  if (label_values_length != hist->labelNames().size()) {
    return envoy_dynamic_module_type_metrics_result_InvalidLabels;
  }
  Stats::StatNameDynamicPool dynamic_pool(filter_config->metrics().scope().symbolTable());
  auto tags =
      buildTagsForModuleMetric(dynamic_pool, hist->labelNames(), label_values, label_values_length);
  hist->recordValue(filter_config->metrics().scope(), tags, value);
  return envoy_dynamic_module_type_metrics_result_Success;
}

size_t envoy_dynamic_module_callback_http_filter_config_generic_secret_subscribe(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name,
    envoy_dynamic_module_type_module_buffer sds_config_source) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);
  return filter_config->subscribeGenericSecret(moduleBufferToStringView(name),
                                               moduleBufferToStringView(sds_config_source));
}

bool envoy_dynamic_module_callback_http_filter_get_generic_secret(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, size_t id,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  return secretToModuleBuffer(filter->getFilterConfig().getGenericSecretById(id), result);
}

bool envoy_dynamic_module_callback_http_filter_config_get_generic_secret(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr, size_t id,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);
  return secretToModuleBuffer(filter_config->getGenericSecretById(id), result);
}

bool envoy_dynamic_module_callback_http_filter_config_disable_hooks(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr,
    uint64_t hooks) {
  return static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr)->disableHooks(hooks);
}

bool envoy_dynamic_module_callback_http_filter_config_enable_upstream_watermark(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr) {
  return static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr)
      ->enableUpstreamWatermark();
}

bool envoy_dynamic_module_callback_http_filter_config_set_rejection_message(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer rejection_message) {
  return static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr)
      ->setRejectionMessage(moduleBufferToStringView(rejection_message));
}

envoy_dynamic_module_type_load_shed_point_envoy_ptr
envoy_dynamic_module_callback_http_filter_config_get_load_shed_point(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr,
    envoy_dynamic_module_type_module_buffer name) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);
  if (!filter_config->load_shed_point_provider_.has_value()) {
    return nullptr;
  }
  return filter_config->load_shed_point_provider_->getLoadShedPoint(moduleBufferToStringView(name));
}

bool envoy_dynamic_module_callback_http_get_header(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_http_header_type header_type,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_envoy_buffer* result,
    size_t index, size_t* optional_size) {
  DynamicModuleHttpFilter* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  return getHeaderValueImpl(getHeaderMapByType(filter, header_type), key, result, index,
                            optional_size);
}

bool envoy_dynamic_module_callback_http_get_header_values(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_http_header_type header_type,
    envoy_dynamic_module_type_module_buffer key,
    envoy_dynamic_module_type_envoy_buffer* result_buffer) {
  DynamicModuleHttpFilter* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  return getHeaderValuesImpl(getHeaderMapByType(filter, header_type), key, result_buffer);
}

bool envoy_dynamic_module_callback_http_add_header(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_http_header_type header_type,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer value) {
  DynamicModuleHttpFilter* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  return addHeaderValueImpl(getHeaderMapByType(filter, header_type), key, value);
}

bool envoy_dynamic_module_callback_http_set_header(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_http_header_type header_type,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer value) {
  DynamicModuleHttpFilter* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  return setHeaderValueImpl(getHeaderMapByType(filter, header_type), key, value);
}

size_t envoy_dynamic_module_callback_http_get_headers_size(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_http_header_type header_type) {
  DynamicModuleHttpFilter* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  HeadersMapOptConstRef headers_map = getHeaderMapByType(filter, header_type);
  if (!headers_map.has_value()) {
    return 0;
  }
  return headers_map->size();
}

bool envoy_dynamic_module_callback_http_get_headers(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_http_header_type header_type,
    envoy_dynamic_module_type_envoy_http_header* result_headers) {
  DynamicModuleHttpFilter* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  return getHeadersImpl(getHeaderMapByType(filter, header_type), result_headers);
}

void envoy_dynamic_module_callback_http_send_response(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, uint32_t status_code,
    envoy_dynamic_module_type_module_http_header* headers_vector, size_t headers_vector_size,
    envoy_dynamic_module_type_module_buffer body, envoy_dynamic_module_type_module_buffer details) {
  DynamicModuleHttpFilter* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  if (filter->isDestroyed()) {
    return;
  }

  std::function<void(ResponseHeaderMap & headers)> modify_headers = nullptr;
  if (headers_vector != nullptr && headers_vector_size != 0) {
    modify_headers = [headers_vector, headers_vector_size](ResponseHeaderMap& headers) {
      for (size_t i = 0; i < headers_vector_size; i++) {
        const auto& header = &headers_vector[i];
        const absl::string_view key(static_cast<const char*>(header->key_ptr), header->key_length);
        const absl::string_view value(static_cast<const char*>(header->value_ptr),
                                      header->value_length);
        headers.addCopy(Http::LowerCaseString(key), value);
      }
    };
  }
  absl::string_view body_view{body.ptr, body.length};
  absl::string_view details_view{details.ptr, details.length};
  if (details_view.empty()) {
    details_view = "dynamic_module";
  }

  // For gRPC requests, keep a 200 reply as OK and let Envoy map any other code to a gRPC status.
  const std::optional<Grpc::Status::GrpcStatus> grpc_status =
      status_code == enumToInt(Http::Code::OK)
          ? std::optional<Grpc::Status::GrpcStatus>(Grpc::Status::WellKnownGrpcStatus::Ok)
          : std::nullopt;
  filter->sendLocalReply(static_cast<Http::Code>(status_code), body_view, modify_headers,
                         grpc_status, details_view);
}

void envoy_dynamic_module_callback_http_send_response_headers(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_http_header* headers_vector, size_t headers_vector_size,
    bool end_stream) {
  DynamicModuleHttpFilter* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  if (filter->isDestroyed()) {
    return;
  }

  std::unique_ptr<ResponseHeaderMapImpl> headers = ResponseHeaderMapImpl::create();
  for (size_t i = 0; i < headers_vector_size; i++) {
    const auto& header = &headers_vector[i];
    const absl::string_view key(static_cast<const char*>(header->key_ptr), header->key_length);
    const absl::string_view value(static_cast<const char*>(header->value_ptr),
                                  header->value_length);
    headers->addCopy(Http::LowerCaseString(key), value);
  }

  filter->sendResponseHeaders(std::move(headers), end_stream);
}

void envoy_dynamic_module_callback_http_send_response_data(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer data, bool end_stream) {
  DynamicModuleHttpFilter* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  if (filter->isDestroyed()) {
    return;
  }

  Buffer::OwnedImpl buffer(absl::string_view{data.ptr, data.length});
  filter->sendResponseData(buffer, end_stream);
}

void envoy_dynamic_module_callback_http_send_response_trailers(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_http_header* trailers_vector, size_t trailers_vector_size) {
  DynamicModuleHttpFilter* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  if (filter->isDestroyed()) {
    return;
  }

  std::unique_ptr<ResponseTrailerMapImpl> trailers = ResponseTrailerMapImpl::create();
  for (size_t i = 0; i < trailers_vector_size; i++) {
    const auto& trailer = &trailers_vector[i];
    const absl::string_view key(static_cast<const char*>(trailer->key_ptr), trailer->key_length);
    const absl::string_view value(static_cast<const char*>(trailer->value_ptr),
                                  trailer->value_length);
    trailers->addCopy(Http::LowerCaseString(key), value);
  }

  filter->sendResponseTrailers(std::move(trailers));
}

size_t envoy_dynamic_module_callback_http_get_body_size(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_http_body_type body_type) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto buffer = getBufferByType(filter, body_type);
  if (!buffer) {
    return 0;
  }
  return buffer->length();
}

bool envoy_dynamic_module_callback_http_get_body_chunks(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_http_body_type body_type,
    envoy_dynamic_module_type_envoy_buffer* result_buffer_vector) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto buffer = getBufferByType(filter, body_type);
  if (!buffer) {
    return false;
  }
  bodyBufferToModule(*buffer, result_buffer_vector);
  return true;
}

size_t envoy_dynamic_module_callback_http_get_body_chunks_size(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_http_body_type body_type) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto buffer = getBufferByType(filter, body_type);
  if (!buffer) {
    return 0;
  }
  return buffer->getRawSlices(std::nullopt).size();
}

bool envoy_dynamic_module_callback_http_append_body(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_http_body_type body_type,
    envoy_dynamic_module_type_module_buffer data) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  absl::string_view data_view{data.ptr, data.length};

  switch (body_type) {
  case envoy_dynamic_module_type_http_body_type_ReceivedRequestBody: {
    if (auto buffer = filter->current_request_body_; buffer != nullptr) {
      buffer->add(data_view);
      return true;
    }
    return false;
  }
  case envoy_dynamic_module_type_http_body_type_BufferedRequestBody: {
    if (filter->decoder_callbacks_ == nullptr) {
      return false;
    }
    // Adding data outside a data callback, or past the buffer limit, makes the filter manager send
    // a local reply.
    if (filter->streamControlBlocked("append_body")) {
      return false;
    }
    // Adding even an empty buffer creates the buffered body, and the filter manager then gives a
    // header-only request a body, so there is nothing to do for empty data.
    if (data_view.empty() && skipEmptyBufferedAppend()) {
      return true;
    }
    if (auto buffer = filter->decoder_callbacks_->decodingBuffer(); buffer != nullptr) {
      filter->decoder_callbacks_->modifyDecodingBuffer(
          [data_view](Buffer::Instance& buffer) { buffer.add(data_view); });
    } else {
      Buffer::OwnedImpl owned_buffer;
      owned_buffer.add(data_view);
      filter->decoder_callbacks_->addDecodedData(owned_buffer, true);
    }
    return true;
  }
  case envoy_dynamic_module_type_http_body_type_ReceivedResponseBody: {
    if (auto buffer = filter->current_response_body_; buffer != nullptr) {
      buffer->add(data_view);
      return true;
    }
    return false;
  }
  case envoy_dynamic_module_type_http_body_type_BufferedResponseBody: {
    if (filter->encoder_callbacks_ == nullptr) {
      return false;
    }
    // Adding data outside a data callback, or past the buffer limit, makes the filter manager send
    // a local reply.
    if (filter->streamControlBlocked("append_body")) {
      return false;
    }
    // As for the request body, an empty buffer would give a header-only response a body.
    if (data_view.empty() && skipEmptyBufferedAppend()) {
      return true;
    }
    if (auto buffer = filter->encoder_callbacks_->encodingBuffer(); buffer != nullptr) {
      filter->encoder_callbacks_->modifyEncodingBuffer(
          [data_view](Buffer::Instance& buffer) { buffer.add(data_view); });
    } else {
      Buffer::OwnedImpl owned_buffer;
      owned_buffer.add(data_view);
      filter->encoder_callbacks_->addEncodedData(owned_buffer, true);
    }
    return true;
  }
  }
  return false;
}

bool envoy_dynamic_module_callback_http_drain_body(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_http_body_type body_type, size_t number_of_bytes) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);

  switch (body_type) {
  case envoy_dynamic_module_type_http_body_type_ReceivedRequestBody: {
    if (auto buffer = filter->current_request_body_; buffer != nullptr) {
      const auto size = std::min<uint64_t>(buffer->length(), number_of_bytes);
      buffer->drain(size);
      return true;
    }
    return false;
  }
  case envoy_dynamic_module_type_http_body_type_BufferedRequestBody: {
    if (filter->decoder_callbacks_ == nullptr) {
      return false;
    }
    if (auto buffer = filter->decoder_callbacks_->decodingBuffer(); buffer != nullptr) {
      filter->decoder_callbacks_->modifyDecodingBuffer([number_of_bytes](Buffer::Instance& buffer) {
        auto size = std::min<uint64_t>(buffer.length(), number_of_bytes);
        buffer.drain(size);
      });
      return true;
    }
    return false;
  }
  case envoy_dynamic_module_type_http_body_type_ReceivedResponseBody: {
    if (auto buffer = filter->current_response_body_; buffer != nullptr) {
      const auto size = std::min<uint64_t>(buffer->length(), number_of_bytes);
      buffer->drain(size);
      return true;
    }
    return false;
  }
  case envoy_dynamic_module_type_http_body_type_BufferedResponseBody: {
    if (filter->encoder_callbacks_ == nullptr) {
      return false;
    }
    if (auto buffer = filter->encoder_callbacks_->encodingBuffer(); buffer != nullptr) {
      filter->encoder_callbacks_->modifyEncodingBuffer([number_of_bytes](Buffer::Instance& buffer) {
        auto size = std::min<uint64_t>(buffer.length(), number_of_bytes);
        buffer.drain(size);
      });
      return true;
    }
    return false;
  }
  }
  return false;
}

bool envoy_dynamic_module_callback_http_received_buffered_request_body(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  if (filter->current_request_body_ == nullptr || filter->decoder_callbacks_ == nullptr) {
    return false;
  }
  return filter->current_request_body_ == filter->decoder_callbacks_->decodingBuffer();
}

bool envoy_dynamic_module_callback_http_received_buffered_response_body(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  if (filter->current_response_body_ == nullptr || filter->encoder_callbacks_ == nullptr) {
    return false;
  }
  return filter->current_response_body_ == filter->encoder_callbacks_->encodingBuffer();
}

bool envoy_dynamic_module_callback_http_inject_request_data(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer data, bool end_stream) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  return filter->injectRequestData(absl::string_view{data.ptr, data.length}, end_stream);
}

bool envoy_dynamic_module_callback_http_inject_response_data(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer data, bool end_stream) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  return filter->injectResponseData(absl::string_view{data.ptr, data.length}, end_stream);
}

void envoy_dynamic_module_callback_http_set_dynamic_metadata_number(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer ns, envoy_dynamic_module_type_module_buffer key,
    double value) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto stream_info = filter->streamInfo();
  if (!stream_info) {
    // If stream info is not available, we cannot guarantee that the namespace is created.
    // TODO(wbpcode): this should never happen and we should simplify this.
    return;
  }
  ContextAccessor::setDynamicMetadataNumber(*stream_info, absl::string_view(ns.ptr, ns.length),
                                            absl::string_view(key.ptr, key.length), value);
}

bool envoy_dynamic_module_callback_http_get_metadata_number(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_metadata_source metadata_source,
    envoy_dynamic_module_type_module_buffer ns, envoy_dynamic_module_type_module_buffer key,
    double* result) {
  const auto key_metadata = getMetadataValue(filter_envoy_ptr, metadata_source, ns, key);
  if (!key_metadata) {
    return false;
  }
  if (!key_metadata->has_number_value()) {
    ENVOY_LOG_TO_LOGGER(
        Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), error,
        fmt::format("key {} is not a number", absl::string_view(key.ptr, key.length)));
    return false;
  }
  *result = key_metadata->number_value();
  return true;
}

void envoy_dynamic_module_callback_http_set_dynamic_metadata_string(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer ns, envoy_dynamic_module_type_module_buffer key,
    envoy_dynamic_module_type_module_buffer value) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto stream_info = filter->streamInfo();
  if (!stream_info) {
    // If stream info is not available, we cannot guarantee that the namespace is created.
    // TODO(wbpcode): this should never happen and we should simplify this.
    return;
  }
  ContextAccessor::setDynamicMetadataString(*stream_info, absl::string_view(ns.ptr, ns.length),
                                            absl::string_view(key.ptr, key.length),
                                            absl::string_view(value.ptr, value.length));
}

void envoy_dynamic_module_callback_http_set_dynamic_metadata_string_batch(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer ns,
    const envoy_dynamic_module_type_module_key_value_pair* entries, size_t entries_size) {
  if (entries_size == 0) {
    // An empty batch is a no-op and must not create the namespace.
    return;
  }
  auto metadata_namespace = getDynamicMetadataNamespace(filter_envoy_ptr, ns);
  if (!metadata_namespace) {
    // If stream info is not available, we cannot guarantee that the namespace is created.
    // TODO(wbpcode): this should never happen and we should simplify this.
    return;
  }
  auto* fields = metadata_namespace->mutable_fields();
  for (size_t i = 0; i < entries_size; i++) {
    const auto& entry = entries[i];
    absl::string_view key_view(entry.key_ptr, entry.key_length);
    absl::string_view value_view(entry.value_ptr, entry.value_length);
    (*fields)[key_view].set_string_value(value_view);
  }
}

void envoy_dynamic_module_callback_http_set_dynamic_metadata_struct(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer ns,
    envoy_dynamic_module_type_module_buffer serialized_struct) {
  Protobuf::Struct metadata_value;
  if (!metadata_value.ParseFromArray(serialized_struct.ptr,
                                     static_cast<int>(serialized_struct.length))) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), error,
                        "envoy_dynamic_module_callback_http_set_dynamic_metadata_struct: failed to "
                        "parse serialized google.protobuf.Struct");
    return;
  }
  auto metadata_namespace = getDynamicMetadataNamespace(filter_envoy_ptr, ns);
  if (!metadata_namespace) {
    // If stream info is not available, we cannot guarantee that the namespace is created.
    return;
  }
  metadata_namespace->MergeFrom(metadata_value);
}

void envoy_dynamic_module_callback_http_set_dynamic_typed_metadata(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer ns,
    envoy_dynamic_module_type_module_buffer serialized_any) {
  Protobuf::Any typed_value;
  if (!typed_value.ParseFromArray(serialized_any.ptr, static_cast<int>(serialized_any.length))) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), error,
                        "envoy_dynamic_module_callback_http_set_dynamic_typed_metadata: failed to "
                        "parse serialized google.protobuf.Any");
    return;
  }
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto stream_info = filter->streamInfo();
  if (!stream_info) {
    // If stream info is not available, we cannot set the typed metadata.
    return;
  }
  auto& typed_metadata = *stream_info->dynamicMetadata().mutable_typed_filter_metadata();
  typed_metadata[std::string(ns.ptr, ns.length)].MergeFrom(typed_value);
}

bool envoy_dynamic_module_callback_http_get_typed_metadata(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_metadata_source metadata_source,
    envoy_dynamic_module_type_module_buffer ns, envoy_dynamic_module_type_envoy_buffer* type_url,
    envoy_dynamic_module_type_envoy_buffer* value) {
  const auto* metadata = getMetadata(filter_envoy_ptr, metadata_source);
  if (metadata == nullptr) {
    return false;
  }
  const auto it = metadata->typed_filter_metadata().find(absl::string_view(ns.ptr, ns.length));
  if (it == metadata->typed_filter_metadata().end()) {
    return false;
  }
  *type_url = {it->second.type_url().data(), it->second.type_url().size()};
  *value = {it->second.value().data(), it->second.value().size()};
  return true;
}

bool envoy_dynamic_module_callback_http_get_metadata_string(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_metadata_source metadata_source,
    envoy_dynamic_module_type_module_buffer ns, envoy_dynamic_module_type_module_buffer key,
    envoy_dynamic_module_type_envoy_buffer* result) {
  const auto key_metadata = getMetadataValue(filter_envoy_ptr, metadata_source, ns, key);
  if (!key_metadata) {
    return false;
  }
  if (!key_metadata->has_string_value()) {
    ENVOY_LOG_TO_LOGGER(
        Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), error,
        fmt::format("key {} is not a string", absl::string_view(key.ptr, key.length)));
    return false;
  }
  const std::string& value = key_metadata->string_value();
  *result = {value.data(), value.size()};
  return true;
}

void envoy_dynamic_module_callback_http_set_dynamic_metadata_bool(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer ns, envoy_dynamic_module_type_module_buffer key,
    bool value) {
  auto* metadata_value = getMutableDynamicMetadataValue(filter_envoy_ptr, ns, key);
  if (!metadata_value) {
    // If stream info is not available, we cannot guarantee that the namespace is created.
    // TODO(wbpcode): this should never happen and we should simplify this.
    return;
  }
  metadata_value->set_bool_value(value);
}

bool envoy_dynamic_module_callback_http_get_metadata_bool(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_metadata_source metadata_source,
    envoy_dynamic_module_type_module_buffer ns, envoy_dynamic_module_type_module_buffer key,
    bool* result) {
  const auto key_metadata = getMetadataValue(filter_envoy_ptr, metadata_source, ns, key);
  if (!key_metadata) {
    return false;
  }
  if (!key_metadata->has_bool_value()) {
    ENVOY_LOG_TO_LOGGER(
        Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), error,
        fmt::format("key {} is not a bool", absl::string_view(key.ptr, key.length)));
    return false;
  }
  *result = key_metadata->bool_value();
  return true;
}

size_t envoy_dynamic_module_callback_http_get_metadata_keys_count(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_metadata_source metadata_source,
    envoy_dynamic_module_type_module_buffer ns) {
  const auto metadata_namespace = getMetadataNamespace(filter_envoy_ptr, metadata_source, ns);
  if (!metadata_namespace) {
    return 0;
  }
  return metadata_namespace->fields().size();
}

bool envoy_dynamic_module_callback_http_get_metadata_keys(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_metadata_source metadata_source,
    envoy_dynamic_module_type_module_buffer ns,
    envoy_dynamic_module_type_envoy_buffer* result_buffer_vector) {
  const auto metadata_namespace = getMetadataNamespace(filter_envoy_ptr, metadata_source, ns);
  if (!metadata_namespace) {
    return false;
  }
  size_t i = 0;
  for (const auto& field : metadata_namespace->fields()) {
    result_buffer_vector[i] = {field.first.data(), field.first.size()};
    i++;
  }
  return true;
}

size_t envoy_dynamic_module_callback_http_get_metadata_namespaces_count(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_metadata_source metadata_source) {
  const auto metadata = getMetadata(filter_envoy_ptr, metadata_source);
  if (!metadata) {
    return 0;
  }
  return metadata->filter_metadata().size();
}

bool envoy_dynamic_module_callback_http_get_metadata_namespaces(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_metadata_source metadata_source,
    envoy_dynamic_module_type_envoy_buffer* result_buffer_vector) {
  const auto metadata = getMetadata(filter_envoy_ptr, metadata_source);
  if (!metadata) {
    return false;
  }
  size_t i = 0;
  for (const auto& ns : metadata->filter_metadata()) {
    result_buffer_vector[i] = {ns.first.data(), ns.first.size()};
    i++;
  }
  return true;
}

bool envoy_dynamic_module_callback_http_add_dynamic_metadata_list_number(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer ns, envoy_dynamic_module_type_module_buffer key,
    double value) {
  auto* list_value = getMutableDynamicMetadataListValue(filter_envoy_ptr, ns, key);
  if (!list_value) {
    return false;
  }
  list_value->add_values()->set_number_value(value);
  return true;
}

bool envoy_dynamic_module_callback_http_add_dynamic_metadata_list_string(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer ns, envoy_dynamic_module_type_module_buffer key,
    envoy_dynamic_module_type_module_buffer value) {
  auto* list_value = getMutableDynamicMetadataListValue(filter_envoy_ptr, ns, key);
  if (!list_value) {
    return false;
  }
  list_value->add_values()->set_string_value(absl::string_view{value.ptr, value.length});
  return true;
}

bool envoy_dynamic_module_callback_http_add_dynamic_metadata_list_bool(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer ns, envoy_dynamic_module_type_module_buffer key,
    bool value) {
  auto* list_value = getMutableDynamicMetadataListValue(filter_envoy_ptr, ns, key);
  if (!list_value) {
    return false;
  }
  list_value->add_values()->set_bool_value(value);
  return true;
}

bool envoy_dynamic_module_callback_http_get_metadata_list_size(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_metadata_source metadata_source,
    envoy_dynamic_module_type_module_buffer ns, envoy_dynamic_module_type_module_buffer key,
    size_t* result) {
  const auto* list_value = getMetadataListValue(filter_envoy_ptr, metadata_source, ns, key);
  if (!list_value) {
    return false;
  }
  *result = list_value->values_size();
  return true;
}

bool envoy_dynamic_module_callback_http_get_metadata_list_number(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_metadata_source metadata_source,
    envoy_dynamic_module_type_module_buffer ns, envoy_dynamic_module_type_module_buffer key,
    size_t index, double* result) {
  const auto* list_value = getMetadataListValue(filter_envoy_ptr, metadata_source, ns, key);
  if (!list_value) {
    return false;
  }
  if (index >= static_cast<size_t>(list_value->values_size())) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), info,
                        fmt::format("index {} out of range for list key {}", index,
                                    absl::string_view(key.ptr, key.length)));
    return false;
  }
  const auto& item = list_value->values(index);
  if (!item.has_number_value()) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), info,
                        fmt::format("element at index {} in key {} is not a number", index,
                                    absl::string_view(key.ptr, key.length)));
    return false;
  }
  *result = item.number_value();
  return true;
}

bool envoy_dynamic_module_callback_http_get_metadata_list_string(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_metadata_source metadata_source,
    envoy_dynamic_module_type_module_buffer ns, envoy_dynamic_module_type_module_buffer key,
    size_t index, envoy_dynamic_module_type_envoy_buffer* result) {
  const auto* list_value = getMetadataListValue(filter_envoy_ptr, metadata_source, ns, key);
  if (!list_value) {
    return false;
  }
  if (index >= static_cast<size_t>(list_value->values_size())) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), info,
                        fmt::format("index {} out of range for list key {}", index,
                                    absl::string_view(key.ptr, key.length)));
    return false;
  }
  const auto& item = list_value->values(index);
  if (!item.has_string_value()) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), info,
                        fmt::format("element at index {} in key {} is not a string", index,
                                    absl::string_view(key.ptr, key.length)));
    return false;
  }
  const std::string& str = item.string_value();
  *result = {str.data(), str.size()};
  return true;
}

bool envoy_dynamic_module_callback_http_get_metadata_list_bool(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_metadata_source metadata_source,
    envoy_dynamic_module_type_module_buffer ns, envoy_dynamic_module_type_module_buffer key,
    size_t index, bool* result) {
  const auto* list_value = getMetadataListValue(filter_envoy_ptr, metadata_source, ns, key);
  if (!list_value) {
    return false;
  }
  if (index >= static_cast<size_t>(list_value->values_size())) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), info,
                        fmt::format("index {} out of range for list key {}", index,
                                    absl::string_view(key.ptr, key.length)));
    return false;
  }
  const auto& item = list_value->values(index);
  if (!item.has_bool_value()) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), info,
                        fmt::format("element at index {} in key {} is not a bool", index,
                                    absl::string_view(key.ptr, key.length)));
    return false;
  }
  *result = item.bool_value();
  return true;
}

bool envoy_dynamic_module_callback_http_get_metadata_nested_string(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_metadata_source metadata_source,
    envoy_dynamic_module_type_module_buffer ns,
    const envoy_dynamic_module_type_module_metadata_path_component* path, size_t path_length,
    envoy_dynamic_module_type_envoy_buffer* result) {
  const auto* value =
      getMetadataValueByPath(filter_envoy_ptr, metadata_source, ns, path, path_length);
  if (value == nullptr || !value->has_string_value()) {
    return false;
  }
  const auto& str = value->string_value();
  *result = {str.data(), str.size()};
  return true;
}

bool envoy_dynamic_module_callback_http_get_metadata_nested_number(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_metadata_source metadata_source,
    envoy_dynamic_module_type_module_buffer ns,
    const envoy_dynamic_module_type_module_metadata_path_component* path, size_t path_length,
    double* result) {
  const auto* value =
      getMetadataValueByPath(filter_envoy_ptr, metadata_source, ns, path, path_length);
  if (value == nullptr || !value->has_number_value()) {
    return false;
  }
  *result = value->number_value();
  return true;
}

bool envoy_dynamic_module_callback_http_get_metadata_nested_bool(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_metadata_source metadata_source,
    envoy_dynamic_module_type_module_buffer ns,
    const envoy_dynamic_module_type_module_metadata_path_component* path, size_t path_length,
    bool* result) {
  const auto* value =
      getMetadataValueByPath(filter_envoy_ptr, metadata_source, ns, path, path_length);
  if (value == nullptr || !value->has_bool_value()) {
    return false;
  }
  *result = value->bool_value();
  return true;
}

bool envoy_dynamic_module_callback_http_get_metadata_nested_list_size(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_metadata_source metadata_source,
    envoy_dynamic_module_type_module_buffer ns,
    const envoy_dynamic_module_type_module_metadata_path_component* path, size_t path_length,
    size_t* result) {
  const auto* value =
      getMetadataValueByPath(filter_envoy_ptr, metadata_source, ns, path, path_length);
  if (value == nullptr || !value->has_list_value()) {
    return false;
  }
  *result = value->list_value().values_size();
  return true;
}

bool envoy_dynamic_module_callback_http_set_filter_state_bytes(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer value) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto stream_info = filter->streamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return false;
  }
  return ContextAccessor::setFilterStateBytes(*stream_info, absl::string_view(key.ptr, key.length),
                                              absl::string_view(value.ptr, value.length));
}

bool envoy_dynamic_module_callback_http_set_filter_state_value(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer value,
    envoy_dynamic_module_type_filter_state_life_span life_span,
    envoy_dynamic_module_type_filter_state_stream_sharing stream_sharing) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto* stream_info = filter->streamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return false;
  }
  return ContextAccessor::setFilterStateBytes(*stream_info, absl::string_view(key.ptr, key.length),
                                              absl::string_view(value.ptr, value.length),
                                              toFilterStateLifeSpan(life_span),
                                              toFilterStateStreamSharing(stream_sharing));
}

bool envoy_dynamic_module_callback_http_get_filter_state_bytes(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_envoy_buffer* result) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto stream_info = filter->streamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return false;
  }
  absl::string_view key_view(key.ptr, key.length);
  auto filter_state = stream_info->filterState()->getDataReadOnly<Router::StringAccessor>(key_view);
  if (!filter_state) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        fmt::format("key not found in filter state", key_view));
    return false;
  }
  absl::string_view str = filter_state->asString();
  *result = {str.data(), str.size()};
  return true;
}

bool envoy_dynamic_module_callback_http_set_filter_state_typed(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer value) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto* stream_info = filter->streamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return false;
  }

  return ContextAccessor::setFilterStateTyped(*stream_info, absl::string_view(key.ptr, key.length),
                                              absl::string_view(value.ptr, value.length));
}

bool envoy_dynamic_module_callback_http_get_filter_state_typed(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_envoy_buffer* result) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto* stream_info = filter->streamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return false;
  }

  absl::string_view key_view(key.ptr, key.length);
  const auto* object = stream_info->filterState()->getDataReadOnlyGeneric(key_view);
  if (object == nullptr) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "key '{}' not found in filter state", key_view);
    return false;
  }

  auto serialized = object->serializeAsString();
  if (!serialized.has_value()) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "filter state object for key '{}' does not support serialization",
                        key_view);
    return false;
  }

  // Append to the scratch so consecutive getter calls in the same hook stay valid until the hook
  // returns.
  filter->filter_state_scratch_.push_back(std::move(serialized.value()));
  const std::string& stored = filter->filter_state_scratch_.back();
  result->ptr = const_cast<char*>(stored.data());
  result->length = stored.size();
  return true;
}

bool envoy_dynamic_module_callback_http_get_filter_state_field_string(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer field,
    envoy_dynamic_module_type_envoy_buffer* result) {
  *result = {nullptr, 0};
  const auto* stream_info = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr)->streamInfo();
  if (stream_info == nullptr) {
    return false;
  }
  const auto value = ContextAccessor::getFilterStateField(
      *stream_info, envoy_dynamic_module_type_filter_state_source_Stream, key, field);
  const auto* string_value = absl::get_if<absl::string_view>(&value);
  if (string_value == nullptr) {
    return false;
  }
  *result = {string_value->data(), string_value->size()};
  return true;
}

bool envoy_dynamic_module_callback_http_get_filter_state_field_int(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key, envoy_dynamic_module_type_module_buffer field,
    int64_t* result) {
  const auto* stream_info = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr)->streamInfo();
  if (stream_info == nullptr) {
    return false;
  }
  const auto value = ContextAccessor::getFilterStateField(
      *stream_info, envoy_dynamic_module_type_filter_state_source_Stream, key, field);
  const auto* int_value = absl::get_if<int64_t>(&value);
  if (int_value == nullptr) {
    return false;
  }
  *result = *int_value;
  return true;
}

bool envoy_dynamic_module_callback_http_has_filter_state(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto* stream_info = filter->streamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return false;
  }
  return stream_info->filterState()->hasDataWithName(absl::string_view(key.ptr, key.length));
}

bool envoy_dynamic_module_callback_http_set_filter_state_object(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key,
    envoy_dynamic_module_type_filter_state_object_module_ptr module_object,
    envoy_dynamic_module_type_filter_state_object_destructor destructor,
    envoy_dynamic_module_type_filter_state_life_span life_span) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto* stream_info = filter->streamInfo();
  // Ownership transferred to Envoy; on every failure path free the object rather than leak it.
  auto free_object = [&]() {
    if (destructor != nullptr) {
      destructor(module_object);
    }
  };
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    free_object();
    return false;
  }
  const auto& filter_state = stream_info->filterState();
  if (!filter_state) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "filter state is not available");
    free_object();
    return false;
  }
  absl::string_view key_view(key.ptr, key.length);
  const auto filter_state_life_span = toFilterStateLifeSpan(life_span);
  if (!ContextAccessor::canSetFilterState(filter_state, key_view, filter_state_life_span)) {
    free_object();
    return false;
  }
  filter_state->setData(key_view,
                        std::make_shared<DynamicModuleFilterStateObject>(
                            filter->getFilterConfigSharedPtr(), module_object, destructor),
                        filter_state_life_span);
  return true;
}

envoy_dynamic_module_type_filter_state_object_module_ptr
envoy_dynamic_module_callback_http_get_filter_state_object(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer key) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto* stream_info = filter->streamInfo();
  if (!stream_info) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "stream info is not available");
    return nullptr;
  }
  const auto& filter_state = stream_info->filterState();
  if (!filter_state) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "filter state is not available");
    return nullptr;
  }
  absl::string_view key_view(key.ptr, key.length);
  auto* object = filter_state->getDataMutable<DynamicModuleFilterStateObject>(key_view);
  if (object == nullptr) {
    return nullptr;
  }
  return object->object();
}

void envoy_dynamic_module_callback_http_clear_route_cache(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  if (filter->decoder_callbacks_ == nullptr) {
    return;
  }
  auto downstream_callbacks = filter->decoder_callbacks_->downstreamCallbacks();
  if (!downstream_callbacks.has_value()) {
    return;
  }
  downstream_callbacks->clearRouteCache();
}

envoy_dynamic_module_type_http_filter_per_route_config_module_ptr
envoy_dynamic_module_callback_get_most_specific_route_config(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  if (filter->decoder_callbacks_ == nullptr) {
    return nullptr;
  }
  const auto* config =
      Http::Utility::resolveMostSpecificPerFilterConfig<DynamicModuleHttpPerRouteFilterConfig>(
          filter->decoder_callbacks_);
  if (!config) {
    return nullptr;
  }
  return config->config_;
}

bool envoy_dynamic_module_callback_http_filter_get_attribute_string(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_attribute_id attribute_id,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  bool ok = false;
  switch (attribute_id) {
  case envoy_dynamic_module_type_attribute_id_RequestProtocol: {
    const auto stream_info = filter->streamInfo();
    if (stream_info) {
      const auto protocol = stream_info->protocol();
      if (protocol.has_value()) {
        const auto& protocol_string_ref = Http::Utility::getProtocolString(protocol.value());
        *result = {protocol_string_ref.data(), protocol_string_ref.size()};
        ok = true;
      }
    }
    break;
  }
  case envoy_dynamic_module_type_attribute_id_UpstreamAddress: {
    const auto upstream_info = filter->upstreamInfo();
    if (upstream_info) {
      auto upstream_host = upstream_info->upstreamHost();
      if (upstream_host != nullptr && upstream_host->address() != nullptr) {
        auto addr = upstream_host->address()->asStringView();
        *result = {addr.data(), addr.size()};
        ok = true;
      }
    }
    break;
  }
  case envoy_dynamic_module_type_attribute_id_SourceAddress: {
    const auto stream_info = filter->streamInfo();
    if (stream_info) {
      const auto& address = stream_info->downstreamAddressProvider().remoteAddress();
      if (address != nullptr) {
        const auto address_string = address->asStringView();
        *result = {address_string.data(), address_string.size()};
        ok = true;
      }
    }
    break;
  }
  case envoy_dynamic_module_type_attribute_id_DestinationAddress: {
    const auto stream_info = filter->streamInfo();
    if (stream_info) {
      const auto& address = stream_info->downstreamAddressProvider().localAddress();
      if (address != nullptr) {
        const auto address_string = address->asStringView();
        *result = {address_string.data(), address_string.size()};
        ok = true;
      }
    }
    break;
  }
  case envoy_dynamic_module_type_attribute_id_ConnectionRequestedServerName: {
    const auto stream_info = filter->streamInfo();
    if (stream_info) {
      // Downstream TLS SNI; empty when no SNI was offered, read as not-found.
      const absl::string_view sni = stream_info->downstreamAddressProvider().requestedServerName();
      if (!sni.empty()) {
        *result = {sni.data(), sni.size()};
        ok = true;
      }
    }
    break;
  }
  case envoy_dynamic_module_type_attribute_id_RequestId: {
    const auto stream_info = filter->streamInfo();
    if (stream_info) {
      auto stream_id_provider = stream_info->getStreamIdProvider();
      if (stream_id_provider.has_value()) {
        const std::optional<absl::string_view> request_id = stream_id_provider->toStringView();
        if (request_id.has_value()) {
          *result = {request_id->data(), request_id->size()};
          ok = true;
        }
      }
    }
    break;
  }
  case envoy_dynamic_module_type_attribute_id_RequestPath: {
    RequestHeaderMapOptRef headers = filter->requestHeaders();
    ok = headers.has_value() && headerEntryAsAttribute(headers->Path(), result);
    break;
  }
  case envoy_dynamic_module_type_attribute_id_RequestHost: {
    RequestHeaderMapOptRef headers = filter->requestHeaders();
    ok = headers.has_value() && headerEntryAsAttribute(headers->Host(), result);
    break;
  }
  case envoy_dynamic_module_type_attribute_id_RequestMethod: {
    RequestHeaderMapOptRef headers = filter->requestHeaders();
    ok = headers.has_value() && headerEntryAsAttribute(headers->Method(), result);
    break;
  }
  case envoy_dynamic_module_type_attribute_id_RequestScheme: {
    RequestHeaderMapOptRef headers = filter->requestHeaders();
    ok = headers.has_value() && headerEntryAsAttribute(headers->Scheme(), result);
    break;
  }
  case envoy_dynamic_module_type_attribute_id_RequestReferer: {
    ok = headerAsAttribute(filter->requestHeaders(), Envoy::Http::CustomHeaders::get().Referer,
                           result);
    break;
  }
  case envoy_dynamic_module_type_attribute_id_RequestUserAgent: {
    RequestHeaderMapOptRef headers = filter->requestHeaders();
    ok = headers.has_value() && headerEntryAsAttribute(headers->UserAgent(), result);
    break;
  }
  case envoy_dynamic_module_type_attribute_id_RequestUrlPath: {
    RequestHeaderMapOptRef headers = filter->requestHeaders();
    if (headers.has_value()) {
      const absl::string_view path = headers->getPathValue();
      size_t query_offset = path.find('?');
      if (query_offset == absl::string_view::npos) {
        *result = {path.data(), path.length()};
      } else {
        const auto url_path = path.substr(0, query_offset);
        *result = {url_path.data(), url_path.length()};
      }
      ok = true;
    }
    break;
  }
  case envoy_dynamic_module_type_attribute_id_RequestQuery: {
    RequestHeaderMapOptRef headers = filter->requestHeaders();
    if (headers.has_value()) {
      const absl::string_view path = headers->getPathValue();
      size_t query_offset = path.find('?');
      if (query_offset != absl::string_view::npos) {
        auto query = path.substr(query_offset + 1);
        const auto fragment_offset = query.find('#');
        query = query.substr(0, fragment_offset);
        *result = {query.data(), query.length()};
        ok = true;
      }
    }
    break;
  }
  case envoy_dynamic_module_type_attribute_id_ConnectionTlsVersion:
    return getSslInfo(
        filter->connection(),
        [](const Ssl::ConnectionInfoConstSharedPtr ssl) -> OptRef<const std::string> {
          return ssl->tlsVersion();
        },
        result);
  case envoy_dynamic_module_type_attribute_id_ConnectionSubjectLocalCertificate:
    return getSslInfo(
        filter->connection(),
        [](const Ssl::ConnectionInfoConstSharedPtr ssl) -> OptRef<const std::string> {
          return ssl->subjectLocalCertificate();
        },
        result);
  case envoy_dynamic_module_type_attribute_id_ConnectionSubjectPeerCertificate:
    return getSslInfo(
        filter->connection(),
        [](const Ssl::ConnectionInfoConstSharedPtr ssl) -> OptRef<const std::string> {
          return ssl->subjectPeerCertificate();
        },
        result);
  case envoy_dynamic_module_type_attribute_id_ConnectionSha256PeerCertificateDigest:
    return getSslInfo(
        filter->connection(),
        [](const Ssl::ConnectionInfoConstSharedPtr ssl) -> OptRef<const std::string> {
          return ssl->sha256PeerCertificateDigest();
        },
        result);
  case envoy_dynamic_module_type_attribute_id_ConnectionDnsSanLocalCertificate:
    return getSslInfo(
        filter->connection(),
        [](const Ssl::ConnectionInfoConstSharedPtr ssl) -> OptRef<const std::string> {
          if (ssl->dnsSansLocalCertificate().empty()) {
            return std::nullopt;
          }
          return ssl->dnsSansLocalCertificate().front();
        },
        result);
  case envoy_dynamic_module_type_attribute_id_ConnectionDnsSanPeerCertificate:
    return getSslInfo(
        filter->connection(),
        [](const Ssl::ConnectionInfoConstSharedPtr ssl) -> OptRef<const std::string> {
          if (ssl->dnsSansPeerCertificate().empty()) {
            return std::nullopt;
          }
          return ssl->dnsSansPeerCertificate().front();
        },
        result);
  case envoy_dynamic_module_type_attribute_id_ConnectionUriSanLocalCertificate:
    return getSslInfo(
        filter->connection(),
        [](const Ssl::ConnectionInfoConstSharedPtr ssl) -> OptRef<const std::string> {
          if (ssl->uriSanLocalCertificate().empty()) {
            return std::nullopt;
          }
          return ssl->uriSanLocalCertificate().front();
        },
        result);
  case envoy_dynamic_module_type_attribute_id_ConnectionUriSanPeerCertificate:
    return getSslInfo(
        filter->connection(),
        [](const Ssl::ConnectionInfoConstSharedPtr ssl) -> OptRef<const std::string> {
          if (ssl->uriSanPeerCertificate().empty()) {
            return std::nullopt;
          }
          return ssl->uriSanPeerCertificate().front();
        },
        result);
  default: {
    // Fall back to the shared context accessor for stream-info-based attributes that are not
    // served from the live request state above.
    if (const auto stream_info = filter->streamInfo(); stream_info != nullptr) {
      ok = ContextAccessor::getAttributeString(*stream_info, attribute_id, result);
    }
    break;
  }
  }
  return ok;
}

bool envoy_dynamic_module_callback_http_filter_get_attribute_int(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_attribute_id attribute_id, uint64_t* result) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  bool ok = false;
  switch (attribute_id) {
  case envoy_dynamic_module_type_attribute_id_ResponseCode: {
    const auto stream_info = filter->streamInfo();
    if (stream_info) {
      const auto code = stream_info->responseCode();
      if (code.has_value()) {
        *result = code.value();
        ok = true;
      }
    }
    break;
  }
  case envoy_dynamic_module_type_attribute_id_UpstreamPort: {
    const auto upstream_info = filter->upstreamInfo();
    if (upstream_info) {
      auto upstream_host = upstream_info->upstreamHost();
      if (upstream_host != nullptr && upstream_host->address() != nullptr) {
        auto ip = upstream_host->address()->ip();
        if (ip) {
          *result = ip->port();
          ok = true;
        }
      }
    }
    break;
  }
  case envoy_dynamic_module_type_attribute_id_SourcePort: {
    const auto stream_info = filter->streamInfo();
    if (stream_info) {
      const auto& address = stream_info->downstreamAddressProvider().remoteAddress();
      if (address != nullptr && address->type() == Network::Address::Type::Ip) {
        *result = address->ip()->port();
        ok = true;
      }
    }
    break;
  }
  case envoy_dynamic_module_type_attribute_id_DestinationPort: {
    const auto stream_info = filter->streamInfo();
    if (stream_info) {
      const auto& address = stream_info->downstreamAddressProvider().localAddress();
      if (address != nullptr && address->type() == Network::Address::Type::Ip) {
        *result = address->ip()->port();
        ok = true;
      }
    }
    break;
  }
  case envoy_dynamic_module_type_attribute_id_ConnectionId: {
    const auto connection = filter->connection();
    if (connection) {
      *result = connection->id();
      ok = true;
    }
    break;
  }
  default: {
    // Fall back to the shared context accessor for stream-info-based attributes that are not
    // served from the live request state above.
    if (const auto stream_info = filter->streamInfo(); stream_info != nullptr) {
      const ContextAccessor::HttpAttributeContext context{
          filter->requestHeaders().ptr(), filter->responseHeaders().ptr(),
          filter->responseTrailers().ptr(), filter->requestTrailers().ptr()};
      ok = ContextAccessor::getAttributeInt(*stream_info, attribute_id, result, &context);
    }
    break;
  }
  }
  return ok;
}

bool envoy_dynamic_module_callback_http_filter_get_attribute_bool(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_attribute_id attribute_id, bool* result) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  bool ok = false;
  switch (attribute_id) {
  case envoy_dynamic_module_type_attribute_id_ConnectionMtls: {
    const auto connection = filter->connection();
    if (connection.has_value() && connection->ssl()) {
      *result = connection->ssl()->peerCertificatePresented();
      ok = true;
    }
    break;
  }
  default: {
    // Fall back to the shared context accessor for stream-info-based attributes that are not
    // served from the live request state above.
    if (const auto stream_info = filter->streamInfo(); stream_info != nullptr) {
      ok = ContextAccessor::getAttributeBool(*stream_info, attribute_id, result);
    }
    break;
  }
  }
  return ok;
}

void envoy_dynamic_module_callback_http_get_timing_info(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_timing_info_v2* timing_out) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  ContextAccessor::getTimingInfoV2(filter->streamInfo(), timing_out);
}

void envoy_dynamic_module_callback_http_add_custom_flag(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer flag) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  if (filter->decoder_callbacks_ == nullptr) {
    return;
  }
  absl::string_view flag_name_view(flag.ptr, flag.length);
  filter->decoder_callbacks_->streamInfo().addCustomFlag(flag_name_view);
}

namespace {

envoy::config::core::v3::SocketOption::SocketState
mapHttpSocketState(envoy_dynamic_module_type_socket_option_state state) {
  switch (state) {
  case envoy_dynamic_module_type_socket_option_state_Prebind:
    return envoy::config::core::v3::SocketOption::STATE_PREBIND;
  case envoy_dynamic_module_type_socket_option_state_Bound:
    return envoy::config::core::v3::SocketOption::STATE_BOUND;
  case envoy_dynamic_module_type_socket_option_state_Listening:
    return envoy::config::core::v3::SocketOption::STATE_LISTENING;
  }
  return envoy::config::core::v3::SocketOption::STATE_PREBIND;
}

bool validateHttpSocketState(envoy_dynamic_module_type_socket_option_state state) {
  return state == envoy_dynamic_module_type_socket_option_state_Prebind ||
         state == envoy_dynamic_module_type_socket_option_state_Bound ||
         state == envoy_dynamic_module_type_socket_option_state_Listening;
}

} // namespace

bool envoy_dynamic_module_callback_http_set_socket_option_int(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, int64_t level, int64_t name,
    envoy_dynamic_module_type_socket_option_state state,
    envoy_dynamic_module_type_socket_direction direction, int64_t value) {
  ASSERT(validateHttpSocketState(state));
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  if (filter->decoder_callbacks_ == nullptr) {
    return false;
  }

  const auto level_int = narrowToInt(level);
  const auto name_int = narrowToInt(name);
  const auto value_int = narrowToInt(value);
  if (!level_int.has_value() || !name_int.has_value() || !value_int.has_value()) {
    return false;
  }

  if (direction == envoy_dynamic_module_type_socket_direction_Downstream) {
    // For downstream, apply directly to the existing connection socket
    auto connection = filter->decoder_callbacks_->connection();
    if (!connection.has_value()) {
      return false;
    }
    int int_value = *value_int;
    auto value_span = absl::MakeSpan(reinterpret_cast<uint8_t*>(&int_value), sizeof(int_value));
    Network::SocketOptionName option_name(*level_int, *name_int, "");
    // const_cast is safe here because setSocketOption modifies the underlying socket,
    // not the Connection object's logical state.
    if (!const_cast<Network::Connection&>(*connection).setSocketOption(option_name, value_span)) {
      return false;
    }
  } else {
    // For upstream, add to upstream socket options (applied when connection is established)
    auto option = std::make_shared<Network::SocketOptionImpl>(
        mapHttpSocketState(state), Network::SocketOptionName(*level_int, *name_int, ""),
        *value_int);
    Network::Socket::OptionsSharedPtr option_list = std::make_shared<Network::Socket::Options>();
    option_list->push_back(option);
    filter->decoder_callbacks_->addUpstreamSocketOptions(option_list);
  }

  filter->storeSocketOptionInt(level, name, state, direction, value);
  return true;
}

bool envoy_dynamic_module_callback_http_set_socket_option_bytes(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, int64_t level, int64_t name,
    envoy_dynamic_module_type_socket_option_state state,
    envoy_dynamic_module_type_socket_direction direction,
    envoy_dynamic_module_type_module_buffer value) {
  ASSERT(validateHttpSocketState(state));
  if (value.ptr == nullptr) {
    return false;
  }
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  if (filter->decoder_callbacks_ == nullptr) {
    return false;
  }

  const auto level_int = narrowToInt(level);
  const auto name_int = narrowToInt(name);
  if (!level_int.has_value() || !name_int.has_value()) {
    return false;
  }

  absl::string_view value_view(value.ptr, value.length);

  if (direction == envoy_dynamic_module_type_socket_direction_Downstream) {
    // For downstream, apply directly to the existing connection socket
    auto connection = filter->decoder_callbacks_->connection();
    if (!connection.has_value()) {
      return false;
    }
    // Need to copy to a mutable buffer since setSocketOption takes non-const span
    std::vector<uint8_t> mutable_value(value.ptr, value.ptr + value.length);
    auto value_span = absl::MakeSpan(mutable_value);
    Network::SocketOptionName option_name(*level_int, *name_int, "");
    // const_cast is safe here because setSocketOption modifies the underlying socket,
    // not the Connection object's logical state.
    if (!const_cast<Network::Connection&>(*connection).setSocketOption(option_name, value_span)) {
      return false;
    }
  } else {
    // For upstream, add to upstream socket options (applied when connection is established)
    auto option = std::make_shared<Network::SocketOptionImpl>(
        mapHttpSocketState(state), Network::SocketOptionName(*level_int, *name_int, ""),
        value_view);
    Network::Socket::OptionsSharedPtr option_list = std::make_shared<Network::Socket::Options>();
    option_list->push_back(option);
    filter->decoder_callbacks_->addUpstreamSocketOptions(option_list);
  }

  filter->storeSocketOptionBytes(level, name, state, direction, value_view);
  return true;
}

bool envoy_dynamic_module_callback_http_get_socket_option_int(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, int64_t level, int64_t name,
    envoy_dynamic_module_type_socket_option_state state,
    envoy_dynamic_module_type_socket_direction direction, int64_t* value_out) {
  ASSERT(validateHttpSocketState(state));
  if (value_out == nullptr) {
    return false;
  }
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  return filter->tryGetSocketOptionInt(level, name, state, direction, *value_out);
}

bool envoy_dynamic_module_callback_http_get_socket_option_bytes(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, int64_t level, int64_t name,
    envoy_dynamic_module_type_socket_option_state state,
    envoy_dynamic_module_type_socket_direction direction,
    envoy_dynamic_module_type_envoy_buffer* value_out) {
  ASSERT(validateHttpSocketState(state));
  if (value_out == nullptr) {
    return false;
  }
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  absl::string_view value_view;
  if (!filter->tryGetSocketOptionBytes(level, name, state, direction, value_view)) {
    return false;
  }
  value_out->ptr = value_view.data();
  value_out->length = value_view.size();
  return true;
}

uint64_t envoy_dynamic_module_callback_http_get_buffer_limit(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto* callbacks = filter->callbacks();
  if (callbacks == nullptr) {
    return 0;
  }
  return callbacks->bufferLimit();
}

void envoy_dynamic_module_callback_http_set_buffer_limit(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, uint64_t limit) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto* callbacks = filter->callbacks();
  if (callbacks == nullptr) {
    return;
  }
  callbacks->setBufferLimit(limit);
}

envoy_dynamic_module_type_http_callout_init_result
envoy_dynamic_module_callback_http_filter_http_callout(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, uint64_t* callout_id,
    envoy_dynamic_module_type_module_buffer cluster_name,
    envoy_dynamic_module_type_module_http_header* headers, size_t headers_size,
    envoy_dynamic_module_type_module_buffer body, uint64_t timeout_milliseconds) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);

  // Try to get the cluster from the cluster manager for the given cluster name.
  absl::string_view cluster_name_view(cluster_name.ptr, cluster_name.length);

  // Construct the request message, starting with the headers, checking for required headers, and
  // adding the body if present.
  std::unique_ptr<RequestHeaderMapImpl> hdrs = Http::RequestHeaderMapImpl::create();
  for (size_t i = 0; i < headers_size; i++) {
    const auto& header = &headers[i];
    const absl::string_view key(static_cast<const char*>(header->key_ptr), header->key_length);
    const absl::string_view value(static_cast<const char*>(header->value_ptr),
                                  header->value_length);
    hdrs->addCopy(Http::LowerCaseString(key), value);
  }
  Http::RequestMessagePtr message(new Http::RequestMessageImpl(std::move(hdrs)));
  if (message->headers().Path() == nullptr || message->headers().Method() == nullptr ||
      message->headers().Host() == nullptr) {
    return envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders;
  }
  if (body.length > 0) {
    message->body().add(absl::string_view(static_cast<const char*>(body.ptr), body.length));
    message->headers().setContentLength(body.length);
  }
  return filter->sendHttpCallout(callout_id, cluster_name_view, std::move(message),
                                 timeout_milliseconds);
}

envoy_dynamic_module_type_http_callout_init_result
envoy_dynamic_module_callback_http_filter_start_http_stream(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, uint64_t* stream_id_out,
    envoy_dynamic_module_type_module_buffer cluster_name,
    envoy_dynamic_module_type_module_http_header* headers, size_t headers_size,
    envoy_dynamic_module_type_module_buffer body, bool end_stream, uint64_t timeout_milliseconds) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);

  // Try to get the cluster from the cluster manager for the given cluster name.
  absl::string_view cluster_name_view(cluster_name.ptr, cluster_name.length);

  // Construct the request message, starting with the headers, checking for required headers, and
  // adding the body if present.
  std::unique_ptr<RequestHeaderMapImpl> hdrs = Http::RequestHeaderMapImpl::create();
  for (size_t i = 0; i < headers_size; i++) {
    const auto& header = &headers[i];
    const absl::string_view key(static_cast<const char*>(header->key_ptr), header->key_length);
    const absl::string_view value(static_cast<const char*>(header->value_ptr),
                                  header->value_length);
    hdrs->addCopy(Http::LowerCaseString(key), value);
  }
  Http::RequestMessagePtr message(new Http::RequestMessageImpl(std::move(hdrs)));
  if (message->headers().Path() == nullptr || message->headers().Method() == nullptr ||
      message->headers().Host() == nullptr) {
    return envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders;
  }
  if (body.length > 0) {
    message->body().add(absl::string_view(body.ptr, body.length));
  }
  return filter->startHttpStream(stream_id_out, cluster_name_view, std::move(message), end_stream,
                                 timeout_milliseconds);
}

void envoy_dynamic_module_callback_http_filter_reset_http_stream(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, uint64_t stream_id) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  filter->resetHttpStream(stream_id);
}

bool envoy_dynamic_module_callback_http_stream_send_data(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, uint64_t stream_id,
    envoy_dynamic_module_type_module_buffer data, bool end_stream) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);

  // Create a buffer and send the data.
  Buffer::OwnedImpl buffer;
  if (data.length > 0) {
    buffer.add(absl::string_view(data.ptr, data.length));
  }
  return filter->sendStreamData(stream_id, buffer, end_stream);
}

bool envoy_dynamic_module_callback_http_stream_send_trailers(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, uint64_t stream_id,
    envoy_dynamic_module_type_module_http_header* trailers, size_t trailers_size) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);

  // Construct the trailers.
  std::unique_ptr<RequestTrailerMapImpl> trailer_map = Http::RequestTrailerMapImpl::create();
  for (size_t i = 0; i < trailers_size; i++) {
    const auto& trailer = &trailers[i];
    const absl::string_view key(static_cast<const char*>(trailer->key_ptr), trailer->key_length);
    const absl::string_view value(static_cast<const char*>(trailer->value_ptr),
                                  trailer->value_length);
    trailer_map->addCopy(Http::LowerCaseString(key), value);
  }

  return filter->sendStreamTrailers(stream_id, std::move(trailer_map));
}

envoy_dynamic_module_type_http_filter_scheduler_module_ptr
envoy_dynamic_module_callback_http_filter_scheduler_new(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  return new DynamicModuleHttpFilterScheduler(filter->ensureSchedulerTarget());
}

void envoy_dynamic_module_callback_http_filter_scheduler_delete(
    envoy_dynamic_module_type_http_filter_scheduler_module_ptr scheduler_module_ptr) {
  delete static_cast<DynamicModuleHttpFilterScheduler*>(scheduler_module_ptr);
}

void envoy_dynamic_module_callback_http_filter_scheduler_commit(
    envoy_dynamic_module_type_http_filter_scheduler_module_ptr scheduler_module_ptr,
    uint64_t event_id) {
  DynamicModuleHttpFilterScheduler* scheduler =
      static_cast<DynamicModuleHttpFilterScheduler*>(scheduler_module_ptr);
  scheduler->commit(event_id);
}

envoy_dynamic_module_type_http_filter_config_scheduler_module_ptr
envoy_dynamic_module_callback_http_filter_config_scheduler_new(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);
  return new DynamicModuleHttpFilterConfigScheduler(filter_config->scheduler_target_);
}

void envoy_dynamic_module_callback_http_filter_config_scheduler_delete(
    envoy_dynamic_module_type_http_filter_config_scheduler_module_ptr scheduler_module_ptr) {
  delete static_cast<DynamicModuleHttpFilterConfigScheduler*>(scheduler_module_ptr);
}

void envoy_dynamic_module_callback_http_filter_config_scheduler_commit(
    envoy_dynamic_module_type_http_filter_config_scheduler_module_ptr scheduler_module_ptr,
    uint64_t event_id) {
  DynamicModuleHttpFilterConfigScheduler* scheduler =
      static_cast<DynamicModuleHttpFilterConfigScheduler*>(scheduler_module_ptr);
  scheduler->commit(event_id);
}

envoy_dynamic_module_type_http_callout_init_result
envoy_dynamic_module_callback_http_filter_config_http_callout(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr,
    uint64_t* callout_id_out, envoy_dynamic_module_type_module_buffer cluster_name,
    envoy_dynamic_module_type_module_http_header* headers, size_t headers_size,
    envoy_dynamic_module_type_module_buffer body, uint64_t timeout_milliseconds) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);

  absl::string_view cluster_name_view(cluster_name.ptr, cluster_name.length);

  std::unique_ptr<RequestHeaderMapImpl> hdrs = Http::RequestHeaderMapImpl::create();
  for (size_t i = 0; i < headers_size; i++) {
    const auto& header = &headers[i];
    const absl::string_view key(static_cast<const char*>(header->key_ptr), header->key_length);
    const absl::string_view value(static_cast<const char*>(header->value_ptr),
                                  header->value_length);
    hdrs->addCopy(Http::LowerCaseString(key), value);
  }
  Http::RequestMessagePtr message(new Http::RequestMessageImpl(std::move(hdrs)));
  if (message->headers().Path() == nullptr || message->headers().Method() == nullptr ||
      message->headers().Host() == nullptr) {
    return envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders;
  }
  if (body.length > 0) {
    message->body().add(absl::string_view(static_cast<const char*>(body.ptr), body.length));
    message->headers().setContentLength(body.length);
  }
  return filter_config->sendHttpCallout(callout_id_out, cluster_name_view, std::move(message),
                                        timeout_milliseconds);
}

envoy_dynamic_module_type_http_callout_init_result
envoy_dynamic_module_callback_http_filter_config_start_http_stream(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr,
    uint64_t* stream_id_out, envoy_dynamic_module_type_module_buffer cluster_name,
    envoy_dynamic_module_type_module_http_header* headers, size_t headers_size,
    envoy_dynamic_module_type_module_buffer body, bool end_stream, uint64_t timeout_milliseconds) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);

  absl::string_view cluster_name_view(cluster_name.ptr, cluster_name.length);

  std::unique_ptr<RequestHeaderMapImpl> hdrs = Http::RequestHeaderMapImpl::create();
  for (size_t i = 0; i < headers_size; i++) {
    const auto& header = &headers[i];
    const absl::string_view key(static_cast<const char*>(header->key_ptr), header->key_length);
    const absl::string_view value(static_cast<const char*>(header->value_ptr),
                                  header->value_length);
    hdrs->addCopy(Http::LowerCaseString(key), value);
  }
  Http::RequestMessagePtr message(new Http::RequestMessageImpl(std::move(hdrs)));
  if (message->headers().Path() == nullptr || message->headers().Method() == nullptr ||
      message->headers().Host() == nullptr) {
    return envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders;
  }
  if (body.length > 0) {
    message->body().add(absl::string_view(body.ptr, body.length));
  }
  return filter_config->startHttpStream(stream_id_out, cluster_name_view, std::move(message),
                                        end_stream, timeout_milliseconds);
}

void envoy_dynamic_module_callback_http_filter_config_reset_http_stream(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr,
    uint64_t stream_id) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);
  filter_config->resetHttpStream(stream_id);
}

bool envoy_dynamic_module_callback_http_filter_config_stream_send_data(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr,
    uint64_t stream_id, envoy_dynamic_module_type_module_buffer data, bool end_stream) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);

  Buffer::OwnedImpl buffer;
  if (data.length > 0) {
    buffer.add(absl::string_view(data.ptr, data.length));
  }
  return filter_config->sendStreamData(stream_id, buffer, end_stream);
}

bool envoy_dynamic_module_callback_http_filter_config_stream_send_trailers(
    envoy_dynamic_module_type_http_filter_config_envoy_ptr filter_config_envoy_ptr,
    uint64_t stream_id, envoy_dynamic_module_type_module_http_header* trailers,
    size_t trailers_size) {
  auto filter_config = static_cast<DynamicModuleHttpFilterConfig*>(filter_config_envoy_ptr);

  std::unique_ptr<RequestTrailerMapImpl> trailer_map = Http::RequestTrailerMapImpl::create();
  for (size_t i = 0; i < trailers_size; i++) {
    const auto& trailer = &trailers[i];
    const absl::string_view key(static_cast<const char*>(trailer->key_ptr), trailer->key_length);
    const absl::string_view value(static_cast<const char*>(trailer->value_ptr),
                                  trailer->value_length);
    trailer_map->addCopy(Http::LowerCaseString(key), value);
  }
  return filter_config->sendStreamTrailers(stream_id, std::move(trailer_map));
}

void envoy_dynamic_module_callback_http_filter_continue_decoding(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr) {
  DynamicModuleHttpFilter* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  filter->continueDecoding();
}

void envoy_dynamic_module_callback_http_filter_continue_encoding(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr) {
  DynamicModuleHttpFilter* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  filter->continueEncoding();
}

uint32_t envoy_dynamic_module_callback_http_filter_get_worker_index(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr) {
  auto filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  return filter->workerIndex();
}

// ----------------------------- Tracing callbacks -----------------------------

envoy_dynamic_module_type_span_envoy_ptr envoy_dynamic_module_callback_http_get_active_span(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  Tracing::Span& span = filter->activeSpan();
  // Return nullptr if the span is a NullSpan (tracing is not enabled).
  if (dynamic_cast<Tracing::NullSpan*>(&span) != nullptr) {
    return nullptr;
  }
  return &span;
}

void envoy_dynamic_module_callback_http_span_set_tag(
    envoy_dynamic_module_type_span_envoy_ptr span_ptr, envoy_dynamic_module_type_module_buffer key,
    envoy_dynamic_module_type_module_buffer value) {
  if (span_ptr == nullptr) {
    return;
  }
  auto* span = static_cast<Tracing::Span*>(span_ptr);
  absl::string_view key_view(key.ptr, key.length);
  absl::string_view value_view(value.ptr, value.length);
  span->setTag(key_view, value_view);
}

void envoy_dynamic_module_callback_http_span_set_tag_batch(
    envoy_dynamic_module_type_span_envoy_ptr span_ptr,
    const envoy_dynamic_module_type_module_key_value_pair* tags, size_t tags_size) {
  if (span_ptr == nullptr || tags_size == 0) {
    return;
  }
  auto* span = static_cast<Tracing::Span*>(span_ptr);
  span->reserveTags(tags_size);
  for (size_t i = 0; i < tags_size; i++) {
    span->setTag(absl::string_view(tags[i].key_ptr, tags[i].key_length),
                 absl::string_view(tags[i].value_ptr, tags[i].value_length));
  }
}

void envoy_dynamic_module_callback_http_span_set_operation(
    envoy_dynamic_module_type_span_envoy_ptr span_ptr,
    envoy_dynamic_module_type_module_buffer operation) {
  if (span_ptr == nullptr) {
    return;
  }
  auto* span = static_cast<Tracing::Span*>(span_ptr);
  absl::string_view operation_view(operation.ptr, operation.length);
  span->setOperation(operation_view);
}

void envoy_dynamic_module_callback_http_span_log(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_span_envoy_ptr span_ptr,
    envoy_dynamic_module_type_module_buffer event) {
  if (filter_envoy_ptr == nullptr || span_ptr == nullptr) {
    return;
  }
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto* span = static_cast<Tracing::Span*>(span_ptr);
  absl::string_view event_view(event.ptr, event.length);
  auto* cb = filter->callbacks();
  if (cb != nullptr) {
    span->log(cb->dispatcher().timeSource().systemTime(), std::string(event_view));
  }
}

void envoy_dynamic_module_callback_http_span_set_sampled(
    envoy_dynamic_module_type_span_envoy_ptr span_ptr, bool sampled) {
  if (span_ptr == nullptr) {
    return;
  }
  auto* span = static_cast<Tracing::Span*>(span_ptr);
  span->setSampled(sampled);
}

void envoy_dynamic_module_callback_http_span_disable_local_decision(
    envoy_dynamic_module_type_span_envoy_ptr span_ptr) {
  if (span_ptr == nullptr) {
    return;
  }
  auto* span = static_cast<Tracing::Span*>(span_ptr);
  span->disableLocalDecision();
}

// Thread-local storage for temporary strings returned by tracing functions.
// These strings are valid until the next call to a tracing function on the same thread.
static thread_local std::string tls_trace_string_storage;

bool envoy_dynamic_module_callback_http_span_get_baggage(
    envoy_dynamic_module_type_span_envoy_ptr span_ptr, envoy_dynamic_module_type_module_buffer key,
    envoy_dynamic_module_type_envoy_buffer* result) {
  if (span_ptr == nullptr || result == nullptr) {
    return false;
  }
  auto* span = static_cast<Tracing::Span*>(span_ptr);
  absl::string_view key_view(key.ptr, key.length);
  tls_trace_string_storage = span->getBaggage(key_view);
  if (tls_trace_string_storage.empty()) {
    result->ptr = nullptr;
    result->length = 0;
    return false;
  }
  result->ptr = tls_trace_string_storage.data();
  result->length = tls_trace_string_storage.size();
  return true;
}

void envoy_dynamic_module_callback_http_span_set_baggage(
    envoy_dynamic_module_type_span_envoy_ptr span_ptr, envoy_dynamic_module_type_module_buffer key,
    envoy_dynamic_module_type_module_buffer value) {
  if (span_ptr == nullptr) {
    return;
  }
  auto* span = static_cast<Tracing::Span*>(span_ptr);
  absl::string_view key_view(key.ptr, key.length);
  absl::string_view value_view(value.ptr, value.length);
  span->setBaggage(key_view, value_view);
}

bool envoy_dynamic_module_callback_http_span_get_trace_id(
    envoy_dynamic_module_type_span_envoy_ptr span_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  if (span_ptr == nullptr || result == nullptr) {
    return false;
  }
  auto* span = static_cast<Tracing::Span*>(span_ptr);
  tls_trace_string_storage = span->getTraceId();
  if (tls_trace_string_storage.empty()) {
    result->ptr = nullptr;
    result->length = 0;
    return false;
  }
  result->ptr = tls_trace_string_storage.data();
  result->length = tls_trace_string_storage.size();
  return true;
}

bool envoy_dynamic_module_callback_http_span_get_span_id(
    envoy_dynamic_module_type_span_envoy_ptr span_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  if (span_ptr == nullptr || result == nullptr) {
    return false;
  }
  auto* span = static_cast<Tracing::Span*>(span_ptr);
  tls_trace_string_storage = span->getSpanId();
  if (tls_trace_string_storage.empty()) {
    result->ptr = nullptr;
    result->length = 0;
    return false;
  }
  result->ptr = tls_trace_string_storage.data();
  result->length = tls_trace_string_storage.size();
  return true;
}

bool envoy_dynamic_module_callback_http_span_is_sampled(
    envoy_dynamic_module_type_span_envoy_ptr span_ptr) {
  if (span_ptr == nullptr) {
    return false;
  }
  return static_cast<Tracing::Span*>(span_ptr)->exportedSpan();
}

envoy_dynamic_module_type_child_span_module_ptr envoy_dynamic_module_callback_http_span_spawn_child(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_span_envoy_ptr span_ptr,
    envoy_dynamic_module_type_module_buffer operation_name) {
  if (filter_envoy_ptr == nullptr || span_ptr == nullptr) {
    return nullptr;
  }
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto* parent_span = static_cast<Tracing::Span*>(span_ptr);
  absl::string_view operation_view(operation_name.ptr, operation_name.length);

  auto* cb = filter->callbacks();
  if (cb == nullptr) {
    return nullptr;
  }

  // Create a child span with default egress tracing config.
  Tracing::SpanPtr child =
      parent_span->spawnChild(Tracing::EgressConfig::get(), std::string(operation_view),
                              cb->dispatcher().timeSource().systemTime());
  if (child == nullptr) {
    return nullptr;
  }
  // Release ownership to the module - the module is responsible for calling finish.
  return child.release();
}

void envoy_dynamic_module_callback_http_child_span_finish(
    envoy_dynamic_module_type_child_span_module_ptr span_ptr) {
  if (span_ptr == nullptr) {
    return;
  }
  auto* span = static_cast<Tracing::Span*>(span_ptr);
  span->finishSpan();
  delete span;
}

// ------------------- Cluster/Upstream Information Callbacks -------------------------

bool envoy_dynamic_module_callback_http_get_cluster_name(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  if (result == nullptr) {
    return false;
  }
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto* callbacks = filter->callbacks();
  if (callbacks == nullptr) {
    return false;
  }
  auto cluster_info = callbacks->clusterInfo();
  if (!cluster_info) {
    return false;
  }
  const std::string& name = cluster_info->name();
  result->ptr = name.data();
  result->length = name.size();
  return true;
}

bool envoy_dynamic_module_callback_http_get_cluster_host_count(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, uint32_t priority,
    size_t* total_count, size_t* healthy_count, size_t* degraded_count) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto* callbacks = filter->callbacks();
  if (callbacks == nullptr) {
    return false;
  }
  auto cluster_info = callbacks->clusterInfo();
  if (!cluster_info) {
    return false;
  }
  // Access the thread local cluster to get host information via the filter config's cluster
  // manager.
  if (!filter->hasConfig()) {
    return false;
  }
  auto* tl_cluster =
      filter->getFilterConfig().cluster_manager_.getThreadLocalCluster(cluster_info->name());
  if (tl_cluster == nullptr) {
    return false;
  }
  const auto& priority_set = tl_cluster->prioritySet();
  if (priority >= priority_set.hostSetsPerPriority().size()) {
    return false;
  }
  const auto& host_set = priority_set.hostSetsPerPriority()[priority];
  if (host_set == nullptr) {
    return false;
  }
  if (total_count != nullptr) {
    *total_count = host_set->hosts().size();
  }
  if (healthy_count != nullptr) {
    *healthy_count = host_set->healthyHosts().size();
  }
  if (degraded_count != nullptr) {
    *degraded_count = host_set->degradedHosts().size();
  }
  return true;
}

bool envoy_dynamic_module_callback_http_set_upstream_override_host(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_buffer host, bool strict) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  if (filter->decoder_callbacks_ == nullptr) {
    return false;
  }
  if (host.ptr == nullptr || host.length == 0) {
    return false;
  }
  absl::string_view host_view(host.ptr, host.length);
  // Validate that the host is a valid IP address.
  if (!Http::Utility::parseAuthority(host_view).is_ip_address_) {
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), debug,
                        "override host is not a valid IP address: {}", host_view);
    return false;
  }
  filter->decoder_callbacks_->setUpstreamOverrideHost(
      Upstream::LoadBalancerContext::OverrideHost{std::string(host_view), strict});
  return true;
}

uint64_t envoy_dynamic_module_callback_http_get_upstream_connection_id(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  const auto* upstream_info = filter->upstreamInfo();
  if (upstream_info == nullptr || !upstream_info->upstreamConnectionId().has_value()) {
    return 0;
  }
  return upstream_info->upstreamConnectionId().value();
}

bool envoy_dynamic_module_callback_http_get_upstream_remote_address(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  const auto* upstream_info = filter->upstreamInfo();
  if (upstream_info == nullptr) {
    return false;
  }
  const auto& remote_address = upstream_info->upstreamRemoteAddress();
  if (remote_address == nullptr) {
    return false;
  }
  const auto address = remote_address->asStringView();
  *result = {.ptr = const_cast<char*>(address.data()), .length = address.size()};
  return true;
}

bool envoy_dynamic_module_callback_http_get_downstream_direct_remote_address(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* result) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  const auto* stream_info = filter->streamInfo();
  if (stream_info == nullptr) {
    return false;
  }
  const auto& remote_address = stream_info->downstreamAddressProvider().directRemoteAddress();
  if (remote_address == nullptr) {
    return false;
  }
  const auto address = remote_address->asStringView();
  *result = {.ptr = const_cast<char*>(address.data()), .length = address.size()};
  return true;
}

size_t envoy_dynamic_module_callback_http_get_upstream_hosts_attempted_size(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  const auto* upstream_info = filter->upstreamInfo();
  if (upstream_info == nullptr) {
    return 0;
  }
  size_t size = 0;
  for (const auto& host : upstream_info->upstreamHostsAttempted()) {
    if (host != nullptr && host->address() != nullptr) {
      ++size;
    }
  }
  return size;
}

bool envoy_dynamic_module_callback_http_get_upstream_hosts_attempted(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_envoy_buffer* hosts_out) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  const auto* upstream_info = filter->upstreamInfo();
  if (upstream_info == nullptr) {
    return false;
  }
  size_t index = 0;
  for (const auto& host : upstream_info->upstreamHostsAttempted()) {
    if (host == nullptr) {
      continue;
    }
    const auto address = host->address();
    if (address == nullptr) {
      continue;
    }
    const auto address_string = address->asStringView();
    hosts_out[index++] = {.ptr = const_cast<char*>(address_string.data()),
                          .length = address_string.size()};
  }
  return true;
}

size_t envoy_dynamic_module_callback_http_get_upstream_connection_ids_attempted_size(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  const auto* upstream_info = filter->upstreamInfo();
  if (upstream_info == nullptr) {
    return 0;
  }
  return upstream_info->upstreamConnectionIdsAttempted().size();
}

bool envoy_dynamic_module_callback_http_get_upstream_connection_ids_attempted(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    uint64_t* connection_ids_out) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  const auto* upstream_info = filter->upstreamInfo();
  if (upstream_info == nullptr) {
    return false;
  }
  size_t index = 0;
  for (const uint64_t id : upstream_info->upstreamConnectionIdsAttempted()) {
    connection_ids_out[index++] = id;
  }
  return true;
}

// ------------------- Stream Control Callbacks -------------------------

void envoy_dynamic_module_callback_http_filter_reset_stream(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_http_filter_stream_reset_reason reason,
    envoy_dynamic_module_type_module_buffer details) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  if (filter->decoder_callbacks_ == nullptr || filter->streamControlBlocked("reset_stream")) {
    return;
  }
  Http::StreamResetReason envoy_reason;
  switch (reason) {
  case envoy_dynamic_module_type_http_filter_stream_reset_reason_LocalReset:
    envoy_reason = Http::StreamResetReason::LocalReset;
    break;
  case envoy_dynamic_module_type_http_filter_stream_reset_reason_LocalRefusedStreamReset:
    envoy_reason = Http::StreamResetReason::LocalRefusedStreamReset;
    break;
  default:
    envoy_reason = Http::StreamResetReason::LocalReset;
    break;
  }
  absl::string_view details_view;
  if (details.ptr != nullptr && details.length > 0) {
    details_view = absl::string_view(details.ptr, details.length);
  }
  filter->decoder_callbacks_->resetStream(envoy_reason, details_view);
}

void envoy_dynamic_module_callback_http_filter_send_go_away_and_close(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr, bool graceful) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  // A graceful go away only starts a drain. An immediate one closes the connection, which resets
  // every stream on it, the one whose hook is running included.
  if (filter->decoder_callbacks_ == nullptr ||
      (!graceful && filter->streamControlBlocked("send_go_away"))) {
    return;
  }
  filter->decoder_callbacks_->sendGoAwayAndClose(graceful);
}

bool envoy_dynamic_module_callback_http_filter_recreate_stream(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr,
    envoy_dynamic_module_type_module_http_header* headers, size_t headers_size) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  if (filter->decoder_callbacks_ == nullptr || filter->streamControlBlocked("recreate_stream")) {
    return false;
  }

  const Http::ResponseHeaderMap* response_headers = nullptr;

  // If headers are provided, build a response header map for internal redirects.
  std::unique_ptr<Http::ResponseHeaderMapImpl> custom_headers;
  if (headers != nullptr && headers_size > 0) {
    custom_headers = Http::ResponseHeaderMapImpl::create();
    for (size_t i = 0; i < headers_size; ++i) {
      absl::string_view key(headers[i].key_ptr, headers[i].key_length);
      absl::string_view value(headers[i].value_ptr, headers[i].value_length);
      custom_headers->addCopy(Http::LowerCaseString(key), value);
    }
    response_headers = custom_headers.get();
  }

  return filter->decoder_callbacks_->recreateStream(response_headers);
}

void envoy_dynamic_module_callback_http_clear_route_cluster_cache(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  if (filter->decoder_callbacks_ == nullptr) {
    return;
  }
  auto downstream_callbacks = filter->decoder_callbacks_->downstreamCallbacks();
  if (!downstream_callbacks.has_value()) {
    return;
  }
  downstream_callbacks->refreshRouteCluster();
}

void envoy_dynamic_module_callback_http_drain_connection_upon_completion(
    envoy_dynamic_module_type_http_filter_envoy_ptr filter_envoy_ptr) {
  auto* filter = static_cast<DynamicModuleHttpFilter*>(filter_envoy_ptr);
  auto* stream_info = filter->streamInfo();
  if (stream_info == nullptr) {
    return;
  }
  stream_info->setShouldDrainConnectionUponCompletion(true);
}

} // extern "C"
