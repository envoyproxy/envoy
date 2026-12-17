//go:generate mockgen -source=tracer.go -destination=mocks/mock_tracer.go -package=mocks
package shared

// TracerConfigHandle exposes host services while a tracer configuration is being created, and is
// retained by the TracerConfig for as long as it lives: the module defines its metrics once while
// Create is running (defining a metric afterwards returns MetricsFrozen), then is expected to
// keep the handle so that spans can increment/set/record metrics for as long as the tracer
// configuration exists.
type TracerConfigHandle interface {
	// Log writes a message to Envoy's logger at the given level.
	Log(level LogLevel, format string, args ...any)

	// GetLogLevel returns the current effective log level of Envoy's logger.
	GetLogLevel() LogLevel

	// IsLogLevelEnabled reports whether the given log level is enabled.
	IsLogLevelEnabled(level LogLevel) bool

	// DefineHistogram defines a histogram metric with optional tag keys. Only legal while the
	// tracer configuration is being created, i.e. during TracerConfigFactory.Create; returns
	// MetricsFrozen if called afterwards.
	DefineHistogram(name string, tagKeys ...string) (MetricID, MetricsResult)

	// DefineGauge defines a gauge metric. See DefineHistogram for when this may be called.
	DefineGauge(name string, tagKeys ...string) (MetricID, MetricsResult)

	// DefineCounter defines a counter metric. See DefineHistogram for when this may be called.
	DefineCounter(name string, tagKeys ...string) (MetricID, MetricsResult)

	// RecordHistogramValue records a histogram value with optional tag values. May be called at
	// any time after the histogram is defined, including from a span created later.
	RecordHistogramValue(id MetricID, value uint64, tagsValues ...string) MetricsResult

	// SetGaugeValue sets a gauge value with optional tag values. May be called at any time.
	SetGaugeValue(id MetricID, value uint64, tagsValues ...string) MetricsResult

	// IncrementCounterValue increments a counter value with optional tag values. May be called
	// at any time.
	IncrementCounterValue(id MetricID, value uint64, tagsValues ...string) MetricsResult
}

// TracerSpanHandle reads and writes the trace context (propagation headers) and stream metadata
// of the request a span belongs to.
//
// This is handed to TracerConfig.StartSpan and TracerSpan.InjectContext as a call parameter, not
// stored: the ABI only supplies a trace-context pointer for the duration of those two calls, so a
// TracerSpan must not keep the reference past the call that gave it one.
type TracerSpanHandle interface {
	// Log writes a message to Envoy's logger at the given level.
	Log(level LogLevel, format string, args ...any)

	// GetLogLevel returns the current effective log level of Envoy's logger.
	GetLogLevel() LogLevel

	// IsLogLevelEnabled reports whether the given log level is enabled.
	IsLogLevelEnabled(level LogLevel) bool

	// GetContextValue looks up a trace context (propagation header) value by key. Operates on
	// whichever context is currently active: the incoming request during StartSpan, the outgoing
	// request during InjectContext.
	GetContextValue(key string) (string, bool)

	// SetContextValue sets a trace context value, typically used from InjectContext to write
	// propagation headers.
	SetContextValue(key, value string)

	// RemoveContextValue removes a trace context value.
	RemoveContextValue(key string)

	// GetProtocol returns the protocol of the traceable stream, for example "HTTP/1.1" or
	// "HTTP/2".
	GetProtocol() (string, bool)

	// GetHost returns the host of the traceable stream.
	GetHost() (string, bool)

	// GetPath returns the path of the traceable stream.
	GetPath() (string, bool)

	// GetMethod returns the method of the traceable stream.
	GetMethod() (string, bool)
}
