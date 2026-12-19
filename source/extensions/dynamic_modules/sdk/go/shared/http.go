//go:generate mockgen -source=http.go -destination=mocks/mock_http.go -package=mocks -aux_files=github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/shared=common.go
package shared

// HTTP filter SDK surface for dynamic modules — handle, buffer, header, span, and watermark
// types used by the user-facing interfaces in http_api.go.
//
// Cross-surface primitives (UnsafeEnvoyBuffer, LogLevel, MetricID, AttributeID, Scheduler,
// HttpCalloutInitResult/Result/Callback, HttpStreamCallback/ResetReason, SocketOption*,
// ClusterHostCounts, TimingInfo, HttpHeaderType) live in types.go.

// BodyBuffer is an interface that provides access to the request and response body.
// This should be implemented by the SDK or runtime.
type BodyBuffer interface {
	// GetChunks retrieves the body content as a list of UnsafeEnvoyBuffer chunks.
	// NOTE: The memory of underlying data may not be managed by Go GC. So you should
	// copy the data if you need to keep it and use it later.
	GetChunks() []UnsafeEnvoyBuffer

	// GetSize retrieves the total size of the body buffer.
	GetSize() uint64

	// Drain removes the specified number of bytes from the beginning of the body buffer.
	Drain(numBytes uint64)

	// Append adds the specified bytes to the end of the body buffer.
	Append(data []byte)
}

// HeaderMap is an interface that provides access to the request and response headers.
// This should be implemented by the SDK or runtime.
//
// Envoy does not check the names and values given to Set and Add. Check any that come from
// request data or other untrusted input with IsValidHeaderName and IsValidHeaderValue first.
type HeaderMap interface {
	// Get retrieves the header values for a given key. If the key does not exist,
	// nil will be returned.
	// NOTE: The memory of underlying data may not be managed by Go GC. So you should
	// copy the data if you need to keep it and use it later.
	Get(key string) []UnsafeEnvoyBuffer

	// GetOne retrieves a single header value for a given key.
	// If there are multiple values for the key, the first one will be returned.
	// If the key does not exist, an empty UnsafeEnvoyBuffer will be returned.
	// NOTE: The memory of underlying data may not be managed by Go GC. So you should
	// copy the data if you need to keep it and use it later.
	GetOne(key string) UnsafeEnvoyBuffer

	// GetAll retrieves all header values. You should not mutate the returned slice
	// directly.
	// NOTE: The memory of underlying data may not be managed by Go GC. So you should
	// copy the data if you need to keep it and use it later.
	GetAll() [][2]UnsafeEnvoyBuffer

	// Set sets the header value for a given key.
	Set(key string, value string)

	// Add adds a single header value for a given key.
	Add(key string, value string)

	// Remove removes the header values for a given key.
	Remove(key string)
}

// MetadataSourceType identifies which metadata source to read from. Corresponds to
// envoy_dynamic_module_type_metadata_source.
type MetadataSourceType uint32

const (
	MetadataSourceTypeDynamic MetadataSourceType = iota
	MetadataSourceTypeRoute
	MetadataSourceTypeCluster
	MetadataSourceTypeHost
	MetadataSourceTypeHostLocality
)

// DownstreamWatermarkCallbacks is the callback interface invoked when the downstream connection
// crosses the configured write-buffer high/low watermark.
type DownstreamWatermarkCallbacks interface {
	OnAboveWriteBufferHighWatermark()
	OnBelowWriteBufferLowWatermark()
}

// HttpFilterStreamResetReason is the reason for resetting the main HTTP stream via
// HttpFilterHandle.ResetStream. This corresponds to envoy_dynamic_module_type_http_filter_stream_reset_reason
// in the dynamic module ABI.
type HttpFilterStreamResetReason uint32

const (
	// HttpFilterStreamResetReasonLocalReset indicates a local codec level reset was sent on the stream.
	HttpFilterStreamResetReasonLocalReset HttpFilterStreamResetReason = iota
	// HttpFilterStreamResetReasonLocalRefusedStreamReset indicates a local codec level refused stream
	// reset was sent on the stream (allowing for retry).
	HttpFilterStreamResetReasonLocalRefusedStreamReset
)

// FilterStateLifeSpan specifies the lifespan of a filter state entry. Corresponds to
// envoy_dynamic_module_type_filter_state_life_span.
type FilterStateLifeSpan uint32

const (
	FilterStateLifeSpanFilterChain FilterStateLifeSpan = iota
	FilterStateLifeSpanRequest
	FilterStateLifeSpanConnection
)

// FilterStateStreamSharing specifies the upstream connection sharing option of a filter state
// entry. Corresponds to envoy_dynamic_module_type_filter_state_stream_sharing.
type FilterStateStreamSharing uint32

const (
	FilterStateStreamSharingNone FilterStateStreamSharing = iota
	FilterStateStreamSharingSharedWithUpstreamConnection
	FilterStateStreamSharingSharedWithUpstreamConnectionOnce
)

// FilterStateObjectDestroyer is optionally implemented by values passed to SetFilterStateObject.
// OnFilterStateObjectDestroy is called once when Envoy destroys the filter state entry.
type FilterStateObjectDestroyer interface {
	OnFilterStateObjectDestroy()
}

// Span is a tracing span associated with the current HTTP stream. It is owned by Envoy and is
// valid for the lifetime of the HTTP stream. Modules MUST NOT call Finish on the active span
// because it is managed by Envoy. Use SpawnChild to create child spans whose lifetime the module
// owns. A span may be stored and used in a later event hook on the same worker thread. Do not use
// a span after the stream has ended or move it to another goroutine.
type Span interface {
	// SetTag sets a key/value tag on the span.
	SetTag(key, value string)

	// SetTags sets multiple key/value tags on the span.
	SetTags(tags [][2]string)

	// SetOperation sets the operation name on the span.
	SetOperation(operation string)

	// Log records an event on the span with the current timestamp.
	Log(event string)

	// SetSampled overrides the sampling decision for the span. If sampled is false, this span and
	// any subsequent child spans will not be reported to the tracing system.
	SetSampled(sampled bool)

	// GetBaggage retrieves a baggage value from the span. Returns the value and true if the key
	// was found, otherwise an empty buffer and false.
	// NOTE: The memory of the underlying data may not be managed by Go GC. Copy the data if you
	// need to keep it past the current callback.
	GetBaggage(key string) (UnsafeEnvoyBuffer, bool)

	// SetBaggage sets a baggage value on the span. All subsequent child spans will have access to
	// this baggage.
	SetBaggage(key, value string)

	// GetTraceID retrieves the trace ID from the span. Returns the value and true if available,
	// otherwise an empty buffer and false.
	// NOTE: The memory of the underlying data may not be managed by Go GC. Copy the data if you
	// need to keep it past the current callback.
	GetTraceID() (UnsafeEnvoyBuffer, bool)

	// GetSpanID retrieves the span ID from the span. Returns the value and true if available,
	// otherwise an empty buffer and false.
	// NOTE: The memory of the underlying data may not be managed by Go GC. Copy the data if you
	// need to keep it past the current callback.
	GetSpanID() (UnsafeEnvoyBuffer, bool)

	// IsSampled returns whether the span is sampled.
	IsSampled() bool

	// SpawnChild creates a child span with the given operation name. The returned ChildSpan must
	// be finished by calling its Finish method when the module is done with it. Returns nil if
	// the child span could not be created.
	SpawnChild(operationName string) ChildSpan
}

// ChildSpan is a tracing span owned by the module. It must be finished by calling Finish when
// the module is done with it. A child span may be stored and finished in a later event hook on the
// same worker thread, for example to cover off-thread work that resumes in a scheduled callback.
type ChildSpan interface {
	Span

	// Finish finishes and releases this span. After calling this method, the span is no longer
	// valid and must not be used. Calling Finish more than once is a no-op.
	Finish()
}

// HttpFilterHandle is the interface that provides access to the plugin's context and configuration.
// This should be implemented by the SDK or runtime.
//
// Envoy does not check the header names and values given to local replies, callouts and streams.
// Check any that come from request data or other untrusted input with IsValidHeaderName and
// IsValidHeaderValue first.
type HttpFilterHandle interface {
	// GetMetadataString retrieves the dynamic metadata string value of the stream.
	// Returns metadata value if found, otherwise an empty UnsafeEnvoyBuffer.
	GetMetadataString(source MetadataSourceType, metadataNamespace, key string) (UnsafeEnvoyBuffer, bool)

	// GetMetadataNumber retrieves the dynamic metadata number value of the stream.
	// Returns metadata value if found, otherwise nil.
	GetMetadataNumber(source MetadataSourceType, metadataNamespace, key string) (float64, bool)

	// GetMetadataBool retrieves the dynamic metadata bool value of the stream.
	// Returns metadata value and true if found, otherwise false.
	GetMetadataBool(source MetadataSourceType, metadataNamespace, key string) (bool, bool)

	// SetMetadata sets the dynamic metadata value of the stream.
	SetMetadata(metadataNamespace, key string, value any)

	// SetMetadataStruct sets an entire dynamic metadata namespace from a serialized
	// google.protobuf.Struct. The struct is merged into the namespace and existing entries with the
	// same key are overwritten. A buffer that does not parse as a google.protobuf.Struct is a no-op.
	SetMetadataStruct(metadataNamespace string, serializedStruct []byte)

	// SetTypedMetadata sets an entire typed dynamic metadata namespace from a serialized
	// google.protobuf.Any. The Any is merged into the namespace's typed_filter_metadata entry,
	// preserving the exact message type via the Any type_url. A buffer that does not parse as a
	// google.protobuf.Any is a no-op.
	SetTypedMetadata(metadataNamespace string, serializedAny []byte)

	// GetTypedMetadata retrieves the type URL and serialized message payload from typed metadata.
	// The returned buffers are owned by Envoy and are valid until the end of the current event hook
	// unless a setter modifies the metadata. Empty fields are valid results.
	GetTypedMetadata(source MetadataSourceType, metadataNamespace string) (typeURL, value UnsafeEnvoyBuffer, found bool)

	// GetMetadataKeys retrieves all keys in the given metadata namespace.
	// Returns list of keys in the namespace, or nil if the namespace does not exist.
	// NOTE: The memory of underlying data may not be managed by Go GC. So you should
	// copy the data if you need to keep it and use it later.
	GetMetadataKeys(source MetadataSourceType, metadataNamespace string) []UnsafeEnvoyBuffer

	// GetMetadataNamespaces retrieves all namespace names in the metadata.
	// Returns list of namespace names, or nil if no namespaces exist.
	// NOTE: The memory of underlying data may not be managed by Go GC. So you should
	// copy the data if you need to keep it and use it later.
	GetMetadataNamespaces(source MetadataSourceType) []UnsafeEnvoyBuffer

	// AddMetadataListNumber appends a number value to the dynamic metadata list stored under the
	// given namespace and key. If the key does not exist, a new list is created. Returns false if
	// the key exists but is not a list, or if the metadata is not accessible.
	AddMetadataListNumber(metadataNamespace, key string, value float64) bool

	// AddMetadataListString appends a string value to the dynamic metadata list stored under the
	// given namespace and key. If the key does not exist, a new list is created. Returns false if
	// the key exists but is not a list, or if the metadata is not accessible.
	AddMetadataListString(metadataNamespace, key string, value string) bool

	// AddMetadataListBool appends a bool value to the dynamic metadata list stored under the
	// given namespace and key. If the key does not exist, a new list is created. Returns false if
	// the key exists but is not a list, or if the metadata is not accessible.
	AddMetadataListBool(metadataNamespace, key string, value bool) bool

	// GetMetadataListSize returns the number of elements in the metadata list stored under the
	// given namespace and key. Returns (0, false) if the metadata is not accessible, the namespace
	// or key does not exist, or the value is not a list.
	GetMetadataListSize(source MetadataSourceType, metadataNamespace, key string) (int, bool)

	// GetMetadataListNumber returns the number element at the given index in the metadata list
	// stored under the given namespace and key. Returns (0, false) if the metadata is not
	// accessible, the namespace or key does not exist, the value is not a list, the index is out
	// of range, or the element is not a number.
	GetMetadataListNumber(source MetadataSourceType, metadataNamespace, key string, index int) (float64, bool)

	// GetMetadataListString returns the string element at the given index in the metadata list
	// stored under the given namespace and key. Returns an empty buffer and false if the metadata is
	// not accessible, the namespace or key does not exist, the value is not a list, the index is
	// out of range, or the element is not a string.
	// NOTE: The memory of underlying data may not be managed by Go GC. So you should
	// copy the data if you need to keep it and use it later.
	GetMetadataListString(source MetadataSourceType, metadataNamespace, key string, index int) (UnsafeEnvoyBuffer, bool)

	// GetMetadataListBool returns the bool element at the given index in the metadata list stored
	// under the given namespace and key. Returns (false, false) if the metadata is not accessible,
	// the namespace or key does not exist, the value is not a list, the index is out of range, or
	// the element is not a bool.
	GetMetadataListBool(source MetadataSourceType, metadataNamespace, key string, index int) (bool, bool)

	// GetFilterState retrieves the serialized filter state value of the stream.
	// Returns filter state value if found, otherwise an empty UnsafeEnvoyBuffer.
	// NOTE: The memory of underlying data may not be managed by Go GC. So you should
	// copy the data if you need to keep it and use it later.
	GetFilterState(key string) (UnsafeEnvoyBuffer, bool)

	// SetFilterState sets the serialized filter state value of the stream.
	SetFilterState(key string, value []byte)

	// SetFilterStateValue sets the serialized filter state value of the stream with the given
	// lifespan and upstream connection sharing options.
	SetFilterStateValue(key string, value []byte, lifeSpan FilterStateLifeSpan, streamSharing FilterStateStreamSharing) bool

	// SetFilterStateTyped sets the typed filter state value stored under the given key. The key
	// MUST match a registered ObjectFactory; the bytes are passed to createFromBytes on that
	// factory. This is the form required for interop with built-in Envoy filters that read filter
	// state as typed objects (e.g., tcp_proxy reading PerConnectionCluster).
	// Returns true on success, or false if no factory is registered for the key, the factory
	// failed to create the object, or the key is read-only.
	SetFilterStateTyped(key string, value []byte) bool

	// GetAttributeString retrieves the string attribute value of the stream.
	// Returns attribute value if found, otherwise an empty UnsafeEnvoyBuffer.
	// NOTE: The memory of underlying data may not be managed by Go GC. So you should
	// copy the data if you need to keep it and use it later.
	GetAttributeString(attributeID AttributeID) (UnsafeEnvoyBuffer, bool)

	// GetAttributeNumber retrieves the float attribute value of the stream.
	// Returns attribute value if found, otherwise (0, false).
	GetAttributeNumber(attributeID AttributeID) (float64, bool)

	// GetAttributeBool retrieves the bool attribute value of the stream.
	// Returns attribute value and true if found, otherwise false.
	GetAttributeBool(attributeID AttributeID) (bool, bool)

	// GetTimingInfo returns a snapshot of the current stream timing information.
	GetTimingInfo() TimingInfo

	// GetFilterStateTyped retrieves the serialized bytes of a typed filter state object stored
	// under the given key. Unlike GetFilterState, this calls serializeAsString on the registered
	// typed object, so it works for any filter state object type (not just StringAccessor).
	// Returns serialized value if found, otherwise an empty UnsafeEnvoyBuffer and false.
	// NOTE: The memory of the underlying data may not be managed by Go GC. Copy the data if you
	// need to keep it past the current callback.
	GetFilterStateTyped(key string) (UnsafeEnvoyBuffer, bool)

	// GetFilterStateFieldString reads a string field without serializing the stream filter state
	// object. It returns false if the field is unavailable or not a string. Copy the value before
	// modifying or replacing the object or retaining the value beyond this callback.
	GetFilterStateFieldString(key, field string) (UnsafeEnvoyBuffer, bool)

	// GetFilterStateFieldInt reads a signed integer field without serializing the stream filter
	// state object. It returns false if the field is unavailable or not an integer.
	GetFilterStateFieldInt(key, field string) (int64, bool)

	// HasFilterState checks whether a filter state entry with the given key exists, regardless of
	// its type. Unlike the getter methods, this does not read or serialize the stored object.
	HasFilterState(key string) bool

	// SetFilterStateObject stores a Go value in the filter state without serializing it.
	// Returns false if the filter state is not accessible or the key exists with a different
	// lifespan; the value is destroyed in that case.
	SetFilterStateObject(key string, value any, lifeSpan FilterStateLifeSpan) bool

	// GetFilterStateObject returns the value stored with SetFilterStateObject under the given key.
	GetFilterStateObject(key string) (any, bool)

	// GetData retrieves internal data stored for cross-phase communication.
	// This data is not included in DynamicMetadata responses.
	// Returns data value if found, otherwise nil.
	GetData(key string) any

	// SetData sets internal data for cross-phase communication.
	// This data is not included in DynamicMetadata responses. The SDK releases it when the stream
	// completes, and what is stored after that or for a filter that gets no stream complete call,
	// such as an upstream filter or one whose configuration disables the hook, when the filter is
	// destroyed.
	SetData(key string, value any)

	// SendLocalResponse sends a local reply to the client and terminates the stream.
	SendLocalResponse(status uint32, headers [][2]string, body []byte, detail string)

	// SendResponseHeaders sends response headers to the client. This is used for
	// streaming local replies.
	SendResponseHeaders(headers [][2]string, endOfStream bool)

	// SendResponseData sends response body data to the client. This is used for
	// streaming local replies.
	SendResponseData(body []byte, endOfStream bool)

	// SendResponseTrailers sends response trailers to the client. This is used for
	// streaming local replies.
	SendResponseTrailers(trailers [][2]string)

	// AddCustomFlag adds a custom flag to the stream. This flag should be very short
	// string to indicate some custom state or information of the stream.
	AddCustomFlag(flag string)

	// ContinueRequest continues the request stream processing.
	// NOTE: This function should only be called when the plugin chains are hung up because
	// of asynchronous operations. A call while the request is iterating, such as one from inside
	// the request headers hook, is ignored. To resume the request from inside a body or trailers
	// hook, return BodyStatusContinue or TrailersStatusContinue from that hook instead.
	ContinueRequest()

	// ContinueResponse continues the response stream processing.
	// NOTE: This function should only be called when the plugin chains are hung up because
	// of asynchronous operations. A call while the response is iterating, such as one from inside
	// the response headers hook, is ignored. To resume the response from inside a body or trailers
	// hook, return BodyStatusContinue or TrailersStatusContinue from that hook instead.
	ContinueResponse()

	// ClearRouteCache clears the cached route for the stream.
	ClearRouteCache()

	// RefreshRouteCluster clears only the cluster selection for the current route without
	// clearing the entire route cache.
	// This is a subset of ClearRouteCache. Use this when a filter modifies headers that affect
	// cluster selection but not the route itself.
	RefreshRouteCluster()

	// GetWorkerIndex returns the worker thread index assigned to the current HTTP filter.
	// This can be used by the module to manage worker-specific resources.
	GetWorkerIndex() uint32

	// SetSocketOptionInt sets an integer-valued socket option on the upstream or downstream
	// connection associated with the stream. Returns true on success.
	SetSocketOptionInt(level, name int64, state SocketOptionState, direction SocketDirection, value int64) bool

	// SetSocketOptionBytes sets a bytes-valued socket option on the upstream or downstream
	// connection associated with the stream. Returns true on success.
	SetSocketOptionBytes(level, name int64, state SocketOptionState, direction SocketDirection, value []byte) bool

	// GetSocketOptionInt retrieves the integer value of a socket option.
	// Returns value and true if found, otherwise 0 and false.
	GetSocketOptionInt(level, name int64, state SocketOptionState, direction SocketDirection) (int64, bool)

	// GetSocketOptionBytes retrieves the bytes value of a socket option. The buffer is owned by
	// Envoy and remains valid until the filter is destroyed.
	// Returns value and true if found, otherwise an empty UnsafeEnvoyBuffer and false.
	// NOTE: The memory of the underlying data may not be managed by Go GC. Copy the data if you
	// need to keep it past the current callback.
	GetSocketOptionBytes(level, name int64, state SocketOptionState, direction SocketDirection) (UnsafeEnvoyBuffer, bool)

	// GetBufferLimit returns the current per-stream body buffer limit in bytes. A limit of 0
	// indicates no limit is applied.
	GetBufferLimit() uint64

	// SetBufferLimit sets the per-stream body buffer limit. It is recommended (but not required)
	// that filters only INCREASE the limit, to avoid conflicting with the buffer requirements of
	// other filters in the chain.
	SetBufferLimit(limit uint64)

	// GetActiveSpan returns the active tracing span for the stream, or nil if tracing is disabled
	// or no span is available. The returned Span is owned by Envoy; do not Finish it. Use
	// Span.SpawnChild to create module-owned child spans.
	GetActiveSpan() Span

	// GetClusterName returns the name of the cluster the current request is routed to.
	// Returns cluster name and true if found, otherwise an empty UnsafeEnvoyBuffer and false.
	// NOTE: The memory of the underlying data may not be managed by Go GC. Copy the data if you
	// need to keep it past the current callback.
	GetClusterName() (UnsafeEnvoyBuffer, bool)

	// GetClusterHostCounts returns the host counts for the routed cluster at the given priority.
	// Returns host counts and true if successful, otherwise a zero-valued struct and false.
	GetClusterHostCounts(priority uint32) (ClusterHostCounts, bool)

	// GetUpstreamRemoteAddress returns the remote address of the connected upstream socket,
	// including the port. This can differ from AttributeIDUpstreamAddress, which exposes the
	// selected upstream host address. The buffer is owned by Envoy and is valid until the current
	// event hook returns.
	GetUpstreamRemoteAddress() (UnsafeEnvoyBuffer, bool)

	// GetDownstreamDirectRemoteAddress returns the downstream socket peer address, including
	// the port, before XFF processing. Returns an empty buffer and false if unavailable.
	// The buffer is owned by Envoy and is valid until the current event hook returns.
	GetDownstreamDirectRemoteAddress() (UnsafeEnvoyBuffer, bool)

	// GetUpstreamHostsAttempted returns the upstream host addresses in attempt order. The buffers
	// are owned by Envoy and are valid until the current event hook returns.
	GetUpstreamHostsAttempted() []UnsafeEnvoyBuffer

	// GetUpstreamConnectionIDsAttempted returns the upstream connection IDs in attempt order.
	GetUpstreamConnectionIDsAttempted() []uint64

	// SetUpstreamOverrideHost sets a host that the upstream load balancer should select first
	// if it exists in the routed cluster. Useful for sticky sessions or host affinity. When
	// strict is false, normal load balancing is used as a fallback. Returns false if the host
	// address was invalid.
	SetUpstreamOverrideHost(host string, strict bool) bool

	// ResetStream resets the HTTP stream with the given reason and optional details. After this
	// call, no further filter callbacks will be invoked except OnDestroy.
	ResetStream(reason HttpFilterStreamResetReason, details string)

	// SendGoAwayAndClose sends a GOAWAY frame to the downstream and closes the connection. If
	// graceful is true, a graceful drain is initiated before closing.
	SendGoAwayAndClose(graceful bool)

	// DrainConnectionUponCompletion marks the downstream connection to be drained once the
	// current HTTP stream completes.
	DrainConnectionUponCompletion()

	// RecreateStream recreates the HTTP stream, optionally with new headers (or with the original
	// headers if headers is nil). Useful for internal redirects or request retries. After a
	// successful call, the current filter chain is destroyed and the filter SHOULD return Stop
	// from the current callback. The filter itself stays valid until the callback returns, and the
	// methods it calls after the teardown are safe and do not affect the recreated stream.
	// Returns false if recreation could not be initiated (e.g., the request body has not been fully
	// received yet).
	RecreateStream(headers [][2]string) bool

	// RequestHeaders retrieves the request headers.
	RequestHeaders() HeaderMap

	// BufferedRequestBody retrieves the buffered request body in the chain.
	// NOTE: Because of streaming processing, the request body is not always fully buffered.
	// This function only retrieves the currently buffered body in the chain. The latest newly
	// received body chunk is passed as the parameter to OnRequestBody. Only when endOfStream is
	// true or OnRequestTrailers is called is the full request body received.
	BufferedRequestBody() BodyBuffer

	// ReceivedRequestBody retrieves the latest received request body chunk in the OnRequestBody
	// callback.
	// NOTE: This is only valid in the OnRequestBody callback. For other callbacks or outside of
	// callbacks, use BufferedRequestBody to get the currently buffered body in the chain.
	ReceivedRequestBody() BodyBuffer

	// RequestTrailers retrieves the request trailers.
	RequestTrailers() HeaderMap

	// ResponseHeaders retrieves the response headers.
	ResponseHeaders() HeaderMap

	// BufferedResponseBody retrieves the buffered response body in the chain. See
	// BufferedRequestBody for the buffering caveats.
	BufferedResponseBody() BodyBuffer

	// ReceivedResponseBody retrieves the latest received response body chunk in the OnResponseBody
	// callback.
	// NOTE: This is only valid in the OnResponseBody callback. For other callbacks or outside of
	// callbacks, use BufferedResponseBody to get the currently buffered body in the chain.
	ReceivedResponseBody() BodyBuffer

	// ReceivedBufferedRequestBody returns true if the latest received request body is the
	// previously buffered request body. This is true when a previous filter in the chain stopped
	// and buffered the request body, then resumed, and this filter is now receiving that buffered
	// body.
	// NOTE: This is only meaningful inside the OnRequestBody callback.
	ReceivedBufferedRequestBody() bool

	// ReceivedBufferedResponseBody returns true if the latest received response body is the
	// previously buffered response body. This is true when a previous filter in the chain stopped
	// and buffered the response body, then resumed, and this filter is now receiving that buffered
	// body.
	// NOTE: This is only meaningful inside the OnResponseBody callback.
	ReceivedBufferedResponseBody() bool

	// ResponseTrailers retrieves the response trailers.
	ResponseTrailers() HeaderMap

	// GetMostSpecificConfig retrieves the most specific route configuration for the stream.
	GetMostSpecificConfig() any

	// GetScheduler retrieves the scheduler related to this stream plugin for asynchronous
	// operations.
	//
	// NOTE: This MUST only be called on the worker thread that processes the request, i.e. during
	// OnRequest* or OnResponse* callbacks. But then the returned Scheduler can be used later even
	// outside of the callbacks and even at other threads.
	GetScheduler() Scheduler

	// Log will log the given message via the host environment's logging mechanism.
	Log(level LogLevel, format string, args ...any)

	// GetLogLevel returns the current effective log level of the host environment's logging
	// mechanism. The returned level reflects runtime changes, for example those applied via the
	// admin API.
	GetLogLevel() LogLevel

	// IsLogLevelEnabled reports whether the given log level is enabled by the host environment's
	// logging mechanism. It can be used to skip expensive work that is only needed when a message
	// at the given level would actually be logged.
	IsLogLevelEnabled(level LogLevel) bool

	// HttpCallout performs an HTTP call to an external service. The call is asynchronous; the
	// response, or an error, is delivered to the provided callback.
	//
	// Returns the initialization result and the callout ID. A non-success result indicates the
	// callout failed to start.
	//
	// NOTE: This method should only be called during OnRequest* or OnResponse* callbacks or
	// from a scheduled function, so that it runs on the thread where the stream is being
	// processed.
	HttpCallout(cluster string, headers [][2]string, body []byte, timeoutMs uint64,
		cb HttpCalloutCallback) (HttpCalloutInitResult, uint64)

	// StartHttpStream starts a new HTTP stream to an external service. The stream is asynchronous;
	// responses are delivered to the provided callback.
	//
	// Returns the initialization result and the stream ID. A non-success result indicates the
	// stream failed to start.
	//
	// NOTE: This method should only be called during OnRequest* or OnResponse* callbacks or
	// from a scheduled function, so that it runs on the thread where the stream is being
	// processed.
	StartHttpStream(cluster string, headers [][2]string, body []byte, endOfStream bool, timeoutMs uint64,
		cb HttpStreamCallback) (HttpCalloutInitResult, uint64)

	// SendHttpStreamData sends data on an existing HTTP stream. Returns false if the stream does
	// not exist, and true otherwise. When Envoy reset the stream and did not call the reset
	// callback yet, the data is dropped, and the reset callback follows unless the filter is
	// destroyed first.
	//
	// NOTE: This method should only be called during OnRequest* or OnResponse* callbacks or
	// from a scheduled function, so that it runs on the thread where the stream is being
	// processed.
	SendHttpStreamData(streamID uint64, body []byte, endOfStream bool) bool

	// SendHttpStreamTrailers sends trailers on an existing HTTP stream. Returns false if the
	// stream does not exist, and true otherwise. When Envoy reset the stream and did not call the
	// reset callback yet, the trailers are dropped, and the reset callback follows unless the
	// filter is destroyed first.
	//
	// NOTE: This method should only be called during OnRequest* or OnResponse* callbacks or
	// from a scheduled function, so that it runs on the thread where the stream is being
	// processed.
	SendHttpStreamTrailers(streamID uint64, trailers [][2]string) bool

	// ResetHttpStream resets an existing HTTP stream.
	//
	// NOTE: This method should only be called during OnRequest* or OnResponse* callbacks or
	// from a scheduled function, so that it runs on the thread where the stream is being
	// processed.
	ResetHttpStream(streamID uint64)

	// SetDownstreamWatermarkCallbacks sets the downstream watermark callbacks for the stream.
	SetDownstreamWatermarkCallbacks(callbacks DownstreamWatermarkCallbacks)

	// ClearDownstreamWatermarkCallbacks unsets the downstream watermark callbacks for the stream.
	ClearDownstreamWatermarkCallbacks()

	// RecordHistogramValue records the given value to the histogram metric. The order and
	// size of tagsValues must match the tag keys defined when the metric was created.
	RecordHistogramValue(id MetricID, value uint64, tagsValues ...string) MetricsResult

	// SetGaugeValue sets the given value on the gauge metric. The order and size of
	// tagsValues must match the tag keys defined when the metric was created.
	SetGaugeValue(id MetricID, value uint64, tagsValues ...string) MetricsResult

	// IncrementGaugeValue adds the given value to the gauge metric. The order and size of
	// tagsValues must match the tag keys defined when the metric was created.
	IncrementGaugeValue(id MetricID, value uint64, tagsValues ...string) MetricsResult

	// DecrementGaugeValue subtracts the given value from the gauge metric. The order and
	// size of tagsValues must match the tag keys defined when the metric was created.
	DecrementGaugeValue(id MetricID, value uint64, tagsValues ...string) MetricsResult

	// IncrementCounterValue adds the given value to the counter metric. The order and
	// size of tagsValues must match the tag keys defined when the metric was created.
	IncrementCounterValue(id MetricID, value uint64, tagsValues ...string) MetricsResult

	// GetGenericSecret returns the current value of a generic secret subscribed to by the filter
	// config via HttpFilterConfigHandle.SubscribeGenericSecret. The second return value is false
	// if the id does not correspond to a subscribed secret. The value is empty when the secret has
	// been subscribed to but not yet delivered by the SDS server.
	//
	// The buffer aliases Envoy memory and must not be retained across events: a secret rotation
	// replaces the value in between events on this worker thread. Copy it if it needs to outlive
	// the current callback.
	GetGenericSecret(id GenericSecretID) (UnsafeEnvoyBuffer, bool)
}

// SkippableHttpFilterHook names a per-stream HttpFilter hook that
// HttpFilterConfigHandle.DisableHooks can disable. Each value is one bit, so a set of hooks is the
// bitwise OR of their values. OnRequestHeaders cannot be disabled.
type SkippableHttpFilterHook uint64

const (
	SkippableHttpFilterHookRequestBody      SkippableHttpFilterHook = 0x1
	SkippableHttpFilterHookRequestTrailers  SkippableHttpFilterHook = 0x2
	SkippableHttpFilterHookResponseHeaders  SkippableHttpFilterHook = 0x4
	SkippableHttpFilterHookResponseBody     SkippableHttpFilterHook = 0x8
	SkippableHttpFilterHookResponseTrailers SkippableHttpFilterHook = 0x10
	SkippableHttpFilterHookStreamComplete   SkippableHttpFilterHook = 0x20
)

// HttpFilterConfigHandle is the per-filter-config handle exposed to HttpFilterConfig
// implementations. It supports config-scoped logging, metric definition, generic secret
// subscription, and async I/O via HttpCallout / StartHttpStream from the main thread.
//
// Envoy does not check the header names and values given to callouts and streams. Check any that
// come from request data or other untrusted input with IsValidHeaderName and IsValidHeaderValue
// first.
type HttpFilterConfigHandle interface {
	CommonHandle

	// Log will log the given message via the host environment's logging mechanism.
	Log(level LogLevel, format string, args ...any)

	// GetLogLevel returns the current effective log level of the host environment's logging
	// mechanism. The returned level reflects runtime changes, for example those applied via the
	// admin API.
	GetLogLevel() LogLevel

	// IsLogLevelEnabled reports whether the given log level is enabled by the host environment's
	// logging mechanism. It can be used to skip expensive work that is only needed when a message
	// at the given level would actually be logged.
	IsLogLevelEnabled(level LogLevel) bool

	// DefineHistogram creates a histogram metric with the given name, and tag keys.
	// Returns histogram metric id. This metric can never be used after the plugin
	// config is unloaded.
	DefineHistogram(name string, tagKeys ...string) (MetricID, MetricsResult)

	// DefineGauge creates a gauge metric with the given name, description, and tag keys.
	// Returns gauge metric id. This metric can never be used after the plugin
	// config is unloaded.
	DefineGauge(name string, tagKeys ...string) (MetricID, MetricsResult)

	// DefineCounter creates a counter metric with the given name, description, and tag keys.
	// Returns counter metric id. This metric can never be used after the plugin
	// config is unloaded.
	DefineCounter(name string, tagKeys ...string) (MetricID, MetricsResult)

	// HttpCallout performs an HTTP call to an external service from the config context.
	// The call is asynchronous, and the response will be delivered via the provided callback.
	// This is similar to HttpFilterHandle.HttpCallout but runs on the main thread rather than
	// the worker thread.
	// Returns result of the HTTP callout initialization and the callout ID.
	HttpCallout(cluster string, headers [][2]string, body []byte, timeoutMs uint64,
		cb HttpCalloutCallback) (HttpCalloutInitResult, uint64)

	// StartHttpStream starts a new HTTP stream to an external service from the config context.
	// The stream is asynchronous, and the response will be delivered via the provided callback.
	// This is similar to HttpFilterHandle.StartHttpStream but runs on the main thread.
	// Returns result of the HTTP stream initialization and the stream ID.
	StartHttpStream(cluster string, headers [][2]string, body []byte, endOfStream bool,
		timeoutMs uint64, cb HttpStreamCallback) (HttpCalloutInitResult, uint64)

	// SendHttpStreamData sends data on an existing HTTP stream started via StartHttpStream.
	// Returns false if the stream does not exist, and true otherwise. When Envoy reset the stream
	// and did not call the reset callback yet, the data is dropped, and the reset callback
	// follows unless the configuration is destroyed first.
	SendHttpStreamData(streamID uint64, body []byte, endOfStream bool) bool

	// SendHttpStreamTrailers sends trailers on an existing HTTP stream started via StartHttpStream.
	// Returns false if the stream does not exist, and true otherwise. When Envoy reset the stream
	// and did not call the reset callback yet, the trailers are dropped, and the reset callback
	// follows unless the configuration is destroyed first.
	SendHttpStreamTrailers(streamID uint64, trailers [][2]string) bool

	// ResetHttpStream resets an existing HTTP stream started via StartHttpStream.
	ResetHttpStream(streamID uint64)

	// GetScheduler retrieves a scheduler for deferred task execution in the config context.
	// This MUST only be called on the main thread, e.g. during the plugin configuration phase.
	// But then the returned Scheduler can be used later even outside of the callbacks and at
	// other threads.
	GetScheduler() Scheduler

	// RecordHistogramValue records the given value to the histogram metric. The order and
	// size of tagsValues must match the tag keys defined when the metric was created.
	// Unlike HttpFilterHandle.RecordHistogramValue, this does not require a per-stream filter and
	// can be called outside of the request lifecycle, for example from a scheduled background task.
	RecordHistogramValue(id MetricID, value uint64, tagsValues ...string) MetricsResult

	// SetGaugeValue sets the given value on the gauge metric. The order and size of
	// tagsValues must match the tag keys defined when the metric was created.
	// Unlike HttpFilterHandle.SetGaugeValue, this does not require a per-stream filter and
	// can be called outside of the request lifecycle, for example from a scheduled background task.
	SetGaugeValue(id MetricID, value uint64, tagsValues ...string) MetricsResult

	// IncrementGaugeValue adds the given value to the gauge metric. The order and size of
	// tagsValues must match the tag keys defined when the metric was created.
	// Unlike HttpFilterHandle.IncrementGaugeValue, this does not require a per-stream filter and
	// can be called outside of the request lifecycle, for example from a scheduled background task.
	IncrementGaugeValue(id MetricID, value uint64, tagsValues ...string) MetricsResult

	// DecrementGaugeValue subtracts the given value from the gauge metric. The order and
	// size of tagsValues must match the tag keys defined when the metric was created.
	// Unlike HttpFilterHandle.DecrementGaugeValue, this does not require a per-stream filter and
	// can be called outside of the request lifecycle, for example from a scheduled background task.
	DecrementGaugeValue(id MetricID, value uint64, tagsValues ...string) MetricsResult

	// IncrementCounterValue adds the given value to the counter metric. The order and
	// size of tagsValues must match the tag keys defined when the metric was created.
	// Unlike HttpFilterHandle.IncrementCounterValue, this does not require a per-stream filter and
	// can be called outside of the request lifecycle, for example from a scheduled background task.
	IncrementCounterValue(id MetricID, value uint64, tagsValues ...string) MetricsResult

	// SubscribeGenericSecret subscribes to a generic secret so that its value can later be read
	// via GetGenericSecret, either here or on HttpFilterHandle.
	//
	// name is the name of the secret: for a static secret the name in the bootstrap configuration,
	// and for a dynamic secret the resource name requested from the SDS server.
	//
	// sdsConfigSource is the JSON serialized envoy.config.core.v3.ConfigSource describing where to
	// fetch the secret from, so that the value is updated whenever the SDS server pushes a new
	// version. Pass an empty string to look the name up among the statically configured secrets
	// instead.
	//
	// This can only be called while the filter config is being created, i.e. from
	// HttpFilterConfigFactory.Create. Returns a zero ID if the secret cannot be subscribed to, for
	// example when the static secret does not exist or sdsConfigSource is not a valid ConfigSource.
	SubscribeGenericSecret(name string, sdsConfigSource string) GenericSecretID

	// GetGenericSecret returns the current value of a previously subscribed generic secret. The
	// second return value is false if the id does not correspond to a subscribed secret. The value
	// is empty when the secret has been subscribed to but not yet delivered by the SDS server.
	//
	// Unlike HttpFilterHandle.GetGenericSecret, this does not require a per-stream filter and can
	// be called outside of the request lifecycle, for example from a scheduled background task.
	//
	// The buffer aliases Envoy memory and must not be retained across events. Copy it if it needs
	// to outlive the current callback.
	GetGenericSecret(id GenericSecretID) (UnsafeEnvoyBuffer, bool)

	// GetLoadShedPoint returns a load shed point of the overload manager by name, to shed load at
	// the plugin's own point of the request processing. It returns nil if the overload manager has
	// no load shed point with the name, the filter is an upstream filter, or the listener of its
	// filter chain bypasses the overload manager. Filters that the route configuration creates,
	// such as those of a per-route filter chain, and filters of a filter chain that FCDS delivers
	// do not see the bypass and get the load shed point.
	GetLoadShedPoint(name string) LoadShedPoint

	// DisableHooks tells Envoy not to call some per-stream hooks for every filter created from
	// this configuration, so a hook that a filter keeps as a no-op costs no call into the plugin.
	// A call adds its hooks to those that earlier calls disabled.
	//
	// Envoy goes on with the stream as if a disabled hook had returned Continue, so disable only a
	// hook whose implementation always returns Continue and does nothing else, since the work of
	// any other is silently lost, including the end of stream that the body, trailers and response
	// headers hooks report. A disabled hook continues its direction, so a filter that can stop
	// a direction, such as one whose OnRequestHeaders waits for a callout, must not disable that
	// direction's later hooks. A filter whose OnStreamComplete is disabled learns that the stream
	// ended only from OnDestroy. The hooks stay disabled for every filter of the configuration,
	// whatever per-route configuration it resolves.
	//
	// This can only be called while the filter config is being created, i.e. from
	// HttpFilterConfigFactory.Create, and only on that thread, and Envoy reports a call off that
	// thread as a bug. A plugin built with this SDK needs
	// an Envoy that defines the callback, as it does for every callback the SDK binds.
	//
	// The hooks are the bitwise OR of the SkippableHttpFilterHook values to disable, passed on to
	// Envoy as is. It returns true if Envoy accepted the call, including for 0, and false if it
	// disabled none of the hooks, because the configuration was already created, the call was made
	// off that thread, or hooks holds a bit that the Envoy running the plugin does not define.
	DisableHooks(hooks SkippableHttpFilterHook) bool
}
