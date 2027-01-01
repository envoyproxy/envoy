//go:generate mockgen -source=network_base.go -destination=mocks/mock_network_base.go -package=mocks
package shared

// NetworkBuffer is an interface that provides access to the read and write buffers of a network
// connection. This should be implemented by the SDK or runtime.
type NetworkBuffer interface {
	// GetChunks returns the current buffer as Envoy-owned chunks.
	//
	// For a read buffer, this works after the first OnRead callback for the lifetime of the
	// connection. For a write buffer, it works only during OnWrite. The chunks stay valid until the
	// current callback returns or a call removes their bytes, such as Drain or ContinueReading,
	// which runs later filters, so copy the data to retain it.
	GetChunks() []UnsafeEnvoyBuffer

	// GetSize returns the total size of the current buffer in bytes.
	GetSize() uint64

	// Drain removes numBytes from the front of the buffer.
	//
	// It returns false when the underlying Envoy buffer is unavailable or the operation fails.
	Drain(numBytes uint64) bool

	// Prepend adds data to the front of the buffer.
	//
	// The provided bytes are owned by the caller for the duration of the call. It returns false if
	// Envoy rejects the operation.
	Prepend(data []byte) bool

	// Append adds data to the end of the buffer.
	//
	// The provided bytes are owned by the caller for the duration of the call. It returns false if
	// Envoy rejects the operation.
	Append(data []byte) bool
}

type SocketOptionValueType uint32

const (
	SocketOptionValueTypeInt SocketOptionValueType = iota
	SocketOptionValueTypeBytes
)

type SocketOption struct {
	Level      int64
	Name       int64
	State      SocketOptionState
	ValueType  SocketOptionValueType
	IntValue   int64
	BytesValue UnsafeEnvoyBuffer
}

type NetworkFilterStatus int32

const (
	NetworkFilterStatusContinue NetworkFilterStatus = 0
	NetworkFilterStatusStop     NetworkFilterStatus = 1
	NetworkFilterStatusDefault  NetworkFilterStatus = NetworkFilterStatusContinue
)

type NetworkConnectionCloseType uint32

const (
	NetworkConnectionCloseTypeFlushWrite NetworkConnectionCloseType = iota
	NetworkConnectionCloseTypeNoFlush
	NetworkConnectionCloseTypeFlushWriteAndDelay
	NetworkConnectionCloseTypeAbort
	NetworkConnectionCloseTypeAbortReset
)

type NetworkConnectionEvent uint32

const (
	NetworkConnectionEventRemoteClose NetworkConnectionEvent = iota
	NetworkConnectionEventLocalClose
	NetworkConnectionEventConnected
	NetworkConnectionEventConnectedZeroRTT
)

type NetworkConnectionState uint32

const (
	NetworkConnectionStateOpen NetworkConnectionState = iota
	NetworkConnectionStateClosing
	NetworkConnectionStateClosed
)

type NetworkReadDisableStatus uint32

const (
	NetworkReadDisableStatusNoTransition NetworkReadDisableStatus = iota
	NetworkReadDisableStatusStillReadDisabled
	NetworkReadDisableStatusTransitionedToReadEnabled
	NetworkReadDisableStatusTransitionedToReadDisabled
)

// NetworkFilterHandle is the interface that provides access to the network filter's connection
// state and related host features. This should be implemented by the SDK or runtime.
type NetworkFilterHandle interface {
	// ReadBuffer returns the current downstream -> upstream buffer for this connection.
	ReadBuffer() NetworkBuffer

	// WriteBuffer returns the current upstream -> downstream buffer for this connection.
	WriteBuffer() NetworkBuffer

	// Write writes data directly to the downstream connection.
	//
	// When endStream is true, Envoy half-closes the connection after writing.
	Write(data []byte, endStream bool)

	// InjectReadData injects data into the read filter chain after this filter.
	//
	// The injected bytes continue through later read filters as if they had just been received.
	// This starts the later filters if they have not started yet.
	InjectReadData(data []byte, endStream bool)

	// InjectWriteData injects data into the write filter chain after this filter.
	//
	// The injected bytes continue through later write filters as if they had just been produced.
	InjectWriteData(data []byte, endStream bool)

	// ContinueReading resumes filter iteration after OnNewConnection or OnRead previously returned
	// NetworkFilterStatusStop.
	ContinueReading()

	// Close closes the connection using the supplied close behavior.
	Close(closeType NetworkConnectionCloseType)

	// GetConnectionID returns the unique Envoy connection ID.
	GetConnectionID() uint64

	// GetRemoteAddress returns the remote peer address and port as seen by Envoy.
	GetRemoteAddress() (UnsafeEnvoyBuffer, uint32, bool)

	// GetLocalAddress returns the local address and port for the connection.
	GetLocalAddress() (UnsafeEnvoyBuffer, uint32, bool)

	// IsSSL reports whether the connection is using SSL/TLS.
	IsSSL() bool

	// DisableClose disables or re-enables close handling for this filter instance.
	DisableClose(disabled bool)

	// CloseWithDetails closes the connection and records termination details that Envoy can surface
	// in logs and diagnostics.
	CloseWithDetails(closeType NetworkConnectionCloseType, details string)

	// GetRequestedServerName returns the requested server name (SNI) from the TLS handshake.
	GetRequestedServerName() (UnsafeEnvoyBuffer, bool)

	// GetDirectRemoteAddress returns the direct remote address and port without proxy/XFF handling.
	GetDirectRemoteAddress() (UnsafeEnvoyBuffer, uint32, bool)

	// GetSSLURISANs returns the peer certificate URI SAN entries.
	GetSSLURISANs() []UnsafeEnvoyBuffer

	// GetSSLDNSSANs returns the peer certificate DNS SAN entries.
	GetSSLDNSSANs() []UnsafeEnvoyBuffer

	// GetSSLSubject returns the peer certificate subject.
	// On a TLS connection whose peer sent no certificate, or before the TLS handshake completes, it
	// returns an empty subject with ok true, so ok does not mean the peer presented a certificate.
	GetSSLSubject() (UnsafeEnvoyBuffer, bool)

	// SetFilterState stores a raw bytes filter state value under key.
	//
	// Other filters can read the value, and built-in filters may use it for routing decisions.
	SetFilterState(key string, value []byte) bool

	// GetFilterState returns a raw bytes filter state value previously stored under key.
	GetFilterState(key string) (UnsafeEnvoyBuffer, bool)

	// SetFilterStateTyped stores a typed filter state value using Envoy's registered ObjectFactory
	// for key.
	SetFilterStateTyped(key string, value []byte) bool

	// GetFilterStateTyped returns the serialized bytes of the typed filter state object stored under
	// key.
	GetFilterStateTyped(key string) (UnsafeEnvoyBuffer, bool)

	// GetMetadataString returns a dynamic metadata string value for metadataNamespace/key.
	GetMetadataString(metadataNamespace, key string) (UnsafeEnvoyBuffer, bool)

	// GetMetadataNumber returns a dynamic metadata number value for metadataNamespace/key.
	GetMetadataNumber(metadataNamespace, key string) (float64, bool)

	// GetMetadataBool returns a dynamic metadata bool value for metadataNamespace/key.
	GetMetadataBool(metadataNamespace, key string) (bool, bool)

	// SetMetadata stores a string, number, or bool dynamic metadata value at
	// metadataNamespace/key, replacing any existing value.
	SetMetadata(metadataNamespace, key string, value any)

	// SetMetadataStruct merges a serialized google.protobuf.Struct into a dynamic metadata
	// namespace. Existing entries with the same key are overwritten. An empty struct is a no-op and
	// does not create the namespace. It returns false if the buffer does not parse as a
	// google.protobuf.Struct.
	SetMetadataStruct(metadataNamespace string, serializedStruct []byte) bool

	// SetTypedMetadata sets the typed_filter_metadata entry of a namespace from a serialized
	// google.protobuf.Any, replacing an existing entry. It returns false if the buffer does not
	// parse as a google.protobuf.Any with a type URL.
	SetTypedMetadata(metadataNamespace string, serializedAny []byte) bool

	// SetSocketOptionInt stores an integer socket option to be applied at the specified socket
	// state.
	SetSocketOptionInt(level, name int64, state SocketOptionState, value int64)

	// SetSocketOptionBytes stores a bytes socket option to be applied at the specified socket state.
	SetSocketOptionBytes(level, name int64, state SocketOptionState, value []byte)

	// GetSocketOptionInt returns an integer socket option value if one is present for the supplied
	// level/name/state tuple.
	GetSocketOptionInt(level, name int64, state SocketOptionState) (int64, bool)

	// GetSocketOptionBytes returns a bytes socket option value if one is present for the supplied
	// level/name/state tuple.
	GetSocketOptionBytes(level, name int64, state SocketOptionState) (UnsafeEnvoyBuffer, bool)

	// GetSocketOptions returns all socket options currently stored on the connection.
	GetSocketOptions() []SocketOption

	// Log writes a formatted message through Envoy's logging subsystem.
	Log(level LogLevel, format string, args ...any)

	// HttpCallout performs an HTTP call to an external service. The call is asynchronous, and the
	// response will be delivered via the provided callback.
	//
	// NOTE: This method should only be called during network filter callbacks or scheduled functions
	// via the Scheduler so that it runs on the filter's worker thread.
	HttpCallout(cluster string, headers [][2]string, body []byte, timeoutMs uint64,
		cb HttpCalloutCallback) (HttpCalloutInitResult, uint64)

	// RecordHistogramValue records value in a histogram metric previously defined from the config
	// handle.
	RecordHistogramValue(id MetricID, value uint64) MetricsResult

	// SetGaugeValue sets a gauge metric to value.
	SetGaugeValue(id MetricID, value uint64) MetricsResult

	// IncrementGaugeValue increases a gauge metric by value.
	IncrementGaugeValue(id MetricID, value uint64) MetricsResult

	// DecrementGaugeValue decreases a gauge metric by value.
	DecrementGaugeValue(id MetricID, value uint64) MetricsResult

	// IncrementCounterValue increases a counter metric by value.
	IncrementCounterValue(id MetricID, value uint64) MetricsResult

	// GetClusterHostCounts returns the total, healthy, and degraded host counts for the named
	// cluster and priority.
	GetClusterHostCounts(cluster string, priority uint32) (ClusterHostCounts, bool)

	// GetUpstreamHostAddress returns the currently selected upstream host address and port.
	GetUpstreamHostAddress() (UnsafeEnvoyBuffer, uint32, bool)

	// GetUpstreamHostHostname returns the currently selected upstream host hostname.
	GetUpstreamHostHostname() (UnsafeEnvoyBuffer, bool)

	// GetUpstreamHostCluster returns the cluster name of the currently selected upstream host.
	GetUpstreamHostCluster() (UnsafeEnvoyBuffer, bool)

	// HasUpstreamHost reports whether Envoy has already selected an upstream host for this
	// connection.
	HasUpstreamHost() bool

	// StartUpstreamSecureTransport upgrades the upstream connection into secure mode when the
	// transport socket supports StartTLS-style promotion. Before the first switch, writing buffered
	// clear-text bytes can run connection callbacks and close the connection. A false return means
	// that no switch happened and is final when the connection was closed. See
	// envoy_dynamic_module_callback_network_filter_start_upstream_secure_transport.
	StartUpstreamSecureTransport() bool

	// GetConnectionState returns the current connection state.
	GetConnectionState() NetworkConnectionState

	// ReadDisable disables or re-enables reading on the connection.
	//
	// Envoy reference-counts these calls; callers must balance disables with enables.
	ReadDisable(disable bool) NetworkReadDisableStatus

	// ReadEnabled reports whether reading is currently enabled.
	ReadEnabled() bool

	// IsHalfCloseEnabled reports whether remote half-close leaves the connection writable.
	IsHalfCloseEnabled() bool

	// EnableHalfClose enables or disables half-close semantics on the connection.
	EnableHalfClose(enabled bool)

	// GetBufferLimit returns the current soft buffer limit in bytes.
	GetBufferLimit() uint32

	// SetBufferLimits updates the soft buffer limit in bytes.
	//
	// On the write side, this controls high/low watermark transitions surfaced through the
	// watermark callbacks.
	SetBufferLimits(limit uint32)

	// AboveHighWatermark reports whether the write buffer is currently above the high watermark.
	AboveHighWatermark() bool

	// GetConnectionWriteBufferLength returns the number of bytes in the connection's own write
	// buffer that it has not yet handed to its transport socket. Unlike the buffer
	// NetworkFilter.OnWrite sees, this is the connection's buffer. Bytes a write filter is still
	// holding, and the kernel's send buffer, are not counted. The bool is false if the connection
	// doesn't report it, such as a QUIC connection, or once it has closed, which discards whatever
	// was unwritten.
	GetConnectionWriteBufferLength() (uint64, bool)

	// EnableWriteBufferDrainedEvents asks Envoy to call NetworkFilter.OnWriteBufferDrained after
	// writes to the transport socket leave the connection's write buffer empty. Calling it again
	// has no further effect. A buffer that is already empty raises no event, so check
	// GetConnectionWriteBufferLength after enabling. It returns false if the connection doesn't
	// report its write buffer, such as a QUIC connection, or has closed.
	EnableWriteBufferDrainedEvents() bool

	// GetScheduler retrieves the scheduler related to this network filter for asynchronous
	// operations.
	//
	// NOTE: This MUST only be called on the worker thread that processes the connection, i.e.
	// during network filter callbacks. But then the returned Scheduler can be used later even
	// outside of the callbacks and at other threads.
	GetScheduler() Scheduler

	// GetWorkerIndex returns the worker index assigned to the current filter instance.
	GetWorkerIndex() uint32
}

type NetworkFilterConfigHandle interface {
	CommonHandle

	// Log writes a formatted message through Envoy's logging subsystem.
	Log(level LogLevel, format string, args ...any)

	// DefineHistogram creates a histogram metric during configuration initialization and returns its
	// opaque ID.
	DefineHistogram(name string) (MetricID, MetricsResult)

	// DefineGauge creates a gauge metric during configuration initialization and returns its opaque
	// ID.
	DefineGauge(name string) (MetricID, MetricsResult)

	// DefineCounter creates a counter metric during configuration initialization and returns its
	// opaque ID.
	DefineCounter(name string) (MetricID, MetricsResult)

	// IncrementCounterValue increases a counter metric by value from the config context.
	//
	// Unlike NetworkFilterHandle.IncrementCounterValue, this does not require a per-connection
	// filter and can be called outside of the connection lifecycle, e.g. from a scheduled task.
	IncrementCounterValue(id MetricID, value uint64) MetricsResult

	// SetGaugeValue sets a gauge metric to value from the config context.
	SetGaugeValue(id MetricID, value uint64) MetricsResult

	// IncrementGaugeValue increases a gauge metric by value from the config context.
	IncrementGaugeValue(id MetricID, value uint64) MetricsResult

	// DecrementGaugeValue decreases a gauge metric by value from the config context.
	DecrementGaugeValue(id MetricID, value uint64) MetricsResult

	// RecordHistogramValue records value into a histogram metric from the config context.
	RecordHistogramValue(id MetricID, value uint64) MetricsResult

	// GetScheduler retrieves a scheduler for deferred task execution in the config context.
	// This MUST only be called on the main thread, e.g. during the plugin configuration phase.
	// But then the returned Scheduler can be used later even outside of the callbacks and at
	// other threads.
	GetScheduler() Scheduler

	// GetLoadShedPoint returns a load shed point of the overload manager by name, to shed load at
	// the plugin's own point of the connection processing. It returns nil if the overload manager
	// has no load shed point with the name or the listener of the filter bypasses the overload
	// manager. Filters of a filter chain that FCDS delivers do not see the bypass and get the load
	// shed point.
	GetLoadShedPoint(name string) LoadShedPoint
}
