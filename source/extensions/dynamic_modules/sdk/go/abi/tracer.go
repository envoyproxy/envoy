package abi

/*
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include "../../../abi/abi.h"
*/
import "C"

import (
	"runtime"
	"unsafe"

	sdk "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go"
	"github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/internal/recovery"
	"github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/shared"
)

////////////////////////////////////////////////////////////////////////////////////////////////////
// Tracer
////////////////////////////////////////////////////////////////////////////////////////////////////

// tracerConfigWrapper holds the per-config Go state that must stay alive for as long as Envoy
// keeps the in-module config pointer.
type tracerConfigWrapper struct {
	config shared.TracerConfig
}

// tracerSpanWrapper holds the per-span state. There is no handle field: shared.TracerSpanHandle is
// only ever constructed fresh as a call parameter to StartSpan/InjectContext (see
// dymTracerSpanHandle below), never stored.
type tracerSpanWrapper struct {
	span shared.TracerSpan
	// traceIDScratch and spanIDScratch keep GetTraceID/GetSpanID's returned bytes reachable from
	// the Go heap until the span is destroyed, per the ABI contract, even if the module computes a
	// fresh value on every call. GetBaggage has no such contract and needs no equivalent field.
	traceIDScratch string
	spanIDScratch  string
}

// tracerConfigManager keeps each tracerConfigWrapper alive for as long as Envoy holds the
// in-module config pointer and maps that pointer back to the wrapper.
var tracerConfigManager = newManager[tracerConfigWrapper]()

// tracerSpanManager does the same for spans.
var tracerSpanManager = newManager[tracerSpanWrapper]()

// dymTracerConfigHandle implements shared.TracerConfigHandle.
type dymTracerConfigHandle struct {
	hostConfigPtr C.envoy_dynamic_module_type_tracer_config_envoy_ptr
}

func (h *dymTracerConfigHandle) Log(level shared.LogLevel, format string, args ...any) {
	hostLog(level, format, args)
}

func (h *dymTracerConfigHandle) GetLogLevel() shared.LogLevel {
	return shared.LogLevel(C.envoy_dynamic_module_callback_get_log_level())
}

func (h *dymTracerConfigHandle) IsLogLevelEnabled(level shared.LogLevel) bool {
	return bool(C.envoy_dynamic_module_callback_log_enabled(
		(C.envoy_dynamic_module_type_log_level)(uint32(level)),
	))
}

func (h *dymTracerConfigHandle) DefineHistogram(name string,
	tagKeys ...string) (shared.MetricID, shared.MetricsResult) {
	tagKeyViews := stringArrayToModuleBufferSlice(tagKeys)
	var metricID C.size_t
	result := C.envoy_dynamic_module_callback_tracer_define_histogram(
		h.hostConfigPtr, stringToModuleBuffer(name), unsafe.SliceData(tagKeyViews),
		C.size_t(len(tagKeyViews)), &metricID)
	runtime.KeepAlive(name)
	runtime.KeepAlive(tagKeys)
	runtime.KeepAlive(tagKeyViews)
	return shared.MetricID(metricID), shared.MetricsResult(result)
}

func (h *dymTracerConfigHandle) DefineGauge(name string,
	tagKeys ...string) (shared.MetricID, shared.MetricsResult) {
	tagKeyViews := stringArrayToModuleBufferSlice(tagKeys)
	var metricID C.size_t
	result := C.envoy_dynamic_module_callback_tracer_define_gauge(
		h.hostConfigPtr, stringToModuleBuffer(name), unsafe.SliceData(tagKeyViews),
		C.size_t(len(tagKeyViews)), &metricID)
	runtime.KeepAlive(name)
	runtime.KeepAlive(tagKeys)
	runtime.KeepAlive(tagKeyViews)
	return shared.MetricID(metricID), shared.MetricsResult(result)
}

func (h *dymTracerConfigHandle) DefineCounter(name string,
	tagKeys ...string) (shared.MetricID, shared.MetricsResult) {
	tagKeyViews := stringArrayToModuleBufferSlice(tagKeys)
	var metricID C.size_t
	result := C.envoy_dynamic_module_callback_tracer_define_counter(
		h.hostConfigPtr, stringToModuleBuffer(name), unsafe.SliceData(tagKeyViews),
		C.size_t(len(tagKeyViews)), &metricID)
	runtime.KeepAlive(name)
	runtime.KeepAlive(tagKeys)
	runtime.KeepAlive(tagKeyViews)
	return shared.MetricID(metricID), shared.MetricsResult(result)
}

func (h *dymTracerConfigHandle) RecordHistogramValue(id shared.MetricID, value uint64,
	tagsValues ...string) shared.MetricsResult {
	tagValueViews := stringArrayToModuleBufferSlice(tagsValues)
	result := C.envoy_dynamic_module_callback_tracer_record_histogram_value(
		h.hostConfigPtr, C.size_t(uint64(id)), unsafe.SliceData(tagValueViews),
		C.size_t(len(tagValueViews)), C.uint64_t(value))
	runtime.KeepAlive(tagsValues)
	runtime.KeepAlive(tagValueViews)
	return shared.MetricsResult(result)
}

func (h *dymTracerConfigHandle) SetGaugeValue(id shared.MetricID, value uint64,
	tagsValues ...string) shared.MetricsResult {
	tagValueViews := stringArrayToModuleBufferSlice(tagsValues)
	result := C.envoy_dynamic_module_callback_tracer_set_gauge(
		h.hostConfigPtr, C.size_t(uint64(id)), unsafe.SliceData(tagValueViews),
		C.size_t(len(tagValueViews)), C.uint64_t(value))
	runtime.KeepAlive(tagsValues)
	runtime.KeepAlive(tagValueViews)
	return shared.MetricsResult(result)
}

func (h *dymTracerConfigHandle) IncrementCounterValue(id shared.MetricID, value uint64,
	tagsValues ...string) shared.MetricsResult {
	tagValueViews := stringArrayToModuleBufferSlice(tagsValues)
	result := C.envoy_dynamic_module_callback_tracer_increment_counter(
		h.hostConfigPtr, C.size_t(uint64(id)), unsafe.SliceData(tagValueViews),
		C.size_t(len(tagValueViews)), C.uint64_t(value))
	runtime.KeepAlive(tagsValues)
	runtime.KeepAlive(tagValueViews)
	return shared.MetricsResult(result)
}

// dymTracerSpanHandle implements shared.TracerSpanHandle. It is constructed fresh, as a local
// variable, only inside the start_span and span_inject_context glue below, never stored on
// tracerSpanWrapper: the ABI only supplies a span_envoy_ptr for the duration of those two calls.
type dymTracerSpanHandle struct {
	hostSpanPtr C.envoy_dynamic_module_type_tracer_span_envoy_ptr
}

func (h *dymTracerSpanHandle) Log(level shared.LogLevel, format string, args ...any) {
	hostLog(level, format, args)
}

func (h *dymTracerSpanHandle) GetLogLevel() shared.LogLevel {
	return shared.LogLevel(C.envoy_dynamic_module_callback_get_log_level())
}

func (h *dymTracerSpanHandle) IsLogLevelEnabled(level shared.LogLevel) bool {
	return bool(C.envoy_dynamic_module_callback_log_enabled(
		(C.envoy_dynamic_module_type_log_level)(uint32(level)),
	))
}

func (h *dymTracerSpanHandle) GetContextValue(key string) (string, bool) {
	var valueOut C.envoy_dynamic_module_type_envoy_buffer
	found := C.envoy_dynamic_module_callback_tracer_get_trace_context_value(
		h.hostSpanPtr, stringToModuleBuffer(key), &valueOut)
	runtime.KeepAlive(key)
	return envoyBufferToGoString(valueOut, found)
}

func (h *dymTracerSpanHandle) SetContextValue(key, value string) {
	C.envoy_dynamic_module_callback_tracer_set_trace_context_value(
		h.hostSpanPtr, stringToModuleBuffer(key), stringToModuleBuffer(value))
	runtime.KeepAlive(key)
	runtime.KeepAlive(value)
}

func (h *dymTracerSpanHandle) RemoveContextValue(key string) {
	C.envoy_dynamic_module_callback_tracer_remove_trace_context_value(h.hostSpanPtr, stringToModuleBuffer(key))
	runtime.KeepAlive(key)
}

func (h *dymTracerSpanHandle) GetProtocol() (string, bool) {
	var valueOut C.envoy_dynamic_module_type_envoy_buffer
	found := C.envoy_dynamic_module_callback_tracer_get_trace_context_protocol(h.hostSpanPtr, &valueOut)
	return envoyBufferToGoString(valueOut, found)
}

func (h *dymTracerSpanHandle) GetHost() (string, bool) {
	var valueOut C.envoy_dynamic_module_type_envoy_buffer
	found := C.envoy_dynamic_module_callback_tracer_get_trace_context_host(h.hostSpanPtr, &valueOut)
	return envoyBufferToGoString(valueOut, found)
}

func (h *dymTracerSpanHandle) GetPath() (string, bool) {
	var valueOut C.envoy_dynamic_module_type_envoy_buffer
	found := C.envoy_dynamic_module_callback_tracer_get_trace_context_path(h.hostSpanPtr, &valueOut)
	return envoyBufferToGoString(valueOut, found)
}

func (h *dymTracerSpanHandle) GetMethod() (string, bool) {
	var valueOut C.envoy_dynamic_module_type_envoy_buffer
	found := C.envoy_dynamic_module_callback_tracer_get_trace_context_method(h.hostSpanPtr, &valueOut)
	return envoyBufferToGoString(valueOut, found)
}

func envoyBufferToGoString(buf C.envoy_dynamic_module_type_envoy_buffer, found C.bool) (string, bool) {
	if !bool(found) {
		return "", false
	}
	return C.GoStringN((*C.char)(unsafe.Pointer(buf.ptr)), C.int(buf.length)), true
}

//export envoy_dynamic_module_on_tracer_config_new
func envoy_dynamic_module_on_tracer_config_new(
	hostConfigPtr C.envoy_dynamic_module_type_tracer_config_envoy_ptr,
	name C.envoy_dynamic_module_type_envoy_buffer,
	config C.envoy_dynamic_module_type_envoy_buffer,
) (modulePtr C.envoy_dynamic_module_type_tracer_config_module_ptr) {
	defer recovery.Export("envoy_dynamic_module_on_tracer_config_new", nil, &modulePtr)
	nameString := envoyBufferToStringUnsafe(name)
	configBuffer := envoyBufferToUnsafeEnvoyBuffer(config)

	configHandle := &dymTracerConfigHandle{hostConfigPtr: hostConfigPtr}
	tracerConfig, err := sdk.NewTracerConfig(configHandle, nameString, configBuffer)
	if err != nil {
		configHandle.Log(shared.LogLevelWarn,
			"Failed to load tracer configuration for %q: %v", nameString, err)
		return nil
	}
	if tracerConfig == nil {
		configHandle.Log(shared.LogLevelWarn,
			"Failed to load tracer configuration for %q: config is nil", nameString)
		return nil
	}

	configPtr := tracerConfigManager.record(&tracerConfigWrapper{
		config: tracerConfig,
	})
	return C.envoy_dynamic_module_type_tracer_config_module_ptr(configPtr)
}

//export envoy_dynamic_module_on_tracer_config_destroy
func envoy_dynamic_module_on_tracer_config_destroy(
	configPtr C.envoy_dynamic_module_type_tracer_config_module_ptr,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_tracer_config_destroy")
	configWrapper := tracerConfigManager.unwrap(unsafe.Pointer(configPtr))
	if configWrapper == nil {
		return
	}
	configWrapper.config.OnDestroy()
	tracerConfigManager.remove(unsafe.Pointer(configPtr))
}

//export envoy_dynamic_module_on_tracer_start_span
func envoy_dynamic_module_on_tracer_start_span(
	configPtr C.envoy_dynamic_module_type_tracer_config_module_ptr,
	spanEnvoyPtr C.envoy_dynamic_module_type_tracer_span_envoy_ptr,
	operationName C.envoy_dynamic_module_type_envoy_buffer,
	traced C.bool,
	reason C.envoy_dynamic_module_type_trace_reason,
) (modulePtr C.envoy_dynamic_module_type_tracer_span_module_ptr) {
	defer recovery.Export("envoy_dynamic_module_on_tracer_start_span", nil, &modulePtr)
	configWrapper := tracerConfigManager.unwrap(unsafe.Pointer(configPtr))
	if configWrapper == nil {
		return nil
	}
	// envoySpanHandle is a call parameter only: it is not stored anywhere past this call.
	envoySpanHandle := &dymTracerSpanHandle{hostSpanPtr: spanEnvoyPtr}
	span := configWrapper.config.StartSpan(envoySpanHandle, envoyBufferToUnsafeEnvoyBuffer(operationName),
		bool(traced), shared.TraceReason(reason))
	if span == nil {
		return nil
	}
	spanPtr := tracerSpanManager.record(&tracerSpanWrapper{span: span})
	return C.envoy_dynamic_module_type_tracer_span_module_ptr(spanPtr)
}

//export envoy_dynamic_module_on_tracer_span_set_operation
func envoy_dynamic_module_on_tracer_span_set_operation(
	spanPtr C.envoy_dynamic_module_type_tracer_span_module_ptr,
	operation C.envoy_dynamic_module_type_envoy_buffer,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_tracer_span_set_operation")
	wrapper := tracerSpanManager.unwrap(unsafe.Pointer(spanPtr))
	if wrapper == nil {
		return
	}
	wrapper.span.SetOperation(envoyBufferToUnsafeEnvoyBuffer(operation))
}

//export envoy_dynamic_module_on_tracer_span_set_tag
func envoy_dynamic_module_on_tracer_span_set_tag(
	spanPtr C.envoy_dynamic_module_type_tracer_span_module_ptr,
	key, value C.envoy_dynamic_module_type_envoy_buffer,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_tracer_span_set_tag")
	wrapper := tracerSpanManager.unwrap(unsafe.Pointer(spanPtr))
	if wrapper == nil {
		return
	}
	wrapper.span.SetTag(envoyBufferToUnsafeEnvoyBuffer(key), envoyBufferToUnsafeEnvoyBuffer(value))
}

//export envoy_dynamic_module_on_tracer_span_reserve_tags
func envoy_dynamic_module_on_tracer_span_reserve_tags(
	spanPtr C.envoy_dynamic_module_type_tracer_span_module_ptr,
	tagsSize C.size_t,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_tracer_span_reserve_tags")
	wrapper := tracerSpanManager.unwrap(unsafe.Pointer(spanPtr))
	if wrapper == nil {
		return
	}
	wrapper.span.ReserveTags(uint64(tagsSize))
}

//export envoy_dynamic_module_on_tracer_span_log
func envoy_dynamic_module_on_tracer_span_log(
	spanPtr C.envoy_dynamic_module_type_tracer_span_module_ptr,
	timestampNs C.int64_t,
	event C.envoy_dynamic_module_type_envoy_buffer,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_tracer_span_log")
	wrapper := tracerSpanManager.unwrap(unsafe.Pointer(spanPtr))
	if wrapper == nil {
		return
	}
	wrapper.span.Log(int64(timestampNs), envoyBufferToUnsafeEnvoyBuffer(event))
}

//export envoy_dynamic_module_on_tracer_span_finish
func envoy_dynamic_module_on_tracer_span_finish(
	spanPtr C.envoy_dynamic_module_type_tracer_span_module_ptr,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_tracer_span_finish")
	wrapper := tracerSpanManager.unwrap(unsafe.Pointer(spanPtr))
	if wrapper == nil {
		return
	}
	wrapper.span.Finish()
}

//export envoy_dynamic_module_on_tracer_span_inject_context
func envoy_dynamic_module_on_tracer_span_inject_context(
	spanPtr C.envoy_dynamic_module_type_tracer_span_module_ptr,
	spanEnvoyPtr C.envoy_dynamic_module_type_tracer_span_envoy_ptr,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_tracer_span_inject_context")
	wrapper := tracerSpanManager.unwrap(unsafe.Pointer(spanPtr))
	if wrapper == nil {
		return
	}
	envoySpanHandle := &dymTracerSpanHandle{hostSpanPtr: spanEnvoyPtr}
	wrapper.span.InjectContext(envoySpanHandle)
}

//export envoy_dynamic_module_on_tracer_span_spawn_child
func envoy_dynamic_module_on_tracer_span_spawn_child(
	spanPtr C.envoy_dynamic_module_type_tracer_span_module_ptr,
	name C.envoy_dynamic_module_type_envoy_buffer,
	startTimeNs C.int64_t,
) (childPtr C.envoy_dynamic_module_type_tracer_span_module_ptr) {
	defer recovery.Export("envoy_dynamic_module_on_tracer_span_spawn_child", nil, &childPtr)
	wrapper := tracerSpanManager.unwrap(unsafe.Pointer(spanPtr))
	if wrapper == nil {
		return nil
	}
	child := wrapper.span.SpawnChild(envoyBufferToUnsafeEnvoyBuffer(name), int64(startTimeNs))
	if child == nil {
		return nil
	}
	newPtr := tracerSpanManager.record(&tracerSpanWrapper{span: child})
	return C.envoy_dynamic_module_type_tracer_span_module_ptr(newPtr)
}

//export envoy_dynamic_module_on_tracer_span_set_sampled
func envoy_dynamic_module_on_tracer_span_set_sampled(
	spanPtr C.envoy_dynamic_module_type_tracer_span_module_ptr,
	sampled C.bool,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_tracer_span_set_sampled")
	wrapper := tracerSpanManager.unwrap(unsafe.Pointer(spanPtr))
	if wrapper == nil {
		return
	}
	wrapper.span.SetSampled(bool(sampled))
}

//export envoy_dynamic_module_on_tracer_span_use_local_decision
func envoy_dynamic_module_on_tracer_span_use_local_decision(
	spanPtr C.envoy_dynamic_module_type_tracer_span_module_ptr,
) (useLocal C.bool) {
	defer recovery.Export("envoy_dynamic_module_on_tracer_span_use_local_decision", C.bool(true), &useLocal)
	wrapper := tracerSpanManager.unwrap(unsafe.Pointer(spanPtr))
	if wrapper == nil {
		return C.bool(true)
	}
	return C.bool(wrapper.span.UseLocalDecision())
}

//export envoy_dynamic_module_on_tracer_span_get_baggage
func envoy_dynamic_module_on_tracer_span_get_baggage(
	spanPtr C.envoy_dynamic_module_type_tracer_span_module_ptr,
	key C.envoy_dynamic_module_type_envoy_buffer,
	valueOut *C.envoy_dynamic_module_type_module_buffer,
) (found C.bool) {
	defer recovery.Export("envoy_dynamic_module_on_tracer_span_get_baggage", C.bool(false), &found)
	wrapper := tracerSpanManager.unwrap(unsafe.Pointer(spanPtr))
	if wrapper == nil {
		return C.bool(false)
	}
	value, ok := wrapper.span.GetBaggage(envoyBufferToUnsafeEnvoyBuffer(key))
	if !ok {
		return C.bool(false)
	}
	// GetBaggage's contract only requires the value to stay valid for the duration of this call,
	// so handing Envoy the string's own bytes directly, without retaining them on the wrapper, is
	// enough.
	*valueOut = stringToModuleBuffer(value)
	return C.bool(true)
}

//export envoy_dynamic_module_on_tracer_span_set_baggage
func envoy_dynamic_module_on_tracer_span_set_baggage(
	spanPtr C.envoy_dynamic_module_type_tracer_span_module_ptr,
	key, value C.envoy_dynamic_module_type_envoy_buffer,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_tracer_span_set_baggage")
	wrapper := tracerSpanManager.unwrap(unsafe.Pointer(spanPtr))
	if wrapper == nil {
		return
	}
	wrapper.span.SetBaggage(envoyBufferToUnsafeEnvoyBuffer(key), envoyBufferToUnsafeEnvoyBuffer(value))
}

//export envoy_dynamic_module_on_tracer_span_get_trace_id
func envoy_dynamic_module_on_tracer_span_get_trace_id(
	spanPtr C.envoy_dynamic_module_type_tracer_span_module_ptr,
	valueOut *C.envoy_dynamic_module_type_module_buffer,
) (found C.bool) {
	defer recovery.Export("envoy_dynamic_module_on_tracer_span_get_trace_id", C.bool(false), &found)
	wrapper := tracerSpanManager.unwrap(unsafe.Pointer(spanPtr))
	if wrapper == nil {
		return C.bool(false)
	}
	traceID, ok := wrapper.span.GetTraceID()
	if !ok {
		return C.bool(false)
	}
	wrapper.traceIDScratch = traceID
	*valueOut = stringToModuleBuffer(wrapper.traceIDScratch)
	return C.bool(true)
}

//export envoy_dynamic_module_on_tracer_span_get_span_id
func envoy_dynamic_module_on_tracer_span_get_span_id(
	spanPtr C.envoy_dynamic_module_type_tracer_span_module_ptr,
	valueOut *C.envoy_dynamic_module_type_module_buffer,
) (found C.bool) {
	defer recovery.Export("envoy_dynamic_module_on_tracer_span_get_span_id", C.bool(false), &found)
	wrapper := tracerSpanManager.unwrap(unsafe.Pointer(spanPtr))
	if wrapper == nil {
		return C.bool(false)
	}
	spanID, ok := wrapper.span.GetSpanID()
	if !ok {
		return C.bool(false)
	}
	wrapper.spanIDScratch = spanID
	*valueOut = stringToModuleBuffer(wrapper.spanIDScratch)
	return C.bool(true)
}

//export envoy_dynamic_module_on_tracer_span_destroy
func envoy_dynamic_module_on_tracer_span_destroy(
	spanPtr C.envoy_dynamic_module_type_tracer_span_module_ptr,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_tracer_span_destroy")
	tracerSpanManager.remove(unsafe.Pointer(spanPtr))
}
