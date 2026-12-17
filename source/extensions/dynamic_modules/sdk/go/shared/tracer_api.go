//go:generate mockgen -source=tracer_api.go -destination=mocks/mock_tracer_api.go -package=mocks
package shared

// TraceReason is the reason Envoy decided to trace, or not trace, a request. It corresponds to
// envoy_dynamic_module_type_trace_reason. The values match the ABI's enum order.
type TraceReason uint32

const (
	TraceReasonNotTraceable TraceReason = iota
	TraceReasonHealthCheck
	TraceReasonSampling
	TraceReasonServiceForced
	TraceReasonClientForced
)

// TracerSpan is a single trace span. One is created per StartSpan or SpawnChild call and lives
// until Envoy destroys it, so it may keep mutable per-span state without synchronization: every
// method is called by the single Envoy worker thread (or the main thread, for a root span created
// outside a request) that owns it.
type TracerSpan interface {
	// SetOperation updates the span's operation name.
	//
	// operation aliases Envoy-owned memory valid only for the duration of this call.
	SetOperation(operation UnsafeEnvoyBuffer)

	// SetTag sets a tag on the span.
	//
	// key and value alias Envoy-owned memory valid only for the duration of this call.
	SetTag(key, value UnsafeEnvoyBuffer)

	// ReserveTags reserves capacity for tags that will be set via SetTag. Embed EmptyTracerSpan to
	// get a no-op default.
	ReserveTags(tagsSize uint64)

	// Log records a log event on the span.
	//
	// event aliases Envoy-owned memory valid only for the duration of this call.
	Log(timestampNs int64, event UnsafeEnvoyBuffer)

	// Finish finishes the span and reports it.
	Finish()

	// InjectContext is called when Envoy needs to propagate trace context to an upstream
	// request. Use envoySpan's Set/Remove methods to write propagation headers.
	//
	// envoySpan is a call parameter, not a stored handle: the ABI only supplies it for the
	// duration of this call, so do not retain it past this call.
	InjectContext(envoySpan TracerSpanHandle)

	// SpawnChild creates a child span. Returning nil results in a NullSpan being used for the
	// child.
	//
	// name aliases Envoy-owned memory valid only for the duration of this call.
	SpawnChild(name UnsafeEnvoyBuffer, startTimeNs int64) TracerSpan

	// SetSampled overrides the sampling decision.
	SetSampled(sampled bool)

	// UseLocalDecision reports whether Envoy's own sampling decision should be used (true) or the
	// module's own (false). Embed EmptyTracerSpan to get a default of true.
	UseLocalDecision() bool

	// GetBaggage returns a baggage value by key. Embed EmptyTracerSpan to get a default of
	// ("", false).
	//
	// key aliases Envoy-owned memory valid only for the duration of this call. The returned
	// string need only stay reachable until this call returns.
	GetBaggage(key UnsafeEnvoyBuffer) (string, bool)

	// SetBaggage sets a baggage key/value pair. Embed EmptyTracerSpan to get a no-op default.
	//
	// key and value alias Envoy-owned memory valid only for the duration of this call.
	SetBaggage(key, value UnsafeEnvoyBuffer)

	// GetTraceID returns the trace ID. Embed EmptyTracerSpan to get a default of ("", false).
	//
	// Unlike GetBaggage, Envoy may hold on to the returned bytes rather than copying them
	// immediately: the ABI requires the underlying memory to stay valid until the span is
	// destroyed. The SDK keeps the returned string reachable for that long, so it is fine to
	// compute a fresh value on every call.
	GetTraceID() (string, bool)

	// GetSpanID returns the span ID. Same lifetime requirement as GetTraceID. Embed
	// EmptyTracerSpan to get a default of ("", false).
	GetSpanID() (string, bool)
}

// EmptyTracerSpan is a no-op TracerSpan. Embed it to get forward-compatible defaults for the
// optional methods, mirroring the Rust SDK's TracerSpan trait defaults: ReserveTags is a no-op,
// UseLocalDecision returns true, and the baggage/trace-id/span-id getters report not-found.
type EmptyTracerSpan struct{}

// ReserveTags implements TracerSpan.
func (s *EmptyTracerSpan) ReserveTags(uint64) {}

// UseLocalDecision implements TracerSpan.
func (s *EmptyTracerSpan) UseLocalDecision() bool { return true }

// GetBaggage implements TracerSpan.
func (s *EmptyTracerSpan) GetBaggage(UnsafeEnvoyBuffer) (string, bool) { return "", false }

// SetBaggage implements TracerSpan.
func (s *EmptyTracerSpan) SetBaggage(UnsafeEnvoyBuffer, UnsafeEnvoyBuffer) {}

// GetTraceID implements TracerSpan.
func (s *EmptyTracerSpan) GetTraceID() (string, bool) { return "", false }

// GetSpanID implements TracerSpan.
func (s *EmptyTracerSpan) GetSpanID() (string, bool) { return "", false }

// TracerConfig produces spans for one tracer entry.
//
// A single instance is created once on the main thread when the tracer is loaded. StartSpan is
// then called from whichever thread handles the request being traced, so it must be safe for
// concurrent use.
type TracerConfig interface {
	// StartSpan starts a new span. Returning nil results in a NullSpan being used.
	//
	// handle is a call parameter, not a stored handle: the ABI only supplies it for the duration
	// of this call, so do not retain it past this call. operationName aliases Envoy-owned memory
	// valid only for the duration of this call.
	StartSpan(handle TracerSpanHandle, operationName UnsafeEnvoyBuffer, traced bool,
		reason TraceReason) TracerSpan

	// OnDestroy is called when Envoy destroys the tracer configuration. Every span this
	// configuration produced has already been destroyed by then. Embed EmptyTracerConfig to get a
	// no-op default.
	OnDestroy()
}

// EmptyTracerConfig is a no-op OnDestroy for TracerConfig implementations with nothing to clean
// up. It does not implement StartSpan, since that method has no sensible default.
type EmptyTracerConfig struct{}

// OnDestroy implements TracerConfig.
func (c *EmptyTracerConfig) OnDestroy() {}

// TracerConfigFactory parses the configuration for one tracer entry and builds the TracerConfig
// that produces its spans. It runs once per configured tracer on the main thread.
type TracerConfigFactory interface {
	// Create parses unparsedConfig and returns the tracer configuration, or an error if the
	// configuration is invalid. Returning a nil TracerConfig with no error is also treated as a
	// failure, and either way Envoy rejects the configuration.
	//
	// handle belongs to the configuration being created and stays valid until that configuration
	// is destroyed, so the returned value may keep it, for example in a struct shared with every
	// span it creates, in order to report metrics from spans later.
	// DefineCounter/DefineGauge/DefineHistogram may only be called while this method is running.
	//
	// unparsedConfig aliases Envoy-owned memory and is only valid for the duration of this call,
	// so copy it with ToString or ToBytes to keep it.
	Create(handle TracerConfigHandle, unparsedConfig UnsafeEnvoyBuffer) (TracerConfig, error)
}
