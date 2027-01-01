#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "sdk_common.h"

namespace Envoy {
namespace DynamicModules {

/** Interface definitions for the dynamic module SDK. */

/**
 * BufferView should have the same layout as envoy_dynamic_module_type_module_buffer
 * and envoy_dynamic_module_type_envoy_buffer.
 */
class BufferView {
public:
  /**
   * Constructs a BufferView from a string_view.
   * @param data The string view to construct from.
   */
  BufferView(std::string_view data) : data_(data.data()), length_(data.size()) {}
  BufferView(const char* data, size_t length) : data_(data), length_(length) {}
  /**
   * Default constructor.
   */
  BufferView() = default;

  /**
   * Returns the buffer as a string_view.
   * @return The buffer contents as a string_view.
   */
  std::string_view toStringView() const { return {data_, length_}; }

  size_t size() const { return length_; }
  const char* data() const { return data_; }

private:
  const char* data_{};
  size_t length_{};
};

/**
 * HeaderView should have the same layout as envoy_dynamic_module_type_module_http_header
 * and envoy_dynamic_module_type_envoy_http_header.
 *
 * Envoy does not check the keys and values of the HeaderViews given to it, such as the headers of
 * local replies, callouts and streams. Check any that come from request data or other untrusted
 * input with Utility::isValidHeaderName() and Utility::isValidHeaderValue() first.
 */
class HeaderView {
public:
  /**
   * Constructs a HeaderView from key and value string_views.
   * @param key The header key.
   * @param value The header value.
   */
  HeaderView(std::string_view key, std::string_view value)
      : key_data_(key.data()), key_length_(key.size()), value_data_(value.data()),
        value_length_(value.size()) {}
  HeaderView(const char* key_data, size_t key_length, const char* value_data, size_t value_length)
      : key_data_(key_data), key_length_(key_length), value_data_(value_data),
        value_length_(value_length) {}
  /**
   * Default constructor.
   */
  HeaderView() = default;

  /**
   * Returns the header key as a string_view.
   * @return The header key.
   */
  std::string_view key() const { return {key_data_, key_length_}; }

  /**
   * Returns the header value as a string_view.
   * @return The header value.
   */
  std::string_view value() const { return {value_data_, value_length_}; }

  const char* keyData() const { return key_data_; }
  size_t keyLength() const { return key_length_; }
  const char* valueData() const { return value_data_; }
  size_t valueLength() const { return value_length_; }

private:
  const char* key_data_{};
  size_t key_length_{};
  const char* value_data_{};
  size_t value_length_{};
};

/** BodyBuffer interface */
class BodyBuffer {
public:
  virtual ~BodyBuffer();

  /**
   * Returns all data chunks in the buffer.
   * @return Vector of buffer views containing all chunks.
   */
  virtual std::vector<BufferView> getChunks() const = 0;

  /**
   * Returns the total size of the buffer.
   * @return The total size in bytes.
   */
  virtual size_t getSize() const = 0;

  /**
   * Removes size from the front of the buffer.
   * @param size Number of bytes to remove.
   */
  virtual void drain(size_t size) = 0;

  /**
   * Appends data to the buffer.
   * @param data The data to append.
   */
  virtual void append(std::string_view data) = 0;
};

/**
 * HeaderMap interface.
 *
 * Envoy does not check the keys and values given to set() and add(). Check any that come from
 * request data or other untrusted input with Utility::isValidHeaderName() and
 * Utility::isValidHeaderValue() first.
 */
class HeaderMap {
public:
  virtual ~HeaderMap();

  /**
   * Returns all values for a given header key.
   * @param key The header key to look up.
   * @return Vector of string views containing all values for the key.
   */
  virtual std::vector<std::string_view> get(std::string_view key) const = 0;

  /**
   * Returns the first value for a given header key.
   * @param key The header key to look up.
   * @return The first header value, or empty if not found.
   */
  virtual std::string_view getOne(std::string_view key) const = 0;

  /**
   * Returns all headers.
   * @return Vector of HeaderView containing all headers.
   */
  virtual std::vector<HeaderView> getAll() const = 0;

  /**
   * Return size of the header map.
   * @return The number of headers in the map.
   */
  virtual size_t size() const = 0;

  /**
   * Sets a header key-value pair (replaces existing).
   * @param key The header key.
   * @param value The header value.
   */
  virtual void set(std::string_view key, std::string_view value) = 0;

  /**
   * Adds a header key-value pair (appends to existing).
   * @param key The header key.
   * @param value The header value.
   */
  virtual void add(std::string_view key, std::string_view value) = 0;

  /**
   * Removes all headers with the given key.
   * @param key The header key to remove.
   */
  virtual void remove(std::string_view key) = 0;
};

/** Attribute IDs */
enum class AttributeID : uint32_t {
  RequestPath = 0,
  RequestUrlPath,
  RequestHost,
  RequestScheme,
  RequestMethod,
  RequestHeaders,
  RequestReferer,
  RequestUserAgent,
  RequestTime,
  RequestId,
  RequestProtocol,
  RequestQuery,
  RequestDuration,
  RequestSize,
  RequestTotalSize,
  ResponseCode,
  ResponseCodeDetails,
  ResponseFlags,
  ResponseGrpcStatus,
  ResponseHeaders,
  ResponseTrailers,
  ResponseSize,
  ResponseTotalSize,
  ResponseBackendLatency,
  SourceAddress,
  SourcePort,
  DestinationAddress,
  DestinationPort,
  ConnectionId,
  ConnectionMtls,
  ConnectionRequestedServerName,
  ConnectionTlsVersion,
  ConnectionSubjectLocalCertificate,
  ConnectionSubjectPeerCertificate,
  ConnectionDnsSanLocalCertificate,
  ConnectionDnsSanPeerCertificate,
  ConnectionUriSanLocalCertificate,
  ConnectionUriSanPeerCertificate,
  ConnectionSha256PeerCertificateDigest,
  ConnectionTransportFailureReason,
  ConnectionTerminationDetails,
  UpstreamAddress,
  UpstreamPort,
  UpstreamTlsVersion,
  UpstreamSubjectLocalCertificate,
  UpstreamSubjectPeerCertificate,
  UpstreamDnsSanLocalCertificate,
  UpstreamDnsSanPeerCertificate,
  UpstreamUriSanLocalCertificate,
  UpstreamUriSanPeerCertificate,
  UpstreamSha256PeerCertificateDigest,
  UpstreamLocalAddress,
  UpstreamTransportFailureReason,
  UpstreamRequestAttemptCount,
  UpstreamCxPoolReadyDuration,
  UpstreamLocality,
  XdsNode,
  XdsClusterName,
  XdsClusterMetadata,
  XdsListenerDirection,
  XdsListenerMetadata,
  XdsRouteName,
  XdsRouteMetadata,
  XdsVirtualHostName,
  XdsVirtualHostMetadata,
  XdsUpstreamHostMetadata,
  XdsFilterChainName,
  HealthCheck,
  UpstreamRequestedServerName,
  XdsVirtualClusterName,
  UpstreamProtocol
};

enum class LogLevel : uint32_t { Trace, Debug, Info, Warn, Error, Critical, Off };

enum class HttpCalloutInitResult : uint32_t {
  Success,
  MissingRequiredHeaders,
  ClusterNotFound,
  DuplicateCalloutId,
  CannotCreateRequest
};

enum class HttpCalloutResult : uint32_t { Success, Reset, ExceedResponseBufferLimit };

class HttpCalloutCallback {
public:
  virtual ~HttpCalloutCallback();

  /**
   * Invokes the callback with the HTTP callout result, headers, and body chunks.
   * @param result The HTTP callout result status.
   * @param headers Span of response headers.
   * @param body_chunks Span of response body chunks.
   */
  virtual void onHttpCalloutDone(HttpCalloutResult result, std::span<const HeaderView> headers,
                                 std::span<const BufferView> body_chunks) = 0;
};

enum class HttpStreamResetReason : uint32_t {
  ConnectionFailure,
  ConnectionTermination,
  LocalReset,
  LocalRefusedStreamReset,
  Overflow,
  RemoteReset,
  RemoteRefusedStreamReset,
  ProtocolError,
};

class HttpStreamCallback {
public:
  virtual ~HttpStreamCallback();

  /**
   * Called when response headers are received.
   * @param stream_id The ID of the stream.
   * @param headers The response headers.
   * @param end_stream Indicates if this is the end of the stream.
   */
  virtual void onHttpStreamHeaders(uint64_t stream_id, std::span<const HeaderView> headers,
                                   bool end_stream) = 0;

  /**
   * Called when response data is received.
   * @param stream_id The ID of the stream.
   * @param body The response body chunks.
   * @param end_stream Indicates if this is the end of the stream.
   */
  virtual void onHttpStreamData(uint64_t stream_id, std::span<const BufferView> body,
                                bool end_stream) = 0;

  /**
   * Called when response trailers are received.
   * @param stream_id The ID of the stream.
   * @param trailers The response trailers.
   */
  virtual void onHttpStreamTrailers(uint64_t stream_id, std::span<const HeaderView> trailers) = 0;

  /**
   * Called when the stream is complete.
   * @param stream_id The ID of the stream.
   */
  virtual void onHttpStreamComplete(uint64_t stream_id) = 0;

  /**
   * Called when the stream is reset.
   * @param stream_id The ID of the stream.
   * @param reason The reason for the reset.
   */
  virtual void onHttpStreamReset(uint64_t stream_id, HttpStreamResetReason reason) = 0;
};

enum class HttpFilterStreamResetReason : uint32_t {
  LocalReset,
  LocalRefusedStreamReset,
};

enum class SocketOptionState : uint32_t {
  Prebind,
  Bound,
  Listening,
};

enum class SocketDirection : uint32_t { Upstream, Downstream };

enum class FilterStateLifeSpan : uint32_t {
  FilterChain = 0,
  Request = 1,
  Connection = 2,
};

enum class FilterStateStreamSharing : uint32_t {
  None = 0,
  SharedWithUpstreamConnection = 1,
  SharedWithUpstreamConnectionOnce = 2,
};

struct ClusterHostCounts {
  uint64_t total;
  uint64_t healthy;
  uint64_t degraded;
};

/**
 * Stream timing from Envoy. start_time_unix_ns is a Unix timestamp in nanoseconds; all other fields
 * are nanosecond offsets from the monotonic request start. Unavailable values are std::nullopt;
 * zero is valid. Connection and handshake offsets can be negative when the connection predates the
 * request.
 */
struct TimingInfo {
  std::optional<int64_t> start_time_unix_ns;
  std::optional<int64_t> downstream_connection_begin_ns;
  std::optional<int64_t> downstream_handshake_start_ns;
  std::optional<int64_t> downstream_handshake_complete_ns;
  std::optional<int64_t> last_downstream_header_rx_byte_received_ns;
  std::optional<int64_t> last_downstream_rx_byte_received_ns;
  std::optional<int64_t> upstream_connect_start_ns;
  std::optional<int64_t> upstream_connect_complete_ns;
  std::optional<int64_t> upstream_handshake_complete_ns;
  std::optional<int64_t> first_upstream_tx_byte_sent_ns;
  std::optional<int64_t> last_upstream_tx_byte_sent_ns;
  std::optional<int64_t> first_upstream_rx_byte_received_ns;
  std::optional<int64_t> first_upstream_rx_body_byte_received_ns;
  std::optional<int64_t> last_upstream_rx_byte_received_ns;
  std::optional<int64_t> first_downstream_tx_byte_sent_ns;
  std::optional<int64_t> last_downstream_tx_byte_sent_ns;
  std::optional<int64_t> last_downstream_ack_received_ns;
  std::optional<int64_t> request_complete_duration_ns;
  std::optional<int64_t> downstream_connection_end_ns;
};

class ChildSpan;

/**
 * A tracing span for the current HTTP stream. The active span is owned by Envoy and must not be
 * finished by the module. A span may be stored and used in a later event hook on the same worker
 * thread. Do not use a span after the stream has ended or move it to another thread.
 */
class Span {
public:
  virtual ~Span() = default;

  virtual void setTag(std::string_view key, std::string_view value) = 0;
  virtual void
  setTags(std::initializer_list<std::pair<std::string_view, std::string_view>> tags) = 0;
  virtual void setOperation(std::string_view operation) = 0;
  virtual void log(std::string_view event) = 0;
  virtual void setSampled(bool sampled) = 0;
  virtual std::optional<std::string_view> getBaggage(std::string_view key) = 0;
  virtual void setBaggage(std::string_view key, std::string_view value) = 0;
  virtual std::optional<std::string_view> getTraceID() = 0;
  virtual std::optional<std::string_view> getSpanID() = 0;
  virtual bool isSampled() = 0;
  virtual std::unique_ptr<ChildSpan> spawnChild(std::string_view operation) = 0;
};

/**
 * A tracing span owned by the module. Call finish when done. A child span may be stored and
 * finished in a later event hook on the same worker thread, for example to cover off-thread work
 * that resumes in a scheduled callback.
 */
class ChildSpan : public Span {
public:
  virtual void finish() = 0;
};

class RouteSpecificConfig {
public:
  virtual ~RouteSpecificConfig();
};

class Scheduler {
public:
  virtual ~Scheduler();

  /**
   * Schedules a function for deferred execution. Once the filter or the config that the scheduler
   * came from is destroyed, the functions that have not run are destroyed without running, and so
   * is any function scheduled later, on the thread that schedules it.
   * @param func The function to schedule.
   */
  virtual void schedule(std::function<void()> func) = 0;
};

/**
 * A load shed point of the overload manager, which a filter config handle returns from
 * getLoadShedPoint. The module can check it in the callbacks of the filter config that returned it
 * and of its filters, but not while the config is destroyed or on threads of its own, since Envoy
 * can destroy the overload manager before the config when it shuts down. A module typically gets it
 * once while its config is created and keeps it in its own config.
 */
class LoadShedPoint {
public:
  virtual ~LoadShedPoint();

  /**
   * Decides whether to shed one unit of load, such as one request. It returns true with the
   * probability that the triggers of the load shed point give, and counts shed load in the
   * shed_load_count statistic of the load shed point. It reads the pressure of the synchronous
   * feedback resource monitors of the triggers and reports accepted load to them on the calling
   * thread. Checking a load shed point that Envoy also checks counts the same load twice.
   * @return True if the module should shed the load, false otherwise.
   */
  virtual bool shouldShedLoad() = 0;
};

class DownstreamWatermarkCallbacks {
public:
  virtual ~DownstreamWatermarkCallbacks();

  /**
   * Called when the downstream write buffer exceeds the high watermark.
   */
  virtual void onAboveWriteBufferHighWatermark() = 0;

  /**
   * Called when the downstream write buffer drops below the low watermark.
   */
  virtual void onBelowWriteBufferLowWatermark() = 0;
};

using MetricID = uint64_t;
enum class MetricsResult : uint32_t { Success, NotFound, InvalidTags, Frozen };

/**
 * An opaque identifier for a generic secret subscribed to via
 * HttpFilterConfigHandle::subscribeGenericSecret.
 */
using GenericSecretID = uint64_t;

class HttpFilterHandle {
public:
  virtual ~HttpFilterHandle();

  /**
   * Retrieves a string metadata value by namespace and key.
   * @param ns The metadata namespace.
   * @param key The metadata key.
   * @return The value, an empty string view when the value is an empty string, or std::nullopt
   * when the key is absent or not a string.
   */
  virtual std::optional<std::string_view> getMetadataString(std::string_view ns,
                                                            std::string_view key) = 0;

  /**
   * Retrieves a numeric metadata value by namespace and key.
   * @param ns The metadata namespace.
   * @param key The metadata key.
   * @return Pair of double and bool indicating if value was found.
   */
  virtual std::optional<double> getMetadataNumber(std::string_view ns, std::string_view key) = 0;

  /**
   * Retrieves a bool metadata value by namespace and key.
   * @param ns The metadata namespace.
   * @param key The metadata key.
   * @return The bool value if found, otherwise nullopt.
   */
  virtual std::optional<bool> getMetadataBool(std::string_view ns, std::string_view key) = 0;

  /**
   * Retrieves the type URL and serialized message payload of typed dynamic metadata.
   * The returned views are valid until the end of the current event hook unless a setter modifies
   * the metadata.
   * @param ns The typed metadata namespace.
   * @return The type URL and payload if found, otherwise nullopt. Empty fields are valid results.
   */
  virtual std::optional<std::pair<std::string_view, std::string_view>>
  getTypedMetadata(std::string_view ns) = 0;

  /**
   * Retrieves all keys in a metadata namespace.
   * @param ns The metadata namespace.
   * @return Vector of key strings.
   */
  virtual std::vector<std::string_view> getMetadataKeys(std::string_view ns) = 0;

  /**
   * Retrieves all namespace names in the metadata.
   * @return Vector of namespace name strings.
   */
  virtual std::vector<std::string_view> getMetadataNamespaces() = 0;

  /**
   * Sets a string metadata value.
   * @param ns The metadata namespace.
   * @param key The metadata key.
   * @param value The string value to set.
   */
  virtual void setMetadata(std::string_view ns, std::string_view key, std::string_view value) = 0;

  /**
   * Sets a numeric metadata value.
   * @param ns The metadata namespace.
   * @param key The metadata key.
   * @param value The numeric value to set.
   */
  virtual void setMetadata(std::string_view ns, std::string_view key, double value) = 0;

  /**
   * Sets a bool metadata value.
   * @param ns The metadata namespace.
   * @param key The metadata key.
   * @param value The bool value to set.
   */
  virtual void setMetadata(std::string_view ns, std::string_view key, bool value) = 0;

  // Prevent const char* from implicitly converting to bool instead of string_view.
  void setMetadata(std::string_view ns, std::string_view key, const char* value) {
    setMetadata(ns, key, std::string_view(value));
  }

  /**
   * Sets an entire metadata namespace from a serialized google.protobuf.Struct. The struct is
   * merged into the namespace and existing entries with the same key are overwritten. A buffer
   * that does not parse as a google.protobuf.Struct is a no-op.
   * @param ns The metadata namespace.
   * @param serialized_struct The serialized google.protobuf.Struct to set.
   */
  virtual void setMetadataStruct(std::string_view ns, std::string_view serialized_struct) = 0;

  /**
   * Sets an entire typed metadata namespace from a serialized google.protobuf.Any. The Any is
   * merged into the namespace's typed_filter_metadata entry, preserving the exact message type via
   * the Any type_url. A buffer that does not parse as a google.protobuf.Any is a no-op.
   * @param ns The metadata namespace.
   * @param serialized_any The serialized google.protobuf.Any to set.
   */
  virtual void setTypedMetadata(std::string_view ns, std::string_view serialized_any) = 0;

  /**
   * Appends a numeric value to the dynamic metadata list stored under the given namespace and key.
   * If the key does not exist, a new list is created. Returns false if the key exists but is not a
   * list, or if the metadata is not accessible.
   * @param ns The metadata namespace.
   * @param key The metadata key.
   * @param value The number to append.
   * @return true if the operation is successful, false otherwise.
   */
  virtual bool addMetadataList(std::string_view ns, std::string_view key, double value) = 0;

  /**
   * Appends a string value to the dynamic metadata list stored under the given namespace and key.
   * If the key does not exist, a new list is created. Returns false if the key exists but is not a
   * list, or if the metadata is not accessible.
   * @param ns The metadata namespace.
   * @param key The metadata key.
   * @param value The string to append.
   * @return true if the operation is successful, false otherwise.
   */
  virtual bool addMetadataList(std::string_view ns, std::string_view key,
                               std::string_view value) = 0;

  // Prevent const char* from implicitly converting to bool instead of string_view.
  bool addMetadataList(std::string_view ns, std::string_view key, const char* value) {
    return addMetadataList(ns, key, std::string_view(value));
  }

  /**
   * Appends a bool value to the dynamic metadata list stored under the given namespace and key.
   * If the key does not exist, a new list is created. Returns false if the key exists but is not a
   * list, or if the metadata is not accessible.
   * @param ns The metadata namespace.
   * @param key The metadata key.
   * @param value The bool to append.
   * @return true if the operation is successful, false otherwise.
   */
  virtual bool addMetadataList(std::string_view ns, std::string_view key, bool value) = 0;

  /**
   * Returns the number of elements in the metadata list stored under the given namespace and key.
   * Returns nullopt if the metadata is not accessible, the namespace or key does not exist, or the
   * value is not a list.
   * @param ns The metadata namespace.
   * @param key The metadata key.
   */
  virtual std::optional<size_t> getMetadataListSize(std::string_view ns, std::string_view key) = 0;

  /**
   * Returns the number element at the given index in the metadata list stored under the given
   * namespace and key. Returns nullopt if the metadata is not accessible, the namespace or key does
   * not exist, the value is not a list, the index is out of range, or the element is not a number.
   * @param ns The metadata namespace.
   * @param key The metadata key.
   * @param index The zero-based index.
   */
  virtual std::optional<double> getMetadataListNumber(std::string_view ns, std::string_view key,
                                                      size_t index) = 0;

  /**
   * Returns the string element at the given index in the metadata list stored under the given
   * namespace and key. Returns nullopt if the metadata is not accessible, the namespace or key does
   * not exist, the value is not a list, the index is out of range, or the element is not a string.
   * @param ns The metadata namespace.
   * @param key The metadata key.
   * @param index The zero-based index.
   */
  virtual std::optional<std::string_view>
  getMetadataListString(std::string_view ns, std::string_view key, size_t index) = 0;

  /**
   * Returns the bool element at the given index in the metadata list stored under the given
   * namespace and key. Returns nullopt if the metadata is not accessible, the namespace or key does
   * not exist, the value is not a list, the index is out of range, or the element is not a bool.
   * @param ns The metadata namespace.
   * @param key The metadata key.
   * @param index The zero-based index.
   */
  virtual std::optional<bool> getMetadataListBool(std::string_view ns, std::string_view key,
                                                  size_t index) = 0;

  /**
   * Retrieves the serialized filter state value of the stream.
   * @param key The filter state key.
   * @return The value, an empty string view when the value is an empty string, or std::nullopt
   * when the key is absent or does not hold a string value.
   */
  virtual std::optional<std::string_view> getFilterState(std::string_view key) = 0;

  /**
   * Sets the serialized filter state value of the stream.
   * @param key The filter state key.
   * @param value The filter state value.
   */
  virtual void setFilterState(std::string_view key, std::string_view value) = 0;

  /**
   * Sets the serialized filter state value of the stream with the given lifespan and upstream
   * sharing options.
   * @param key The filter state key.
   * @param value The filter state value.
   * @param life_span The lifespan of the filter state entry.
   * @param stream_sharing The upstream sharing option of the filter state entry.
   * @return true if the value was stored successfully.
   */
  virtual bool setFilterStateValue(std::string_view key, std::string_view value,
                                   FilterStateLifeSpan life_span,
                                   FilterStateStreamSharing stream_sharing) = 0;

  /**
   * Retrieves a string attribute value. An empty value, such as the peer certificate subject on a
   * connection whose peer sent no certificate, is not found.
   * @param id The attribute ID.
   * @return The value, or std::nullopt when the attribute is absent or empty.
   */
  virtual std::optional<std::string_view> getAttributeString(AttributeID id) = 0;

  /**
   * Retrieves a numeric attribute value.
   * @param id The attribute ID.
   * @return Pair of double and bool indicating if attribute was found.
   */
  virtual std::optional<uint64_t> getAttributeNumber(AttributeID id) = 0;

  /**
   * Retrieves a boolean attribute value.
   * @param id The attribute ID.
   * @return The bool value if found, otherwise nullopt.
   */
  virtual std::optional<bool> getAttributeBool(AttributeID id) = 0;

  /**
   * Returns a snapshot of the current stream timing information.
   */
  virtual TimingInfo getTimingInfo() = 0;

  /**
   * Sends a local response with status code, body, and detail.
   * @param status The HTTP status code.
   * @param body The response body.
   * @param detail The response detail.
   */
  virtual void sendLocalResponse(uint32_t status, std::span<const HeaderView> headers,
                                 std::string_view body, std::string_view detail) = 0;

  /**
   * Sends response headers. This is used for streaming local replies.
   * @param headers The response headers.
   * @param end_stream Indicates if this is the end of the stream.
   */
  virtual void sendResponseHeaders(std::span<const HeaderView> headers, bool end_stream) = 0;

  /**
   * Sends response data. This is used for streaming local replies.
   * @param body The response body data.
   * @param end_stream Indicates if this is the end of the stream.
   */
  virtual void sendResponseData(std::string_view body, bool end_stream) = 0;

  /**
   * Sends response trailers. This is used for streaming local replies.
   * @param trailers The response trailers.
   */
  virtual void sendResponseTrailers(std::span<const HeaderView> trailers) = 0;

  /**
   * Adds a custom flag to the current request context.
   * @param flag The custom flag to add.
   */
  virtual void addCustomFlag(std::string_view flag) = 0;

  /**
   * Continues processing the current request after a hook stopped it. A call while the request is
   * iterating, such as one from inside the request headers hook, is ignored. To resume the request
   * from inside a body or trailers hook, return a continue status from that hook instead.
   */
  virtual void continueRequest() = 0;

  /**
   * Continues processing the current response after a hook stopped it. A call while the response
   * is iterating, such as one from inside the response headers hook, is ignored. To resume the
   * response from inside a body or trailers hook, return a continue status from that hook instead.
   */
  virtual void continueResponse() = 0;

  /**
   * Sends the data to the filters after this one as request body, without Envoy's buffering. This
   * passes on body data the request body hook held by returning BodyStatus::StopNoBuffer, or gives
   * a body to a header-only request whose headers hook returned
   * `HeadersStatus::ContinueAndDontEndStream`. Trailers cannot follow injected data, so a plugin
   * that injects the end of the request stops any body or trailers the request still carries.
   *
   * Call it from outside the filter chain, such as from a scheduled callback or an HTTP callout
   * callback. Envoy drops a call from inside a request or response headers, body, trailers or
   * watermark hook of this plugin, a call before the request headers reached this plugin, a call
   * after the end of the request passed this plugin, a call that ends the request unless the
   * headers hook returned `HeadersStatus::ContinueAndDontEndStream` or the body hook held its last
   * chunk with BodyStatus::StopNoBuffer, a call after this plugin sent a local reply or its own
   * response, and a call from the local reply hook or from or after the stream complete hook. Call
   * it on the worker thread, such as from a function given to the scheduler. A plugin whose
   * trailers hook held the trailers may inject data without the end ahead of them, then continue
   * the request. Envoy does not slow injected request data down when the upstream backs up, so a
   * plugin bounds the request data it holds and injects. While the runtime guard
   * filter_manager_per_filter_buffer is off, a later filter that stopped the request headers and
   * resumes first sends the request on without the data, so a plugin that injects runs after any
   * filter that stops the request headers.
   * @param data The body data to inject. Envoy copies it before this returns.
   * @param end_stream Indicates if this data ends the request.
   * @return true if Envoy passed the data on, false if it dropped the call.
   */
  virtual bool injectRequestData(std::string_view data, bool end_stream) = 0;

  /**
   * The same as injectRequestData(), but it sends response body data to the filters after this one.
   * A plugin that sends its own response uses sendResponseData() instead.
   * @param data The body data to inject. Envoy copies it before this returns.
   * @param end_stream Indicates if this data ends the response.
   * @return true if Envoy passed the data on, false if it dropped the call.
   */
  virtual bool injectResponseData(std::string_view data, bool end_stream) = 0;

  /**
   * Clear route cache to force re-evaluation of route.
   */
  virtual void clearRouteCache() = 0;

  /**
   * Clear only the cluster selection for the current route without clearing the entire route cache.
   *
   * This is a subset of clearRouteCache(). Use this when a filter modifies headers that affect
   * cluster selection but not the route itself. This is more efficient than clearing the entire
   * route cache.
   */
  virtual void refreshRouteCluster() = 0;

  /**
   * Returns the current body buffering limit in bytes.
   * @return The buffer limit in bytes.
   */
  virtual uint64_t getBufferLimit() = 0;

  /**
   * Sets the current body buffering limit in bytes.
   * @param limit The desired buffer limit in bytes.
   */
  virtual void setBufferLimit(uint64_t limit) = 0;

  /**
   * Retrieves the serialized typed filter state value of the stream.
   * @param key The filter state key.
   * @return The typed filter state value if found, otherwise empty.
   */
  virtual std::optional<std::string_view> getFilterStateTyped(std::string_view key) = 0;

  /**
   * Sets a typed filter state value of the stream.
   * @param key The filter state key.
   * @param value The serialized typed value.
   * @return true if the value was stored successfully.
   */
  virtual bool setFilterStateTyped(std::string_view key, std::string_view value) = 0;

  /**
   * Checks whether a filter state entry with the given key exists, regardless of its type. Unlike
   * the getter methods, this does not read or serialize the stored object.
   * @param key The filter state key.
   * @return true if the key exists.
   */
  virtual bool hasFilterState(std::string_view key) = 0;

  /**
   * Returns the worker index assigned to the current filter instance.
   */
  virtual uint32_t getWorkerIndex() = 0;

  /**
   * Sets an integer socket option on the upstream or downstream connection.
   */
  virtual bool setSocketOptionInt(int64_t level, int64_t name, SocketOptionState state,
                                  SocketDirection direction, int64_t value) = 0;

  /**
   * Sets a bytes socket option on the upstream or downstream connection.
   */
  virtual bool setSocketOptionBytes(int64_t level, int64_t name, SocketOptionState state,
                                    SocketDirection direction, std::string_view value) = 0;

  /**
   * Retrieves an integer socket option from the upstream or downstream connection.
   */
  virtual std::optional<int64_t> getSocketOptionInt(int64_t level, int64_t name,
                                                    SocketOptionState state,
                                                    SocketDirection direction) = 0;

  /**
   * Retrieves a bytes socket option from the upstream or downstream connection.
   */
  virtual std::optional<std::string_view> getSocketOptionBytes(int64_t level, int64_t name,
                                                               SocketOptionState state,
                                                               SocketDirection direction) = 0;

  /**
   * Retrieves the active tracing span for the current stream. The returned span may be stored and
   * used in a later event hook on the same worker thread.
   */
  virtual std::unique_ptr<Span> getActiveSpan() = 0;

  /**
   * Retrieves the selected upstream cluster name for the current stream.
   */
  virtual std::optional<std::string_view> getClusterName() = 0;

  /**
   * Retrieves host counts for the selected upstream cluster at the given priority.
   */
  virtual std::optional<ClusterHostCounts> getClusterHostCounts(uint32_t priority) = 0;

  /**
   * Retrieves the remote address of the connected upstream socket, including the port. This can
   * differ from AttributeId::UpstreamAddress, which exposes the selected upstream host address.
   */
  virtual std::optional<std::string_view> getUpstreamRemoteAddress() = 0;

  /**
   * Retrieves the downstream socket peer address, including the port, before XFF processing.
   * Returns std::nullopt if unavailable. The buffer is valid until the current event hook returns.
   */
  virtual std::optional<std::string_view> getDownstreamDirectRemoteAddress() = 0;

  /**
   * Retrieves the upstream host addresses attempted for the current request in attempt order.
   */
  virtual std::vector<std::string_view> getUpstreamHostsAttempted() = 0;

  /**
   * Retrieves the upstream connection IDs attempted for the current request in attempt order.
   */
  virtual std::vector<uint64_t> getUpstreamConnectionIdsAttempted() = 0;

  /**
   * Sets an upstream override host for the selected cluster.
   */
  virtual bool setUpstreamOverrideHost(std::string_view host, bool strict) = 0;

  /**
   * Resets the current downstream stream with the given reason and details string.
   */
  virtual void resetStream(HttpFilterStreamResetReason reason, std::string_view details) = 0;

  /**
   * Sends GOAWAY and closes the downstream connection.
   */
  virtual void sendGoAwayAndClose(bool graceful) = 0;

  /**
   * Marks the downstream connection to be drained once the current HTTP stream completes.
   */
  virtual void drainConnectionUponCompletion() = 0;

  /**
   * Recreates the current stream, optionally with replacement headers. Returns false if the
   * recreation could not be initiated, for example when the request body has not been fully
   * received. On success the filter chain is destroyed before the current event hook returns and
   * the filter should stop iteration. The filter itself stays valid until the hook returns, and
   * the callbacks it makes after the teardown are safe and do not affect the recreated stream.
   */
  virtual bool recreateStream(std::span<const HeaderView> headers = {}) = 0;

  /**
   * Returns reference to request headers.
   * @return Reference to StreamHeaderMap containing request headers.
   */
  virtual HeaderMap& requestHeaders() = 0;

  /**
   * Returns reference to buffered request body.
   * @return Reference to BodyBuffer containing request body.
   */
  virtual BodyBuffer& bufferedRequestBody() = 0;

  /**
   * Returns reference to the latest received request body chunk.
   * NOTE: This is only valid in the onRequestBody callback, and it retrieves the latest received
   * body chunk that triggers the callback. For other callbacks or outside of the callbacks, you
   * should use bufferedRequestBody() to get the currently buffered body in the chain.
   * @return Reference to BodyBuffer containing the latest received request body chunk.
   */
  virtual BodyBuffer& receivedRequestBody() = 0;

  /**
   * Returns reference to request trailers.
   * @return Reference to StreamHeaderMap containing request trailers.
   */
  virtual HeaderMap& requestTrailers() = 0;

  /**
   * Returns reference to response headers.
   * @return Reference to StreamHeaderMap containing response headers.
   */
  virtual HeaderMap& responseHeaders() = 0;

  /**
   * Returns reference to buffered response body.
   * @return Reference to BodyBuffer containing response body.
   */
  virtual BodyBuffer& bufferedResponseBody() = 0;

  /**
   * Returns reference to the latest received response body chunk.
   * NOTE: This is only valid in the onResponseBody callback, and it retrieves the latest received
   * body chunk that triggers the callback. For other callbacks or outside of the callbacks, you
   * should use bufferedResponseBody() to get the currently buffered body in the chain.
   * @return Reference to BodyBuffer containing the latest received response body chunk.
   */
  virtual BodyBuffer& receivedResponseBody() = 0;

  /**
   * Returns true if the latest received request body is the previously buffered request body.
   * This is true when a previous filter in the chain stopped and buffered the request body, then
   * resumed, and this filter is now receiving that buffered body.
   * NOTE: This is only meaningful inside the onRequestBody callback.
   * @return true if the received request body is the previously buffered request body.
   */
  virtual bool receivedBufferedRequestBody() = 0;

  /**
   * Returns true if the latest received response body is the previously buffered response body.
   * This is true when a previous filter in the chain stopped and buffered the response body, then
   * resumed, and this filter is now receiving that buffered body.
   * NOTE: This is only meaningful inside the onResponseBody callback.
   * @return true if the received response body is the previously buffered response body.
   */
  virtual bool receivedBufferedResponseBody() = 0;

  /**
   * Returns reference to response trailers.
   * @return Reference to StreamHeaderMap containing response trailers.
   */
  virtual HeaderMap& responseTrailers() = 0;

  /**
   * Returns the most specific route configuration for the stream.
   * @return Pointer to RouteSpecificConfig, or nullptr if not available.
   */
  virtual const RouteSpecificConfig* getMostSpecificConfig() = 0;

  /**
   * Returns a scheduler for deferred task execution.
   * @return Unique pointer to Scheduler instance.
   */
  virtual std::shared_ptr<Scheduler> getScheduler() = 0;

  /**
   * Initiates an HTTP callout to a cluster with headers, body, and callback.
   * @param cluster The cluster name.
   * @param headers Span of request headers.
   * @param body The request body.
   * @param timeoutMs The timeout in milliseconds.
   * @param cb Callback invoked when the callout completes. The cb must remain valid
   * for the lifetime of the callout.
   * @return HttpCalloutInitResult and callout ID pair.
   */
  virtual std::pair<HttpCalloutInitResult, uint64_t>
  httpCallout(std::string_view cluster, std::span<const HeaderView> headers, std::string_view body,
              uint64_t timeout_ms, HttpCalloutCallback& cb) = 0;

  /**
   * Starts a new HTTP stream to an external service.
   * @param cluster The cluster name.
   * @param headers Span of request headers.
   * @param body The initial request body.
   * @param end_of_stream Whether this is the end of the stream.
   * @param timeout_ms The timeout in milliseconds.
   * @param cb Callback invoked for stream events. The cb must remain valid for the lifetime
   * of the stream.
   * @return HttpCalloutInitResult and stream ID pair.
   */
  virtual std::pair<HttpCalloutInitResult, uint64_t>
  startHttpStream(std::string_view cluster, std::span<const HeaderView> headers,
                  std::string_view body, bool end_of_stream, uint64_t timeout_ms,
                  HttpStreamCallback& cb) = 0;

  /**
   * Sends data on an existing HTTP stream. When Envoy reset the stream and did not call the reset
   * callback yet, the data is dropped, and the reset callback follows unless the filter is
   * destroyed first.
   * @param stream_id The ID of the stream.
   * @param body The body data to send.
   * @param end_of_stream Whether this is the end of the stream.
   * @return False if the stream does not exist, and true otherwise.
   */
  virtual bool sendHttpStreamData(uint64_t stream_id, std::string_view body,
                                  bool end_of_stream) = 0;

  /**
   * Sends trailers on an existing HTTP stream. When Envoy reset the stream and did not call the
   * reset callback yet, the trailers are dropped, and the reset callback follows unless the filter
   * is destroyed first.
   * @param stream_id The ID of the stream.
   * @param trailers The trailers to send.
   * @return False if the stream does not exist, and true otherwise.
   */
  virtual bool sendHttpStreamTrailers(uint64_t stream_id, std::span<const HeaderView> trailers) = 0;

  /**
   * Resets an existing HTTP stream.
   * @param stream_id The ID of the stream.
   */
  virtual void resetHttpStream(uint64_t stream_id) = 0;

  /**
   * Sets the downstream watermark callbacks for the stream.
   * @param callbacks The downstream watermark callbacks.
   */
  virtual void setDownstreamWatermarkCallbacks(DownstreamWatermarkCallbacks& callbacks) = 0;

  /**
   * Unsets the downstream watermark callbacks for the stream.
   */
  virtual void clearDownstreamWatermarkCallbacks() = 0;

  /**
   * Records a histogram value with optional tags.
   * @param id The metric ID.
   * @param value The value to record.
   * @param tags_values Optional span of tag values.
   * @return MetricsResult indicating success or failure.
   */
  virtual MetricsResult recordHistogramValue(MetricID id, uint64_t value,
                                             std::span<const BufferView> tags_values = {}) = 0;

  /**
   * Sets a gauge value with optional tags.
   * @param id The metric ID.
   * @param value The gauge value.
   * @param tags_values Optional span of tag values.
   * @return MetricsResult indicating success or failure.
   */
  virtual MetricsResult setGaugeValue(MetricID id, uint64_t value,
                                      std::span<const BufferView> tags_values = {}) = 0;

  /**
   * Increments a gauge value with optional tags.
   * @param id The metric ID.
   * @param value The increment amount.
   * @param tags_values Optional span of tag values.
   * @return MetricsResult indicating success or failure.
   */
  virtual MetricsResult incrementGaugeValue(MetricID id, uint64_t value,
                                            std::span<const BufferView> tags_values = {}) = 0;

  /**
   * Decrements a gauge value with optional tags.
   * @param id The metric ID.
   * @param value The decrement amount.
   * @param tags_values Optional span of tag values.
   * @return MetricsResult indicating success or failure.
   */
  virtual MetricsResult decrementGaugeValue(MetricID id, uint64_t value,
                                            std::span<const BufferView> tags_values = {}) = 0;

  /**
   * Increments a counter value with optional tags.
   * @param id The metric ID.
   * @param value The increment amount.
   * @param tags_values Optional span of tag values.
   * @return MetricsResult indicating success or failure.
   */
  virtual MetricsResult incrementCounterValue(MetricID id, uint64_t value,
                                              std::span<const BufferView> tags_values = {}) = 0;

  /**
   * Returns the current value of a generic secret subscribed to by the filter config via
   * HttpFilterConfigHandle::subscribeGenericSecret. An empty value means the secret has been
   * subscribed to but not yet delivered by the SDS server, which is distinct from an absent
   * optional.
   *
   * The returned view aliases Envoy memory and must not be retained across events: a secret
   * rotation replaces the value in between events on this worker thread. Copy it if it needs to
   * outlive the current callback.
   *
   * @param id The secret ID returned by subscribeGenericSecret.
   * @return The current value, or std::nullopt if the id does not correspond to a subscribed
   * secret.
   */
  virtual std::optional<std::string_view> getGenericSecret(GenericSecretID id) = 0;

  /**
   * Checks if logging is enabled for the given log level.
   * @param level The log level to check.
   * @return True if logging is enabled, false otherwise.
   */
  virtual bool logEnabled(LogLevel level) = 0;

  /**
   * Logs a message at the specified log level.
   * @param level The log level.
   * @param message The message to log.
   * @param location The source location of the log statement, defaulted to the caller.
   */
  virtual void log(LogLevel level, std::string_view message,
                   std::source_location location = std::source_location::current()) = 0;
};

class HttpFilterConfigHandle : public CommonHandle {
public:
  ~HttpFilterConfigHandle() override;

  /**
   * Defines a histogram metric with a name and optional tag keys.
   * @param name The metric name.
   * @param tags_keys Optional span of tag keys.
   * @return Pair of MetricID and MetricsResult indicating success or failure.
   */
  virtual std::pair<MetricID, MetricsResult>
  defineHistogram(std::string_view name, std::span<const BufferView> tags_keys = {}) = 0;

  /**
   * Defines a gauge metric with a name and optional tag keys.
   * @param name The metric name.
   * @param tags_keys Optional span of tag keys.
   * @return Pair of MetricID and MetricsResult indicating success or failure.
   */
  virtual std::pair<MetricID, MetricsResult>
  defineGauge(std::string_view name, std::span<const BufferView> tags_keys = {}) = 0;

  /**
   * Defines a counter metric with a name and optional tag keys.
   * @param name The metric name.
   * @param tags_keys Optional span of tag keys.
   * @return Pair of MetricID and MetricsResult indicating success or failure.
   */
  virtual std::pair<MetricID, MetricsResult>
  defineCounter(std::string_view name, std::span<const BufferView> tags_keys = {}) = 0;

  /**
   * Records a histogram value with optional tags. Unlike HttpFilterHandle::recordHistogramValue,
   * this does not require a per-stream filter and can be called outside of the request lifecycle,
   * for example from a scheduled background task.
   * @param id The metric ID.
   * @param value The value to record.
   * @param tags_values Optional span of tag values.
   * @return MetricsResult indicating success or failure.
   */
  virtual MetricsResult recordHistogramValue(MetricID id, uint64_t value,
                                             std::span<const BufferView> tags_values = {}) = 0;

  /**
   * Sets a gauge value with optional tags. Unlike HttpFilterHandle::setGaugeValue, this does not
   * require a per-stream filter and can be called outside of the request lifecycle, for example
   * from a scheduled background task.
   * @param id The metric ID.
   * @param value The gauge value.
   * @param tags_values Optional span of tag values.
   * @return MetricsResult indicating success or failure.
   */
  virtual MetricsResult setGaugeValue(MetricID id, uint64_t value,
                                      std::span<const BufferView> tags_values = {}) = 0;

  /**
   * Increments a gauge value with optional tags. Unlike HttpFilterHandle::incrementGaugeValue, this
   * does not require a per-stream filter and can be called outside of the request lifecycle, for
   * example from a scheduled background task.
   * @param id The metric ID.
   * @param value The increment amount.
   * @param tags_values Optional span of tag values.
   * @return MetricsResult indicating success or failure.
   */
  virtual MetricsResult incrementGaugeValue(MetricID id, uint64_t value,
                                            std::span<const BufferView> tags_values = {}) = 0;

  /**
   * Decrements a gauge value with optional tags. Unlike HttpFilterHandle::decrementGaugeValue, this
   * does not require a per-stream filter and can be called outside of the request lifecycle, for
   * example from a scheduled background task.
   * @param id The metric ID.
   * @param value The decrement amount.
   * @param tags_values Optional span of tag values.
   * @return MetricsResult indicating success or failure.
   */
  virtual MetricsResult decrementGaugeValue(MetricID id, uint64_t value,
                                            std::span<const BufferView> tags_values = {}) = 0;

  /**
   * Increments a counter value with optional tags. Unlike HttpFilterHandle::incrementCounterValue,
   * this does not require a per-stream filter and can be called outside of the request lifecycle,
   * for example from a scheduled background task.
   * @param id The metric ID.
   * @param value The increment amount.
   * @param tags_values Optional span of tag values.
   * @return MetricsResult indicating success or failure.
   */
  virtual MetricsResult incrementCounterValue(MetricID id, uint64_t value,
                                              std::span<const BufferView> tags_values = {}) = 0;

  /**
   * Subscribes to a generic secret so that its value can later be read via getGenericSecret, either
   * here or on HttpFilterHandle.
   *
   * This can only be called while the filter config is being created, i.e. from
   * HttpFilterConfigFactory::onConfigNew.
   *
   * @param name The name of the secret: for a static secret the name in the bootstrap
   * configuration, and for a dynamic secret the resource name requested from the SDS server.
   * @param sds_config_source The JSON serialized ``envoy.config.core.v3.ConfigSource`` describing
   * where to fetch the secret from, so that the value is updated whenever the SDS server pushes a
   * new version. Pass an empty string to look the name up among the statically configured secrets
   * instead.
   * @return The secret ID, or std::nullopt if the secret cannot be subscribed to, for example when
   * the static secret does not exist or sds_config_source is not a valid ConfigSource.
   */
  virtual std::optional<GenericSecretID>
  subscribeGenericSecret(std::string_view name, std::string_view sds_config_source = {}) = 0;

  /**
   * Returns the current value of a previously subscribed generic secret. An empty value means the
   * secret has been subscribed to but not yet delivered by the SDS server, which is distinct from
   * an absent optional.
   *
   * Unlike HttpFilterHandle::getGenericSecret, this does not require a per-stream filter and can be
   * called outside of the request lifecycle, for example from a scheduled background task.
   *
   * The returned view aliases Envoy memory and must not be retained across events. Copy it if it
   * needs to outlive the current callback.
   *
   * @param id The secret ID returned by subscribeGenericSecret.
   * @return The current value, or std::nullopt if the id does not correspond to a subscribed
   * secret.
   */
  virtual std::optional<std::string_view> getGenericSecret(GenericSecretID id) = 0;

  /**
   * Returns a load shed point of the overload manager by name, to shed load at the module's own
   * point of the request processing.
   * @param name The name of the load shed point.
   * @return The load shed point, or nullptr if the overload manager has no load shed point with the
   * name, the filter is an upstream filter, or the listener of its filter chain bypasses the
   * overload manager. Filters that the route configuration creates, such as those of a per-route
   * filter chain, and filters of a filter chain that FCDS delivers do not see the bypass and get
   * the load shed point.
   */
  virtual std::unique_ptr<LoadShedPoint> getLoadShedPoint(std::string_view name) = 0;

  /**
   * Checks if logging is enabled for the given log level.
   * @param level The log level to check.
   * @return True if logging is enabled, false otherwise.
   */
  virtual bool logEnabled(LogLevel level) = 0;

  /**
   * Logs a message at the specified log level.
   * @param level The log level.
   * @param message The message to log.
   * @param location The source location of the log statement, defaulted to the caller.
   */
  virtual void log(LogLevel level, std::string_view message,
                   std::source_location location = std::source_location::current()) = 0;

  /**
   * Initiates a one-shot HTTP callout to a cluster. The response will be delivered via
   * HttpFilterConfigFactory::onHttpCalloutDone.
   * @param cluster The cluster name.
   * @param headers The request headers. Must include :method, :path, and host headers.
   * @param body The request body.
   * @param timeout_ms The timeout in milliseconds.
   * @param cb The callback to invoke when the callout completes.
   * @return HttpCalloutInitResult and callout ID pair.
   */
  virtual std::pair<HttpCalloutInitResult, uint64_t>
  httpCallout(std::string_view cluster, std::span<const HeaderView> headers, std::string_view body,
              uint64_t timeout_ms, HttpCalloutCallback& cb) = 0;

  /**
   * Starts a streamable HTTP callout to a cluster. Stream events will be delivered via
   * HttpFilterConfigFactory::onHttpStream* methods.
   * @param cluster The cluster name.
   * @param headers The request headers. Must include :method, :path, and host headers.
   * @param body The initial request body (may be empty).
   * @param end_of_stream If true, the stream ends after sending the initial headers/body.
   * @param timeout_ms The timeout in milliseconds (0 for no timeout).
   * @param cb The callback to invoke for stream events.
   * @return HttpCalloutInitResult and stream ID pair.
   */
  virtual std::pair<HttpCalloutInitResult, uint64_t>
  startHttpStream(std::string_view cluster, std::span<const HeaderView> headers,
                  std::string_view body, bool end_of_stream, uint64_t timeout_ms,
                  HttpStreamCallback& cb) = 0;

  /**
   * Sends data on an active stream started via startHttpStream. When Envoy reset the stream and
   * did not call the reset callback yet, the data is dropped, and the reset callback follows unless
   * the configuration is destroyed first.
   * @param stream_id The stream handle returned from startHttpStream.
   * @param body The data to send.
   * @param end_of_stream If true, this is the last data chunk.
   * @return False if the stream is not found, and true otherwise.
   */
  virtual bool sendHttpStreamData(uint64_t stream_id, std::string_view body,
                                  bool end_of_stream) = 0;

  /**
   * Sends trailers on an active stream, implicitly ending the stream. When Envoy reset the stream
   * and did not call the reset callback yet, the trailers are dropped, and the reset callback
   * follows unless the configuration is destroyed first.
   * @param stream_id The stream handle returned from startHttpStream.
   * @param trailers The trailers to send.
   * @return False if the stream is not found, and true otherwise.
   */
  virtual bool sendHttpStreamTrailers(uint64_t stream_id, std::span<const HeaderView> trailers) = 0;

  /**
   * Resets an active stream started via startHttpStream.
   * @param stream_id The stream handle returned from startHttpStream.
   */
  virtual void resetHttpStream(uint64_t stream_id) = 0;

  /**
   * Returns a scheduler for deferred task execution. This can only be called on config loading
   * event and then the returned Scheduler can be used in other threads.
   * @return Unique pointer to Scheduler instance.
   */
  virtual std::shared_ptr<Scheduler> getScheduler() = 0;
};

/**
 * Interface definitions that plugin developers to implement
 */
enum class HeadersStatus : uint32_t {
  Continue = 0,
  Stop = 1,
  // Passes headers that end the stream on without the end of the stream, so a filter can give a
  // header-only request or response a body. Return it only when end_of_stream is true, since a
  // debug build of Envoy asserts otherwise. The filter then ends the stream itself with
  // injectRequestData or injectResponseData from outside its hooks, such as from a function it
  // schedules with getScheduler, and the stream waits until it does or until a timeout, such as
  // the stream idle timeout, ends it.
  ContinueAndDontEndStream = 2,
  StopAllAndBuffer = 3,
  StopAllAndWatermark = 4,
};

enum class BodyStatus : uint32_t {
  Continue = 0,
  StopAndBuffer = 1,
  StopAndWatermark = 2,
  StopNoBuffer = 3,
};

enum class TrailersStatus : uint32_t {
  Continue = 0,
  Stop = 1,
};

enum class LocalReplyStatus : uint32_t {
  Continue = 0,
  ContinueAndResetStream = 1,
};

/**
 * An HTTP filter instance, created for each stream. When a request, response or asynchronous hook
 * throws, the SDK logs the exception and ends the stream, with a 500 from a request hook unless the
 * filter sent its own local reply, and a reset otherwise. It never calls the filter again apart
 * from onDestroy, so a resource that onStreamComplete or a callout callback releases is released in
 * onDestroy or the destructor instead, which always run. An exception from a watermark or the local
 * reply hook is only logged.
 */
class HttpFilter {
public:
  virtual ~HttpFilter();

  /**
   * Processes request headers. Returns status indicating how to proceed.
   * @param headers The request headers.
   * @param end_stream Indicates if this is the end of the stream.
   * @return HeadersStatus indicating how to proceed.
   */
  virtual HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) = 0;

  /**
   * Processes request body. Returns status indicating how to proceed.
   * @param body The request body buffer.
   * @param end_stream Indicates if this is the end of the stream.
   * @return BodyStatus indicating how to proceed.
   */
  virtual BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) = 0;

  /**
   * Processes request trailers. Returns status indicating how to proceed.
   * @param trailers The request trailers.
   * @return TrailersStatus indicating how to proceed.
   */
  virtual TrailersStatus onRequestTrailers(HeaderMap& trailers) = 0;

  /**
   * Processes response headers. Returns status indicating how to proceed.
   * @param headers The response headers.
   * @param end_stream Indicates if this is the end of the stream.
   * @return HeadersStatus indicating how to proceed.
   */
  virtual HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) = 0;

  /**
   * Processes response body. Returns status indicating how to proceed.
   * @param body The response body buffer.
   * @param end_stream Indicates if this is the end of the stream.
   * @return BodyStatus indicating how to proceed.
   */
  virtual BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) = 0;

  /**
   * Processes response trailers. Returns status indicating how to proceed.
   * @param trailers The response trailers.
   * @return TrailersStatus indicating how to proceed.
   */
  virtual TrailersStatus onResponseTrailers(HeaderMap& trailers) = 0;

  /**
   * Called when the stream processing is complete and before access logs are flushed.
   * This is a good place to do any final processing or cleanup before the request is fully
   * completed. It is not called after another hook of the filter threw.
   */
  virtual void onStreamComplete() = 0;

  /**
   * Called when the HTTP filter instance is being destroyed. This is called
   * after onStreamComplete and access logs are flushed. This is a good place to release
   * any per-stream resources.
   */
  virtual void onDestroy() = 0;

  /**
   * Called when a local reply is being sent on the stream.
   * @param response_code The HTTP response code for the local reply.
   * @param details The response code details string.
   * @param reset_imminent Whether the stream will be reset instead of sending the local reply.
   * @return LocalReplyStatus indicating how local reply processing should continue.
   */
  virtual LocalReplyStatus onLocalReply(uint32_t response_code, std::string_view details,
                                        bool reset_imminent) {
    return LocalReplyStatus::Continue;
  }
};

class HttpFilterFactory {
public:
  /**
   * Envoy destroys the factory on the main thread.
   */
  virtual ~HttpFilterFactory();

  /**
   * Creates a StreamPlugin instance for a given stream handle.
   * @param handle The stream plugin handle.
   * @return Unique pointer to a new StreamPlugin instance.
   */
  virtual std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) = 0;
};

class HttpFilterConfigFactory {
public:
  virtual ~HttpFilterConfigFactory();

  /**
   * Creates a HttpFilterFactory from configuration data.
   * @param handle The stream config handle.
   * @param config_view The unparsed configuration string.
   * @return Unique pointer to a new HttpFilterFactory instance.
   */
  virtual std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                                    std::string_view config_view) = 0;

  /**
   * Creates route-specific configuration from unparsed config data.
   * @param handle The stream config handle.
   * @param config_view The unparsed configuration string.
   * @return Unique pointer to a new RouteSpecificConfig instance.
   */
  virtual std::unique_ptr<RouteSpecificConfig>
  createPerRoute([[maybe_unused]] std::string_view config_view) {
    return nullptr;
  }
};

using HttpFilterConfigFactoryPtr = std::unique_ptr<HttpFilterConfigFactory>;

namespace Utility {

/**
 * Reads the whole request body by combining the buffered body and the latest received body.
 * This will copy all request body content into a module owned string.
 *
 * This should only be called after we see the end of the request, which means the end_of_stream
 * flag is true in the onRequestBody callback or we are in the onRequestTrailers callback.
 * @param handle The HTTP filter handle.
 * @return The combined request body as a string.
 */
std::string readWholeRequestBody(HttpFilterHandle& handle);

/**
 * Reads the whole response body by combining the buffered body and the latest received body.
 * This will copy all response body content into a module owned string.
 *
 * This should only be called after we see the end of the response, which means the end_of_stream
 * flag is true in the onResponseBody callback or we are in the onResponseTrailers callback.
 * @param handle The HTTP filter handle.
 * @return The combined response body as a string.
 */
std::string readWholeResponseBody(HttpFilterHandle& handle);

/**
 * Returns whether a name is a header name that Envoy accepts: a non-empty HTTP token, optionally
 * prefixed with ':' for a pseudo-header. Upper case letters are allowed.
 *
 * Envoy does not check the header names that a module passes unless a callback's documentation
 * says it does, so a module that builds a name from request data or other untrusted input should
 * check it with this first. This checks syntax only: a pseudo-header such as ":authority", or
 * "host" or "content-length", passes, so such a name may still need an allowlist.
 * @param name The header name.
 * @return Whether Envoy accepts the name.
 */
bool isValidHeaderName(std::string_view name);

/**
 * Returns whether a value is a header value that Envoy accepts: one without a control character
 * other than horizontal tab. Bytes above 0x7f are allowed. An empty value passes, though the HTTP
 * filter's HeaderMap::set() removes the header for one and its HeaderMap::add() rejects it.
 *
 * Envoy does not check the header values that a module passes unless a callback's documentation
 * says it does. A CR or LF in a value can end the header and start another on an HTTP/1
 * connection, so a module that copies request data or other untrusted input into a header should
 * check it with this first.
 * @param value The header value.
 * @return Whether Envoy accepts the value.
 */
bool isValidHeaderValue(std::string_view value);

} // namespace Utility

class HttpFilterConfigFactoryRegistry {
public:
  static const std::map<std::string_view, HttpFilterConfigFactoryPtr>& getRegistry();

private:
  static std::map<std::string_view, HttpFilterConfigFactoryPtr>& getMutableRegistry();
  friend class HttpFilterConfigFactoryRegister;
};

class HttpFilterConfigFactoryRegister {
public:
  HttpFilterConfigFactoryRegister(std::string_view name, HttpFilterConfigFactoryPtr factory);
  ~HttpFilterConfigFactoryRegister();

private:
  const std::string name_;
};

// Macro to register a HttpFilterConfigFactory
#define REGISTER_HTTP_FILTER_CONFIG_FACTORY(FACTORY_CLASS, NAME)                                   \
  static Envoy::DynamicModules::HttpFilterConfigFactoryRegister                                    \
      HttpFilterConfigFactoryRegister_##FACTORY_CLASS##_register_NAME(                             \
          NAME,                                                                                    \
          std::unique_ptr<Envoy::DynamicModules::HttpFilterConfigFactory>(new FACTORY_CLASS()));

// Macro to log messages
#define DYM_LOG(HANDLE, LEVEL, FORMAT_STRING, ...)                                                 \
  do {                                                                                             \
    if (HANDLE.logEnabled(LEVEL)) {                                                                \
      HANDLE.log(LEVEL, std::format(FORMAT_STRING, ##__VA_ARGS__),                                 \
                 std::source_location::current());                                                 \
    }                                                                                              \
  } while (0)

} // namespace DynamicModules
} // namespace Envoy
