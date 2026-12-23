// Integration test module for tracer dynamic modules.
//
// Registers one tracer, "test_tracer". Metrics are defined once at config-creation time and
// shared by every span created from the config via the retained TracerConfigHandle. Every span
// lifecycle hook maintains per-span state: baggage round-trips through an in-memory map, span ids
// are generated per span, and context injection writes back into the Envoy-side span.
//
// Pinned test values:
//   - "null_span" as the operation name / child name makes StartSpan/SpawnChild return nil.
//   - Baggage keys equal the hook's parameter name (e.g. "operation" from SetOperation), except
//     SetTag/SetBaggage, which use the caller's key directly.
//   - The sampling reason matches Tracing::Reason's enumerators: NotTraceable, HealthCheck,
//     Sampling, ServiceForced, ClientForced.
//   - Context keys: "x-test-header" (read by StartSpan), "x-test-trace-id" (written by
//     InjectContext).
//   - Trace/span ids are "trace-{id}"/"span-{id}", id from one counter per tracer config. A child
//     shares its parent's trace id.
package main

import (
	"fmt"
	"strconv"
	"sync/atomic"

	sdk "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go"
	_ "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/abi"
	"github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/shared"
)

func init() {
	sdk.RegisterTracerConfigFactories(map[string]shared.TracerConfigFactory{
		"test_tracer": &configFactory{},
	})
}

func main() {}

var traceReasonStrings = map[shared.TraceReason]string{
	shared.TraceReasonNotTraceable:  "NotTraceable",
	shared.TraceReasonHealthCheck:   "HealthCheck",
	shared.TraceReasonSampling:      "Sampling",
	shared.TraceReasonServiceForced: "ServiceForced",
	shared.TraceReasonClientForced:  "ClientForced",
}

// tracerMetrics is shared by every span created from a config, so each lifecycle hook can report
// metrics back to Envoy's stats tree.
type tracerMetrics struct {
	handle          shared.TracerConfigHandle
	spansStarted    shared.MetricID
	spansFinished   shared.MetricID
	tagsSet         shared.MetricID
	childrenSpawned shared.MetricID
	nextID          atomic.Uint64
}

func newTracerMetrics(handle shared.TracerConfigHandle) (*tracerMetrics, error) {
	spansStarted, result := handle.DefineCounter("spans_started")
	if result != shared.MetricsSuccess {
		return nil, fmt.Errorf("failed to define spans_started counter: %v", result)
	}
	spansFinished, result := handle.DefineCounter("spans_finished")
	if result != shared.MetricsSuccess {
		return nil, fmt.Errorf("failed to define spans_finished counter: %v", result)
	}
	tagsSet, result := handle.DefineCounter("tags_set")
	if result != shared.MetricsSuccess {
		return nil, fmt.Errorf("failed to define tags_set counter: %v", result)
	}
	childrenSpawned, result := handle.DefineCounter("children_spawned")
	if result != shared.MetricsSuccess {
		return nil, fmt.Errorf("failed to define children_spawned counter: %v", result)
	}
	return &tracerMetrics{
		handle:          handle,
		spansStarted:    spansStarted,
		spansFinished:   spansFinished,
		tagsSet:         tagsSet,
		childrenSpawned: childrenSpawned,
	}, nil
}

type configFactory struct{}

func (f *configFactory) Create(handle shared.TracerConfigHandle,
	_ shared.UnsafeEnvoyBuffer) (shared.TracerConfig, error) {
	metrics, err := newTracerMetrics(handle)
	if err != nil {
		return nil, err
	}
	return &tracerConfig{metrics: metrics}, nil
}

// tracerConfig is shared across threads, so it holds no mutable state of its own beyond the
// metrics bundle, which is itself safe for concurrent use.
type tracerConfig struct {
	shared.EmptyTracerConfig
	metrics *tracerMetrics
}

func (c *tracerConfig) StartSpan(envoySpan shared.TracerSpanHandle, operationName shared.UnsafeEnvoyBuffer,
	traced bool, reason shared.TraceReason) shared.TracerSpan {
	operationNameStr := operationName.ToString()
	if operationNameStr == "null_span" {
		return nil
	}
	c.metrics.handle.IncrementCounterValue(c.metrics.spansStarted, 1)
	id := c.metrics.nextID.Add(1) - 1
	span := newTracerSpan(c.metrics, fmt.Sprintf("trace-%d", id), id)
	span.baggage["operation_name"] = operationNameStr
	span.baggage["traced"] = strconv.FormatBool(traced)
	span.baggage["reason"] = traceReasonStrings[reason]
	if value, ok := envoySpan.GetContextValue("x-test-header"); ok {
		span.baggage["x-test-header"] = value.ToString()
	}
	return span
}

type tracerSpan struct {
	shared.EmptyTracerSpan
	metrics *tracerMetrics
	id      uint64
	traceID string
	baggage map[string]string
}

func newTracerSpan(metrics *tracerMetrics, traceID string, id uint64) *tracerSpan {
	return &tracerSpan{
		metrics: metrics,
		id:      id,
		traceID: traceID,
		baggage: map[string]string{},
	}
}

func (s *tracerSpan) SetOperation(operation shared.UnsafeEnvoyBuffer) {
	s.baggage["operation"] = operation.ToString()
}

func (s *tracerSpan) SetTag(key, value shared.UnsafeEnvoyBuffer) {
	s.metrics.handle.IncrementCounterValue(s.metrics.tagsSet, 1)
	s.baggage[key.ToString()] = value.ToString()
}

func (s *tracerSpan) ReserveTags(tagsSize uint64) {
	s.baggage["size"] = strconv.FormatUint(tagsSize, 10)
}

func (s *tracerSpan) Log(timestampNs int64, event shared.UnsafeEnvoyBuffer) {
	s.baggage["timestamp_ns"] = strconv.FormatInt(timestampNs, 10)
	s.baggage["event"] = event.ToString()
}

func (s *tracerSpan) Finish() {
	s.metrics.handle.IncrementCounterValue(s.metrics.spansFinished, 1)
}

func (s *tracerSpan) InjectContext(envoySpan shared.TracerSpanHandle) {
	if traceID, ok := s.GetTraceID(); ok {
		envoySpan.SetContextValue("x-test-trace-id", traceID)
	}
}

func (s *tracerSpan) SpawnChild(name shared.UnsafeEnvoyBuffer, startTimeNs int64) shared.TracerSpan {
	nameStr := name.ToString()
	if nameStr == "null_span" {
		return nil
	}
	s.metrics.handle.IncrementCounterValue(s.metrics.childrenSpawned, 1)
	id := s.metrics.nextID.Add(1) - 1
	child := newTracerSpan(s.metrics, s.traceID, id)
	child.baggage["name"] = nameStr
	child.baggage["start_time_ns"] = strconv.FormatInt(startTimeNs, 10)
	return child
}

func (s *tracerSpan) SetSampled(sampled bool) {
	s.baggage["sampled"] = strconv.FormatBool(sampled)
}

// UseLocalDecision deliberately overrides the SDK's true default.
func (s *tracerSpan) UseLocalDecision() bool { return false }

func (s *tracerSpan) GetBaggage(key shared.UnsafeEnvoyBuffer) (string, bool) {
	value, ok := s.baggage[key.ToUnsafeString()]
	return value, ok
}

func (s *tracerSpan) SetBaggage(key, value shared.UnsafeEnvoyBuffer) {
	s.baggage[key.ToString()] = value.ToString()
}

func (s *tracerSpan) GetTraceID() (string, bool) { return s.traceID, true }

func (s *tracerSpan) GetSpanID() (string, bool) { return fmt.Sprintf("span-%d", s.id), true }
