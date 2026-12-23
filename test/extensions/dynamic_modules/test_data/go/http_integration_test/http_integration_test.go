package main

import (
	"encoding/json"
	"runtime"

	sdk "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go"
	_ "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/abi"
	"github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/shared"

	"fmt"
	"strconv"
	"strings"
	"sync/atomic"
	"time"
	"weak"
)

func init() {
	sdk.RegisterHttpFilterConfigFactories(map[string]shared.HttpFilterConfigFactory{
		"passthrough":                  &PassthroughConfigFactory{},
		"filter_new_panic":             &FilterNewPanicConfigFactory{},
		"filter_new_nil":               &FilterNewNilConfigFactory{},
		"filter_new_nil_set_data":      &SetDataOnCreateConfigFactory{outcome: "nil"},
		"filter_new_panic_set_data":    &SetDataOnCreateConfigFactory{outcome: "panic"},
		"filter_new_set_data":          &SetDataOnCreateConfigFactory{outcome: "filter"},
		"failed_create_data_reader":    &FailedCreateDataReaderConfigFactory{},
		"local_reply_response_headers": &LocalReplyResponseHeadersConfigFactory{},
		"header_callbacks_on_creation": &HeaderCallbacksOnCreationConfigFactory{},
		"header_callbacks":             &HeaderCallbacksConfigFactory{},
		"per_route_config":             &PerRouteConfigFactory{},
		"body_callbacks":               &BodyCallbacksConfigFactory{},
		"http_callouts":                &HttpCalloutsConfigFactory{},
		"send_response":                &SendResponseConfigFactory{},
		"http_filter_scheduler":        &HttpFilterSchedulerConfigFactory{},
		"span_across_callbacks":        &SpanAcrossCallbacksConfigFactory{},
		"fake_external_cache":          &FakeExternalCacheConfigFactory{},
		"stats_callbacks":              &StatsCallbacksConfigFactory{},
		"stream_timing":                &StreamTimingConfigFactory{},
		"upstream_connection_attempts": &UpstreamConnectionAttemptsConfigFactory{},
		"streaming_terminal_filter":    &StreamingTerminalConfigFactory{},
		"buffer_limit_filter":          &BufferLimitConfigFactory{},
		"http_stream_basic":            &HttpStreamBasicConfigFactory{},
		"http_stream_bidirectional":    &HttpStreamBidirectionalConfigFactory{},
		"upstream_reset":               &UpstreamResetConfigFactory{},
		"http_config_scheduler":        &ConfigSchedulerConfigFactory{},
		"http_config_callout":          &HttpConfigCalloutConfigFactory{},
		"http_config_stream":           &HttpConfigStreamConfigFactory{},
		"http_struct_config":           &HttpStructConfigFactory{},
		"list_metadata_callbacks":      &ListMetadataCallbacksConfigFactory{},
		"log_level":                    &LogLevelConfigFactory{},
		"runtime_values":               &RuntimeValuesConfigFactory{},
		"generic_secret_callbacks":     &GenericSecretCallbacksConfigFactory{},
		"filter_state_object_recreate": &FilterStateObjectRecreateConfigFactory{},
		"load_shed_point":              &LoadShedPointConfigFactory{},
		"throw_in_hook":                &PanicInHookConfigFactory{},
		"panic_in_destroy":             &PanicInDestroyConfigFactory{},
	})
}

func main() {} //nolint:all

// -----------------------------------------------------------------------------
// ConfigScheduler
// -----------------------------------------------------------------------------

type ConfigSchedulerConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *ConfigSchedulerConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	// Simulate async config update.
	// In the Go SDK, we don't have an explicit scheduler for the config object,
	// but we can spawn a goroutine that updates a shared state.
	// This mimics the Rust test's "http_config_scheduler" logic.
	sharedStatus := new(atomic.Bool)
	sharedStatus.Store(false)

	handle.GetScheduler().Schedule(func() {
		time.Sleep(100 * time.Millisecond)
		sharedStatus.Store(true)
	})

	return &ConfigSchedulerFilterFactory{sharedStatus: sharedStatus}, nil
}

type ConfigSchedulerFilterFactory struct {
	shared.EmptyHttpFilterFactory
	sharedStatus *atomic.Bool
}

func (f *ConfigSchedulerFilterFactory) OnDestroy() {
	runtime.GC()
}

func (f *ConfigSchedulerFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &ConfigSchedulerFilter{sharedStatus: f.sharedStatus}
}

type ConfigSchedulerFilter struct {
	shared.EmptyHttpFilter
	sharedStatus *atomic.Bool
}

func (p *ConfigSchedulerFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	if p.sharedStatus.Load() {
		headers.Set("x-test-status", "true")
	} else {
		headers.Set("x-test-status", "false")
	}
	return shared.HeadersStatusContinue
}

// -----------------------------------------------------------------------------
// Passthrough
// -----------------------------------------------------------------------------

// LocalReplyResponseHeadersConfigFactory builds a filter that only records that its
// response-headers callback ran. Used to check that the callback still fires when the response is a
// local reply the module did not send, such as a `direct_response` route.
type LocalReplyResponseHeadersConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *LocalReplyResponseHeadersConfigFactory) Create(_ shared.HttpFilterConfigHandle,
	_ []byte) (shared.HttpFilterFactory, error) {
	return &LocalReplyResponseHeadersFilterFactory{}, nil
}

type LocalReplyResponseHeadersFilterFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *LocalReplyResponseHeadersFilterFactory) Create(shared.HttpFilterHandle) shared.HttpFilter {
	return &LocalReplyResponseHeadersFilter{}
}

type LocalReplyResponseHeadersFilter struct {
	shared.EmptyHttpFilter
}

func (f *LocalReplyResponseHeadersFilter) OnResponseHeaders(headers shared.HeaderMap,
	_ bool) shared.HeadersStatus {
	headers.Set("on-response-headers", "called")
	return shared.HeadersStatusContinue
}

type PassthroughConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *PassthroughConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &PassthroughFilterFactory{}, nil
}

type PassthroughFilterFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *PassthroughFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	// Log test
	handle.Log(shared.LogLevelTrace, "new_http_filter called")
	handle.Log(shared.LogLevelDebug, "new_http_filter called")
	handle.Log(shared.LogLevelInfo, "new_http_filter called")
	handle.Log(shared.LogLevelWarn, "new_http_filter called")
	handle.Log(shared.LogLevelError, "new_http_filter called")
	handle.Log(shared.LogLevelCritical, "new_http_filter called")
	return &PassthroughFilter{handle: handle}
}

type PassthroughFilter struct {
	shared.EmptyHttpFilter
	handle shared.HttpFilterHandle
}

func (p *PassthroughFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	p.handle.Log(shared.LogLevelTrace, "on_request_headers called")
	p.handle.Log(shared.LogLevelDebug, "on_request_headers called")
	p.handle.Log(shared.LogLevelInfo, "on_request_headers called")
	p.handle.Log(shared.LogLevelWarn, "on_request_headers called")
	p.handle.Log(shared.LogLevelError, "on_request_headers called")
	p.handle.Log(shared.LogLevelCritical, "on_request_headers called")
	return shared.HeadersStatusContinue
}

// -----------------------------------------------------------------------------
// FilterNewPanic
// -----------------------------------------------------------------------------

// FilterNewPanicConfigFactory exercises the Go SDK panic barrier. Its filter constructor panics, so
// on_http_filter_new recovers the panic, returns a null filter, and Envoy fails the request closed
// with a 500 instead of aborting the process.
type FilterNewPanicConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *FilterNewPanicConfigFactory) Create(shared.HttpFilterConfigHandle,
	[]byte) (shared.HttpFilterFactory, error) {
	return &FilterNewPanicFilterFactory{}, nil
}

type FilterNewPanicFilterFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *FilterNewPanicFilterFactory) Create(shared.HttpFilterHandle) shared.HttpFilter {
	panic("filter constructor failed on purpose")
}

// FilterNewNilConfigFactory builds a filter factory whose Create returns nil for every stream.
type FilterNewNilConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *FilterNewNilConfigFactory) Create(shared.HttpFilterConfigHandle,
	[]byte) (shared.HttpFilterFactory, error) {
	return &FilterNewNilFilterFactory{}, nil
}

type FilterNewNilFilterFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *FilterNewNilFilterFactory) Create(shared.HttpFilterHandle) shared.HttpFilter {
	return nil
}

// createDataKey is the shared data key a SetDataOnCreate filter stores in Create.
const createDataKey = "create_data"

// createDataAddress holds the value SetData wrote under createDataKey, which the reader filter
// points the key back at. Every SetDataOnCreate Create overwrites it before it returns or panics.
var createDataAddress atomic.Value

// SetDataOnCreateConfigFactory builds a filter factory whose Create stores shared data and then
// returns nil, panics or returns a filter, as outcome says.
type SetDataOnCreateConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
	outcome string
}

func (f *SetDataOnCreateConfigFactory) Create(shared.HttpFilterConfigHandle,
	[]byte) (shared.HttpFilterFactory, error) {
	return &SetDataOnCreateFilterFactory{outcome: f.outcome}, nil
}

type SetDataOnCreateFilterFactory struct {
	shared.EmptyHttpFilterFactory
	outcome string
}

func (f *SetDataOnCreateFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	handle.SetData(createDataKey, "stored by Create")
	address, _ := handle.GetMetadataString(shared.MetadataSourceTypeDynamic,
		"composer.shared_data", createDataKey)
	createDataAddress.Store(address.ToString())
	switch f.outcome {
	case "nil":
		return nil
	case "panic":
		panic("filter constructor failed on purpose after SetData")
	}
	return &shared.EmptyHttpFilter{}
}

// FailedCreateDataReaderConfigFactory builds a filter that reports on the response what a
// SetDataOnCreate filter on the same stream left under createDataKey.
type FailedCreateDataReaderConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *FailedCreateDataReaderConfigFactory) Create(shared.HttpFilterConfigHandle,
	[]byte) (shared.HttpFilterFactory, error) {
	return &FailedCreateDataReaderFilterFactory{}, nil
}

type FailedCreateDataReaderFilterFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *FailedCreateDataReaderFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &FailedCreateDataReaderFilter{handle: handle}
}

type FailedCreateDataReaderFilter struct {
	shared.EmptyHttpFilter
	handle shared.HttpFilterHandle
}

func (f *FailedCreateDataReaderFilter) OnResponseHeaders(headers shared.HeaderMap,
	_ bool) shared.HeadersStatus {
	key := "blank"
	if value, found := f.handle.GetMetadataString(shared.MetadataSourceTypeDynamic,
		"composer.shared_data", createDataKey); found && value.ToUnsafeString() != "" {
		key = "set"
	}
	// Point the key back at the address SetData wrote, so GetData finds the data only while the
	// SDK still holds it.
	address, _ := createDataAddress.Load().(string)
	f.handle.SetMetadata("composer.shared_data", createDataKey, address)
	data := "absent"
	if f.handle.GetData(createDataKey) != nil {
		data = "present"
	}
	headers.Set("create-data-key", key)
	headers.Set("create-data", data)
	return shared.HeadersStatusContinue
}

// -----------------------------------------------------------------------------
// PanicInHook
// -----------------------------------------------------------------------------

// PanicInHookConfigFactory is the Go counterpart of the C++ module's throw_in_hook filter, and is
// registered under the same name so that both run the same tests. Its filter panics in the hook
// that the configuration names. The comment on the C++ ThrowInHookFilter describes the
// configurations and the counters.
type PanicInHookConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *PanicInHookConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	afterPanic, result := handle.DefineCounter("throw_in_hook_after_throw_total")
	assertEq(result, shared.MetricsSuccess, "after_throw")
	destroyed, result := handle.DefineCounter("throw_in_hook_destroyed_total")
	assertEq(result, shared.MetricsSuccess, "destroyed")
	held, result := handle.DefineCounter("throw_in_hook_held_total")
	assertEq(result, shared.MetricsSuccess, "held")
	return &PanicInHookFilterFactory{
		hook: string(config), afterPanic: afterPanic, destroyed: destroyed, held: held}, nil
}

type PanicInHookFilterFactory struct {
	shared.EmptyHttpFilterFactory
	hook       string
	afterPanic shared.MetricID
	destroyed  shared.MetricID
	held       shared.MetricID
}

func (f *PanicInHookFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &PanicInHookFilter{handle: handle, config: f}
}

type PanicInHookFilter struct {
	handle   shared.HttpFilterHandle
	config   *PanicInHookFilterFactory
	panicked bool
	off      bool
	streamID uint64
}

func (p *PanicInHookFilter) reached(hook string) {
	if p.off {
		return
	}
	if p.panicked {
		p.handle.IncrementCounterValue(p.config.afterPanic, 1)
	}
	if hook == p.config.hook {
		p.panicked = true
		panic("throw_in_hook: panicked on purpose")
	}
}

func (p *PanicInHookFilter) resetCalloutStream() {
	if p.streamID != 0 {
		p.handle.ResetHttpStream(p.streamID)
	}
}

// holds says whether the filter stops the hook that calls it, for the configurations that hold a
// part of the stream until the high watermark hook.
func (p *PanicInHookFilter) holds(hooks ...string) bool {
	for _, hook := range hooks {
		if hook == p.config.hook && !p.off {
			p.handle.IncrementCounterValue(p.config.held, 1)
			return true
		}
	}
	return false
}

func (p *PanicInHookFilter) OnRequestHeaders(headers shared.HeaderMap,
	_ bool) shared.HeadersStatus {
	if headers.GetOne("throw-in-hook").ToUnsafeString() == "off" {
		p.off = true
		return shared.HeadersStatusContinue
	}
	p.reached("request_headers")
	hook := p.config.hook
	resetsStream := strings.HasPrefix(hook, "http_stream_reset_in_")
	switch {
	case hook == "scheduled":
		p.handle.GetScheduler().Schedule(func() { p.reached("scheduled") })
		return shared.HeadersStatusStop
	case hook == "http_callout_done":
		p.handle.HttpCallout("cluster_0", [][2]string{
			{":method", "GET"}, {":path", "/callout"}, {":authority", "callout"}}, nil, 5000, p)
		return shared.HeadersStatusStop
	case strings.HasPrefix(hook, "http_stream_"):
		cluster := "cluster_0"
		if strings.HasPrefix(hook, "http_stream_reset_in_watermark") {
			cluster = "cluster_1"
		}
		_, p.streamID = p.handle.StartHttpStream(cluster, [][2]string{
			{":method", "POST"}, {":path", "/stream"}, {":authority", "callout"}},
			nil, !resetsStream, 5000, p)
		if !resetsStream {
			return shared.HeadersStatusStop
		}
	}
	switch hook {
	case "http_stream_reset_in_request_headers":
		p.resetCalloutStream()
	case "downstream_watermark", "http_stream_reset_in_watermark",
		"http_stream_reset_in_watermark_then_continue", "continue_response_in_watermark":
		p.handle.SetDownstreamWatermarkCallbacks(p)
	case "request_headers_after_local_reply", "local_reply",
		"http_stream_reset_in_own_local_reply", "http_stream_reset_in_own_local_reply_and_reset":
		p.handle.SendLocalResponse(403, nil, []byte("denied"), "throw_in_hook_denied")
		p.reached("request_headers_after_local_reply")
	}
	return shared.HeadersStatusContinue
}

func (p *PanicInHookFilter) OnRequestBody(shared.BodyBuffer, bool) shared.BodyStatus {
	p.reached("request_body")
	if p.holds("http_stream_reset_in_watermark_then_continue") {
		return shared.BodyStatusStopAndBuffer
	}
	return shared.BodyStatusContinue
}

func (p *PanicInHookFilter) OnRequestTrailers(shared.HeaderMap) shared.TrailersStatus {
	p.reached("request_trailers")
	return shared.TrailersStatusContinue
}

func (p *PanicInHookFilter) OnResponseHeaders(shared.HeaderMap, bool) shared.HeadersStatus {
	p.reached("response_headers")
	if p.holds("http_stream_reset_in_watermark_then_continue", "continue_response_in_watermark") {
		return shared.HeadersStatusStop
	}
	return shared.HeadersStatusContinue
}

func (p *PanicInHookFilter) OnResponseBody(shared.BodyBuffer, bool) shared.BodyStatus {
	p.reached("response_body")
	return shared.BodyStatusContinue
}

func (p *PanicInHookFilter) OnResponseTrailers(shared.HeaderMap) shared.TrailersStatus {
	p.reached("response_trailers")
	return shared.TrailersStatusContinue
}

func (p *PanicInHookFilter) OnLocalReply(uint32, shared.UnsafeEnvoyBuffer,
	bool) shared.LocalReplyStatus {
	p.reached("local_reply")
	switch p.config.hook {
	case "http_stream_reset_in_local_reply", "http_stream_reset_in_own_local_reply":
		p.resetCalloutStream()
	case "http_stream_reset_in_own_local_reply_and_reset":
		p.resetCalloutStream()
		return shared.LocalReplyStatusContinueAndResetStream
	}
	return shared.LocalReplyStatusContinue
}

func (p *PanicInHookFilter) OnAboveWriteBufferHighWatermark() {
	p.reached("downstream_watermark")
	switch p.config.hook {
	case "http_stream_reset_in_watermark":
		p.resetCalloutStream()
	case "http_stream_reset_in_watermark_then_continue":
		p.resetCalloutStream()
		p.handle.ContinueRequest()
		p.handle.ContinueResponse()
		p.handle.SendResponseHeaders([][2]string{{":status", "200"}}, false)
		p.handle.SendResponseData([]byte("late"), false)
		p.handle.SendResponseTrailers([][2]string{{"late", "true"}})
		p.handle.SendLocalResponse(200, nil, []byte("late"), "late")
		p.handle.RecreateStream(nil)
	case "continue_response_in_watermark":
		p.handle.ContinueResponse()
	}
}

func (p *PanicInHookFilter) OnBelowWriteBufferLowWatermark() {}

func (p *PanicInHookFilter) OnHttpCalloutDone(uint64, shared.HttpCalloutResult,
	[][2]shared.UnsafeEnvoyBuffer, []shared.UnsafeEnvoyBuffer) {
	p.reached("http_callout_done")
}

func (p *PanicInHookFilter) OnHttpStreamHeaders(uint64, [][2]shared.UnsafeEnvoyBuffer, bool) {
	p.reached("http_stream_headers")
}

func (p *PanicInHookFilter) OnHttpStreamData(uint64, []shared.UnsafeEnvoyBuffer, bool) {
	p.reached("http_stream_data")
}

func (p *PanicInHookFilter) OnHttpStreamTrailers(uint64, [][2]shared.UnsafeEnvoyBuffer) {
	p.reached("http_stream_trailers")
}

func (p *PanicInHookFilter) OnHttpStreamComplete(uint64) {
	p.reached("http_stream_complete")
}

func (p *PanicInHookFilter) OnHttpStreamReset(uint64, shared.HttpStreamResetReason) {
	p.streamID = 0
	// The hooks that reset the stream name where they do it, and the reset hook panics for each.
	if strings.HasPrefix(p.config.hook, "http_stream_reset_in_") {
		p.reached(p.config.hook)
	}
}

func (p *PanicInHookFilter) OnStreamComplete() {
	p.reached("stream_complete")
}

func (p *PanicInHookFilter) OnDestroy() {
	p.handle.IncrementCounterValue(p.config.destroyed, 1)
	// Force the GC to release the scheduler and related C resources.
	runtime.GC()
}

// PanicInDestroyConfigFactory builds a filter whose OnDestroy panics, and whose response says
// whether the filter of the previous stream has been released since.
type PanicInDestroyConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *PanicInDestroyConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	_ []byte) (shared.HttpFilterFactory, error) {
	destroyed, result := handle.DefineCounter("panic_in_destroy_total")
	assertEq(result, shared.MetricsSuccess, "destroyed")
	return &PanicInDestroyFilterFactory{destroyed: destroyed}, nil
}

type PanicInDestroyFilterFactory struct {
	shared.EmptyHttpFilterFactory
	destroyed shared.MetricID
	// The test sends its streams one at a time on one worker, so this needs no lock.
	previous *weak.Pointer[PanicInDestroyFilter]
}

func (f *PanicInDestroyFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	filter := &PanicInDestroyFilter{handle: handle, destroyed: f.destroyed, previous: "none"}
	if f.previous != nil {
		runtime.GC()
		filter.previous = "released"
		if f.previous.Value() != nil {
			filter.previous = "leaked"
		}
	}
	pointer := weak.Make(filter)
	f.previous = &pointer
	return filter
}

type PanicInDestroyFilter struct {
	shared.EmptyHttpFilter
	handle    shared.HttpFilterHandle
	destroyed shared.MetricID
	previous  string
}

func (p *PanicInDestroyFilter) OnRequestHeaders(shared.HeaderMap, bool) shared.HeadersStatus {
	p.handle.SendLocalResponse(200, [][2]string{{"previous-filter", p.previous}}, nil, "")
	return shared.HeadersStatusStop
}

func (p *PanicInDestroyFilter) OnDestroy() {
	p.handle.IncrementCounterValue(p.destroyed, 1)
	panic("panic_in_destroy: panicked on purpose")
}

// -----------------------------------------------------------------------------
// HeaderCallbacks
// -----------------------------------------------------------------------------

type HeaderCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *HeaderCallbacksConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	headersToAdd := make(map[string]string)
	if len(config) > 0 {
		str := string(config)
		parts := strings.Split(str, ",")
		for _, part := range parts {
			kv := strings.Split(part, ":")
			if len(kv) == 2 {
				headersToAdd[kv[0]] = kv[1]
			}
		}
	}
	return &HeaderCallbacksFilterFactory{headersToAdd: headersToAdd}, nil
}

type HeaderCallbacksFilterFactory struct {
	shared.EmptyHttpFilterFactory
	headersToAdd map[string]string
}

func (f *HeaderCallbacksFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &HeaderCallbacksFilter{
		headersToAdd: f.headersToAdd,
		// Init checks for cleanup
		reqHeadersCalled:  false,
		reqTrailersCalled: false,
		resHeadersCalled:  false,
		resTrailersCalled: false,
	}
}

type HeaderCallbacksFilter struct {
	shared.EmptyHttpFilter
	headersToAdd      map[string]string
	reqHeadersCalled  bool
	reqTrailersCalled bool
	resHeadersCalled  bool
	resTrailersCalled bool
}

type HeaderCallbacksOnCreationConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *HeaderCallbacksOnCreationConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	headersToAdd := make(map[string]string)
	str := string(config)
	parts := strings.Split(str, ",")
	for _, part := range parts {
		kv := strings.Split(part, ":")
		if len(kv) == 2 {
			headersToAdd[kv[0]] = kv[1]
		}
	}
	return &HeaderCallbacksOnCreationFilterFactory{headersToAdd: headersToAdd}, nil
}

type HeaderCallbacksOnCreationFilterFactory struct {
	shared.EmptyHttpFilterFactory
	headersToAdd map[string]string
}

func (f *HeaderCallbacksOnCreationFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	for k, v := range f.headersToAdd {
		handle.RequestHeaders().Set(k, v)
	}
	return &HeaderCallbacksOnCreationFilter{}
}

type HeaderCallbacksOnCreationFilter struct {
	shared.EmptyHttpFilter
}

func assert(cond bool, msg string) {
	if !cond {
		panic("assertion failed: " + msg)
	}
}

func assertEq(a, b interface{}, msg string) {
	if a != b {
		panic(fmt.Sprintf("%s: %v != %v", msg, a, b))
	}
}

func (p *HeaderCallbacksFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	p.reqHeadersCalled = true
	assertEq(headers.GetOne(":path").ToUnsafeString(), "/test/long/url", ":path header")
	assertEq(headers.GetOne(":method").ToUnsafeString(), "POST", ":method header")
	assertEq(headers.GetOne("foo").ToUnsafeString(), "bar", "foo header")

	for k, v := range p.headersToAdd {
		headers.Set(k, v)
	}

	// Test setter/getter
	headers.Set("new", "value1")
	assertEq(headers.GetOne("new").ToUnsafeString(), "value1", "new header set")

	vals := headers.Get("new")
	assertEq(len(vals), 1, "new header count")
	assertEq(vals[0].ToUnsafeString(), "value1", "new header val")

	// Test add
	headers.Add("new", "value2")
	vals = headers.Get("new")
	assertEq(len(vals), 2, "new header count after add")
	assertEq(vals[1].ToUnsafeString(), "value2", "new header val 2")

	// Test remove
	headers.Remove("new")
	assertEq(headers.GetOne("new").ToUnsafeString(), "", "new header removed")
	return shared.HeadersStatusContinue
}

func (p *HeaderCallbacksFilter) OnRequestTrailers(trailers shared.HeaderMap) shared.TrailersStatus {
	p.reqTrailersCalled = true
	assertEq(trailers.GetOne("foo").ToUnsafeString(), "bar", "foo trailer")
	for k, v := range p.headersToAdd {
		trailers.Set(k, v)
	}
	// Test setter/getter
	trailers.Set("new", "value1")
	assertEq(trailers.GetOne("new").ToUnsafeString(), "value1", "new trailer set")

	// Test add
	trailers.Add("new", "value2")
	vals := trailers.Get("new")
	assertEq(len(vals), 2, "new trailer count")

	// Test remove
	trailers.Remove("new")
	assertEq(trailers.GetOne("new").ToUnsafeString(), "", "new trailer removed")
	return shared.TrailersStatusContinue
}

func (p *HeaderCallbacksFilter) OnResponseHeaders(headers shared.HeaderMap, endOfStream bool) shared.HeadersStatus {
	p.resHeadersCalled = true
	assertEq(headers.GetOne("foo").ToUnsafeString(), "bar", "foo response header")
	for k, v := range p.headersToAdd {
		headers.Set(k, v)
	}

	headers.Set("new", "value1")
	assertEq(headers.GetOne("new").ToUnsafeString(), "value1", "new resp header")
	headers.Add("new", "value2")
	assertEq(len(headers.Get("new")), 2, "new resp header count")
	headers.Remove("new")
	assertEq(headers.GetOne("new").ToUnsafeString(), "", "new resp header removed")
	return shared.HeadersStatusContinue
}

func (p *HeaderCallbacksFilter) OnResponseTrailers(trailers shared.HeaderMap) shared.TrailersStatus {
	p.resTrailersCalled = true
	assertEq(trailers.GetOne("foo").ToUnsafeString(), "bar", "foo response trailer")
	for k, v := range p.headersToAdd {
		trailers.Set(k, v)
	}

	trailers.Set("new", "value1")
	assertEq(trailers.GetOne("new").ToUnsafeString(), "value1", "new resp trailer")
	trailers.Add("new", "value2")
	assertEq(len(trailers.Get("new")), 2, "new resp trailer count")
	trailers.Remove("new")
	assertEq(trailers.GetOne("new").ToUnsafeString(), "", "new resp trailer removed")
	return shared.TrailersStatusContinue
}

func (p *HeaderCallbacksFilter) OnStreamComplete() {
	assert(p.reqHeadersCalled, "reqHeadersCalled")
	assert(p.reqTrailersCalled, "reqTrailersCalled")
	assert(p.resHeadersCalled, "resHeadersCalled")
	assert(p.resTrailersCalled, "resTrailersCalled")
}

// -----------------------------------------------------------------------------
// PerRoute
// -----------------------------------------------------------------------------

type PerRouteConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *PerRouteConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &PerRouteFilterFactory{value: string(config)}, nil
}

func (f *PerRouteConfigFactory) CreatePerRoute(unparsedConfig []byte) (any, error) {
	return string(unparsedConfig), nil
}

type PerRouteFilterFactory struct {
	shared.EmptyHttpFilterFactory
	value string
}

func (f *PerRouteFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &PerRouteFilter{handle: handle, value: f.value}
}

type PerRouteFilter struct {
	shared.EmptyHttpFilter
	handle         shared.HttpFilterHandle
	value          string
	perRouteConfig string
}

func (p *PerRouteFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	headers.Set("x-config", p.value)

	cfg := p.handle.GetMostSpecificConfig()
	if cfg != nil {
		if val, ok := cfg.(string); ok {
			p.perRouteConfig = val
			headers.Set("x-per-route-config", val)
		}
	}
	return shared.HeadersStatusContinue
}

func (p *PerRouteFilter) OnResponseHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	if p.perRouteConfig != "" {
		headers.Set("x-per-route-config-response", p.perRouteConfig)
	}
	return shared.HeadersStatusContinue
}

// -----------------------------------------------------------------------------
// BodyCallbacks
// -----------------------------------------------------------------------------

type BodyCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *BodyCallbacksConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	immediate := string(config) == "immediate_end_of_stream"
	return &BodyCallbacksFilterFactory{immediate: immediate}, nil
}

type BodyCallbacksFilterFactory struct {
	shared.EmptyHttpFilterFactory
	immediate bool
}

func (f *BodyCallbacksFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &BodyCallbacksFilter{handle: handle, immediate: f.immediate}
}

type BodyCallbacksFilter struct {
	shared.EmptyHttpFilter
	handle           shared.HttpFilterHandle
	immediate        bool
	seenRequestBody  bool
	seenResponseBody bool
}

func (p *BodyCallbacksFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	return shared.HeadersStatusStop
}

func (p *BodyCallbacksFilter) OnRequestBody(body shared.BodyBuffer,
	endOfStream bool) shared.BodyStatus {
	if !endOfStream {
		assert(!p.immediate, "immediate_end_of_stream is true but got !endOfStream")
		return shared.BodyStatusStopAndBuffer
	}
	p.seenRequestBody = true

	var body_content string

	for _, c := range p.handle.BufferedRequestBody().GetChunks() {
		body_content += c.ToUnsafeString()
	}
	for _, c := range body.GetChunks() {
		body_content += c.ToUnsafeString()
	}

	assertEq(body_content, "request_body", "request body content")

	// Drain everything
	p.handle.BufferedRequestBody().Drain(p.handle.BufferedRequestBody().GetSize())
	body.Drain(body.GetSize())

	// Append new
	body.Append([]byte("new_request_body"))
	p.handle.RequestHeaders().Set("content-length", "16")

	return shared.BodyStatusContinue
}

func (p *BodyCallbacksFilter) OnResponseHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	return shared.HeadersStatusStop
}

func (p *BodyCallbacksFilter) OnResponseBody(body shared.BodyBuffer,
	endOfStream bool) shared.BodyStatus {
	if !endOfStream {
		return shared.BodyStatusStopAndBuffer
	}
	p.seenResponseBody = true

	var body_content string

	for _, c := range p.handle.BufferedResponseBody().GetChunks() {
		body_content += c.ToUnsafeString()
	}
	for _, c := range body.GetChunks() {
		body_content += c.ToUnsafeString()
	}

	assertEq(body_content, "response_body", "response body content")

	p.handle.BufferedResponseBody().Drain(p.handle.BufferedResponseBody().GetSize())
	body.Drain(body.GetSize())

	body.Append([]byte("new_response_body"))
	p.handle.ResponseHeaders().Set("content-length", "17")

	return shared.BodyStatusContinue
}

func (p *BodyCallbacksFilter) OnStreamComplete() {
	assert(p.seenRequestBody, "seenRequestBody")
	assert(p.seenResponseBody, "seenResponseBody")
}

// -----------------------------------------------------------------------------
// SendResponse
// -----------------------------------------------------------------------------

type SendResponseConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *SendResponseConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &SendResponseFilterFactory{mode: string(config)}, nil
}

type SendResponseFilterFactory struct {
	shared.EmptyHttpFilterFactory
	mode string
}

func (f *SendResponseFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &SendResponseFilter{handle: handle, mode: f.mode}
}

type SendResponseFilter struct {
	shared.EmptyHttpFilter
	handle shared.HttpFilterHandle
	mode   string
}

func (p *SendResponseFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	if p.mode == "on_request_headers" {
		p.handle.SendLocalResponse(200,
			[][2]string{{"some_header", "some_value"}},
			[]byte("local_response_body_from_on_request_headers"), "test_details")
		return shared.HeadersStatusStop
	}
	return shared.HeadersStatusContinue
}

func (p *SendResponseFilter) OnRequestBody(body shared.BodyBuffer,
	endOfStream bool) shared.BodyStatus {
	if p.mode == "on_request_body" {
		p.handle.SendLocalResponse(200,
			[][2]string{{"some_header", "some_value"}},
			[]byte("local_response_body_from_on_request_body"), "")
		return shared.BodyStatusStopAndBuffer
	}
	return shared.BodyStatusContinue
}

func (p *SendResponseFilter) OnResponseHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	if p.mode == "on_response_headers" {
		p.handle.SendLocalResponse(500,
			[][2]string{{"some_header", "some_value"}},
			[]byte("local_response_body_from_on_response_headers"), "")
		return shared.HeadersStatusStop
	}
	return shared.HeadersStatusContinue
}

// -----------------------------------------------------------------------------
// HttpCallouts
// -----------------------------------------------------------------------------

type HttpCalloutsConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *HttpCalloutsConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &HttpCalloutsFilterFactory{clusterName: string(config)}, nil
}

type HttpCalloutsFilterFactory struct {
	shared.EmptyHttpFilterFactory
	clusterName string
}

func (f *HttpCalloutsFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &HttpCalloutsFilter{handle: handle, clusterName: f.clusterName}
}

type HttpCalloutsFilter struct {
	shared.EmptyHttpFilter
	handle        shared.HttpFilterHandle
	clusterName   string
	calloutHandle uint64
}

func (p *HttpCalloutsFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	res, id := p.handle.HttpCallout(
		p.clusterName,
		[][2]string{{":path", "/"}, {":method", "GET"}, {"host", "example.com"}},
		[]byte("http_callout_body"),
		1000,
		p,
	)
	if res != shared.HttpCalloutInitSuccess {
		p.handle.SendLocalResponse(500, [][2]string{{"foo", "bar"}}, nil, "")
	}
	p.calloutHandle = id
	return shared.HeadersStatusStop
}

func (p *HttpCalloutsFilter) OnHttpCalloutDone(calloutID uint64, result shared.HttpCalloutResult,
	headers [][2]shared.UnsafeEnvoyBuffer, body []shared.UnsafeEnvoyBuffer) {
	if p.clusterName == "resetting_cluster" {
		assert(result == shared.HttpCalloutReset, "expected reset")
		return
	}
	assertEq(result, shared.HttpCalloutSuccess, "callout success")
	assertEq(calloutID, p.calloutHandle, "callout handle")

	found := false
	for _, h := range headers {
		if h[0].ToUnsafeString() == "some_header" && h[1].ToUnsafeString() == "some_value" {
			found = true
			break
		}
	}
	assert(found, "some_header found")

	fullBody := ""
	for _, b := range body {
		fullBody += b.ToUnsafeString()
	}
	assertEq(fullBody, "response_body_from_callout", "resp body")

	p.handle.SendLocalResponse(200, [][2]string{{"some_header", "some_value"}},
		[]byte("local_response_body"), "callout_success")
}

// -----------------------------------------------------------------------------
// HttpFilterScheduler
// -----------------------------------------------------------------------------

type HttpFilterSchedulerConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *HttpFilterSchedulerConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	c []byte) (shared.HttpFilterFactory, error) {
	return &HttpFilterSchedulerFilterFactory{}, nil
}

type HttpFilterSchedulerFilterFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *HttpFilterSchedulerFilterFactory) Create(h shared.HttpFilterHandle) shared.HttpFilter {
	return &HttpFilterSchedulerFilter{handle: h}
}

type HttpFilterSchedulerFilter struct {
	shared.EmptyHttpFilter
	handle   shared.HttpFilterHandle
	eventIDs []u64
}

// In Go, since we pass a closure to Schedule, we don't have "event IDs" implicitly.
// We will mimic the behavior by appending to eventIDs inside the closure.
// But wait, the Rust test asserts the order of event IDs.
// We need to sync access to eventIDs if we are appending from scheduled callback?
// Schedule runs on main thread, so safe.

type u64 = uint64

func (p *HttpFilterSchedulerFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	sched := p.handle.GetScheduler()
	// Spawn thread to schedule events
	go func() {
		// Event 0
		sched.Schedule(func() {
			p.eventIDs = append(p.eventIDs, 0)
		})
		// Event 1 - which continues decoding
		sched.Schedule(func() {
			p.eventIDs = append(p.eventIDs, 1)
			p.handle.ContinueRequest()
		})
	}()
	return shared.HeadersStatusStop
}

func (p *HttpFilterSchedulerFilter) OnResponseHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	sched := p.handle.GetScheduler()
	go func() {
		sched.Schedule(func() {
			p.eventIDs = append(p.eventIDs, 2)
		})
		sched.Schedule(func() {
			p.eventIDs = append(p.eventIDs, 3)
			p.handle.ContinueResponse()
		})
	}()
	return shared.HeadersStatusStop
}

func (p *HttpFilterSchedulerFilter) OnStreamComplete() {
	// Assert event order: 0, 1, 2, 3
	assertEq(len(p.eventIDs), 4, "event count")
	for i, v := range p.eventIDs {
		assertEq(int(v), i, "event id order")
	}

	// Force the GC to release the scheduler and related C resources.
	runtime.GC()
}

// -----------------------------------------------------------------------------
// SpanAcrossCallbacks
// -----------------------------------------------------------------------------

type SpanAcrossCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *SpanAcrossCallbacksConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	c []byte) (shared.HttpFilterFactory, error) {
	return &SpanAcrossCallbacksFilterFactory{}, nil
}

type SpanAcrossCallbacksFilterFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *SpanAcrossCallbacksFilterFactory) Create(h shared.HttpFilterHandle) shared.HttpFilter {
	return &SpanAcrossCallbacksFilter{handle: h}
}

// SpanAcrossCallbacksFilter spawns a child span in OnRequestHeaders, starts off-thread work, and
// finishes the span from the scheduled callback to show a span can cover work between event hooks.
type SpanAcrossCallbacksFilter struct {
	shared.EmptyHttpFilter
	handle    shared.HttpFilterHandle
	childSpan shared.ChildSpan
}

func (p *SpanAcrossCallbacksFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	if span := p.handle.GetActiveSpan(); span != nil {
		p.childSpan = span.SpawnChild("off_thread_work")
	}
	sched := p.handle.GetScheduler()
	go func() {
		sched.Schedule(func() {
			if p.childSpan != nil {
				p.childSpan.SetTag("completed", "true")
				p.childSpan.Finish()
				p.childSpan = nil
			}
			p.handle.ContinueRequest()
		})
	}()
	return shared.HeadersStatusStop
}

// -----------------------------------------------------------------------------
// FakeExternalCache
// -----------------------------------------------------------------------------

type FakeExternalCacheConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *FakeExternalCacheConfigFactory) Create(h shared.HttpFilterConfigHandle,
	c []byte) (shared.HttpFilterFactory, error) {
	return &FakeExternalCacheFilterFactory{}, nil
}

type FakeExternalCacheFilterFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *FakeExternalCacheFilterFactory) Create(h shared.HttpFilterHandle) shared.HttpFilter {
	return &FakeExternalCacheFilter{handle: h}
}

type FakeExternalCacheFilter struct {
	shared.EmptyHttpFilter
	handle shared.HttpFilterHandle
}

func (p *FakeExternalCacheFilter) OnRequestHeaders(headers shared.HeaderMap, endOfStream bool) shared.HeadersStatus {
	key := headers.GetOne("cacahe-key")
	sched := p.handle.GetScheduler()

	go func() {
		if key.ToUnsafeString() == "existing" {
			// Simulate hit
			sched.Schedule(func() {
				p.handle.SendLocalResponse(200, [][2]string{{"cached", "yes"}}, []byte("cached_response_body"), "")
			})
		} else {
			// Simulate miss
			sched.Schedule(func() {
				p.handle.RequestHeaders().Set("on-scheduled", "req")
				p.handle.ContinueRequest()
			})
		}
	}()
	return shared.HeadersStatusStop
}

func (p *FakeExternalCacheFilter) OnResponseHeaders(headers shared.HeaderMap, endOfStream bool) shared.HeadersStatus {
	sched := p.handle.GetScheduler()
	go func() {
		sched.Schedule(func() {
			p.handle.ResponseHeaders().Set("on-scheduled", "res")
			p.handle.ContinueResponse()
		})
	}()
	return shared.HeadersStatusStop
}

func (p *FakeExternalCacheFilter) OnStreamComplete() {
	// Force the GC to release the scheduler and related C resources.
	runtime.GC()
}

// -----------------------------------------------------------------------------
// StatsCallbacks
// -----------------------------------------------------------------------------

type StatsCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

type StatsCallbacksIDs struct {
	reqTotal      shared.MetricID
	reqPending    shared.MetricID
	reqSet        shared.MetricID
	reqVals       shared.MetricID
	epTotal       shared.MetricID
	epPending     shared.MetricID
	epSet         shared.MetricID
	epVals        shared.MetricID
	headerToCount string
	headerToSet   string
}

func (f *StatsCallbacksConfigFactory) Create(h shared.HttpFilterConfigHandle, c []byte) (shared.HttpFilterFactory, error) {
	cfg := string(c)
	parts := strings.Split(cfg, ",")
	ids := StatsCallbacksIDs{}

	var err shared.MetricsResult
	ids.reqTotal, err = h.DefineCounter("requests_total")
	assertEq(err, shared.MetricsSuccess, "c1")
	ids.reqPending, err = h.DefineGauge("requests_pending")
	assertEq(err, shared.MetricsSuccess, "g1")
	ids.reqSet, err = h.DefineGauge("requests_set_value")
	assertEq(err, shared.MetricsSuccess, "g2")
	ids.reqVals, err = h.DefineHistogram("requests_header_values")
	assertEq(err, shared.MetricsSuccess, "h1")

	ids.epTotal, err = h.DefineCounter("entrypoint_total", "entrypoint", "method")
	assertEq(err, shared.MetricsSuccess, "c2")
	ids.epPending, err = h.DefineGauge("entrypoint_pending", "entrypoint", "method")
	assertEq(err, shared.MetricsSuccess, "g3")
	ids.epSet, err = h.DefineGauge("entrypoint_set_value", "entrypoint", "method")
	assertEq(err, shared.MetricsSuccess, "g4")
	ids.epVals, err = h.DefineHistogram("entrypoint_header_values", "entrypoint", "method")
	assertEq(err, shared.MetricsSuccess, "h2")

	// Emit a metric directly from the config context (no per-stream filter), exercising the
	// config-scoped emission path. This would typically be done from a scheduled background task.
	configTotal, err := h.DefineCounter("config_total")
	assertEq(err, shared.MetricsSuccess, "c3")
	assertEq(h.IncrementCounterValue(configTotal, 1), shared.MetricsSuccess, "c3i")

	ids.headerToCount = parts[0]
	ids.headerToSet = parts[1]

	return &StatsCallbacksFilterFactory{ids: ids}, nil
}

type StatsCallbacksFilterFactory struct {
	shared.EmptyHttpFilterFactory
	ids StatsCallbacksIDs
}

func (f *StatsCallbacksFilterFactory) Create(h shared.HttpFilterHandle) shared.HttpFilter {
	return &StatsCallbacksFilter{handle: h, ids: f.ids}
}

type StatsCallbacksFilter struct {
	shared.EmptyHttpFilter
	handle shared.HttpFilterHandle
	ids    StatsCallbacksIDs
	method string
}

func (p *StatsCallbacksFilter) OnRequestHeaders(headers shared.HeaderMap, endOfStream bool) shared.HeadersStatus {
	p.handle.IncrementCounterValue(p.ids.reqTotal, 1)
	p.handle.IncrementGaugeValue(p.ids.reqPending, 1)
	p.method = headers.GetOne(":method").ToUnsafeString()

	p.handle.IncrementCounterValue(p.ids.epTotal, 1, "on_request_headers", p.method)
	p.handle.IncrementGaugeValue(p.ids.epPending, 1, "on_request_headers", p.method)

	if valStr := headers.GetOne(p.ids.headerToCount).ToUnsafeString(); valStr != "" {
		if val, err := strconv.ParseUint(valStr, 10, 64); err == nil {
			p.handle.RecordHistogramValue(p.ids.reqVals, val)
			p.handle.RecordHistogramValue(p.ids.epVals, val, "on_request_headers", p.method)
		}
	}
	if valStr := headers.GetOne(p.ids.headerToSet).ToUnsafeString(); valStr != "" {
		if val, err := strconv.ParseUint(valStr, 10, 64); err == nil {
			p.handle.SetGaugeValue(p.ids.reqSet, val)
			p.handle.SetGaugeValue(p.ids.epSet, val, "on_request_headers", p.method)
		}
	}
	return shared.HeadersStatusContinue
}

func (p *StatsCallbacksFilter) OnResponseHeaders(headers shared.HeaderMap, endOfStream bool) shared.HeadersStatus {
	p.handle.IncrementCounterValue(p.ids.epTotal, 1, "on_response_headers", p.method)
	p.handle.DecrementGaugeValue(p.ids.reqPending, 1)
	p.handle.DecrementGaugeValue(p.ids.epPending, 1, "on_request_headers", p.method)
	p.handle.IncrementGaugeValue(p.ids.epPending, 1, "on_response_headers", p.method)

	if valStr := headers.GetOne(p.ids.headerToCount).ToUnsafeString(); valStr != "" {
		if val, err := strconv.ParseUint(valStr, 10, 64); err == nil {
			p.handle.RecordHistogramValue(p.ids.epVals, val, "on_response_headers", p.method)
		}
	}
	if valStr := headers.GetOne(p.ids.headerToSet).ToUnsafeString(); valStr != "" {
		if val, err := strconv.ParseUint(valStr, 10, 64); err == nil {
			p.handle.SetGaugeValue(p.ids.epSet, val, "on_response_headers", p.method)
		}
	}
	return shared.HeadersStatusContinue
}

func (p *StatsCallbacksFilter) OnStreamComplete() {
	p.handle.DecrementGaugeValue(p.ids.epPending, 1, "on_response_headers", p.method)
}

// -----------------------------------------------------------------------------
// StreamTiming
// -----------------------------------------------------------------------------

type StreamTimingConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *StreamTimingConfigFactory) Create(h shared.HttpFilterConfigHandle,
	_ []byte) (shared.HttpFilterFactory, error) {
	timingObservedTotal, result := h.DefineCounter("stream_timing_observed_total")
	assertEq(result, shared.MetricsSuccess, "timing counter definition")
	return &StreamTimingFilterFactory{timingObservedTotal: timingObservedTotal}, nil
}

type StreamTimingFilterFactory struct {
	shared.EmptyHttpFilterFactory
	timingObservedTotal shared.MetricID
}

func (f *StreamTimingFilterFactory) Create(h shared.HttpFilterHandle) shared.HttpFilter {
	return &StreamTimingFilter{handle: h, timingObservedTotal: f.timingObservedTotal}
}

type StreamTimingFilter struct {
	shared.EmptyHttpFilter
	handle              shared.HttpFilterHandle
	timingObservedTotal shared.MetricID
}

func (f *StreamTimingFilter) OnStreamComplete() {
	timing := f.handle.GetTimingInfo()
	assert(timing.StartTimeUnixNs > 0, "start time")
	assert(timing.HasStartTime, "start time available")
	assert(timing.DownstreamConnectionBeginNs != -1, "downstream connection accepted")
	assert(timing.HasDownstreamConnectionBegin, "downstream connection marker available")
	assert(timing.DownstreamHandshakeStartNs == -1, "no downstream TLS handshake start")
	assert(!timing.HasDownstreamHandshakeStart, "no downstream TLS start marker")
	assert(timing.DownstreamHandshakeCompleteNs == -1, "no downstream TLS handshake completion")
	assert(!timing.HasDownstreamHandshakeComplete, "no downstream TLS completion marker")
	assert(timing.LastDownstreamHeaderRxByteReceivedNs >= 0, "request headers received")
	assert(timing.HasLastDownstreamHeaderRxByteReceived, "request headers marker available")
	assert(timing.LastDownstreamRxByteReceivedNs >= timing.LastDownstreamHeaderRxByteReceivedNs,
		"request received")
	assert(timing.HasLastDownstreamRxByteReceived, "request received marker available")
	assert(timing.UpstreamConnectStartNs >= 0, "upstream connect start")
	assert(timing.HasUpstreamConnectStart, "upstream connect start marker available")
	assert(timing.UpstreamConnectCompleteNs >= timing.UpstreamConnectStartNs, "upstream connect complete")
	assert(timing.HasUpstreamConnectComplete, "upstream connect end marker available")
	assert(timing.UpstreamHandshakeCompleteNs == -1, "no upstream TLS handshake")
	assert(!timing.HasUpstreamHandshakeComplete, "no upstream TLS completion marker")
	assert(timing.FirstUpstreamTxByteSentNs >= 0, "upstream request start")
	assert(timing.HasFirstUpstreamTxByteSent, "upstream request start marker available")
	assert(timing.LastUpstreamTxByteSentNs >= timing.FirstUpstreamTxByteSentNs, "upstream request complete")
	assert(timing.HasLastUpstreamTxByteSent, "upstream request end marker available")
	assert(timing.FirstUpstreamRxByteReceivedNs >= 0, "upstream response start")
	assert(timing.HasFirstUpstreamRxByteReceived, "upstream response start marker available")
	assert(timing.FirstUpstreamRxBodyByteReceivedNs >= timing.FirstUpstreamRxByteReceivedNs,
		"upstream response body start")
	assert(timing.HasFirstUpstreamRxBodyByteReceived, "upstream body start marker available")
	assert(timing.LastUpstreamRxByteReceivedNs >= timing.FirstUpstreamRxBodyByteReceivedNs,
		"upstream response complete")
	assert(timing.HasLastUpstreamRxByteReceived, "upstream response end marker available")
	assert(timing.FirstDownstreamTxByteSentNs >= 0, "downstream response start")
	assert(timing.HasFirstDownstreamTxByteSent, "downstream response start marker available")
	assert(timing.LastDownstreamTxByteSentNs >= timing.FirstDownstreamTxByteSentNs,
		"downstream response complete")
	assert(timing.HasLastDownstreamTxByteSent, "downstream response end marker available")
	assert(timing.LastDownstreamAckReceivedNs == -1, "no TCP final ACK marker")
	assert(!timing.HasLastDownstreamAckReceived, "no TCP final ACK marker available")
	assert(timing.RequestCompleteDurationNs >= 0, "request complete duration")
	assert(timing.HasRequestComplete, "request complete marker available")
	assert(timing.DownstreamConnectionEndNs == -1, "connection remains open")
	assert(!timing.HasDownstreamConnectionEnd, "connection close marker unavailable")
	assertEq(f.handle.IncrementCounterValue(f.timingObservedTotal, 1), shared.MetricsSuccess,
		"timing counter")
}

// -----------------------------------------------------------------------------
// UpstreamConnectionAttempts
// -----------------------------------------------------------------------------

type UpstreamConnectionAttemptsConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *UpstreamConnectionAttemptsConfigFactory) Create(h shared.HttpFilterConfigHandle,
	_ []byte) (shared.HttpFilterFactory, error) {
	observedTotal, result := h.DefineCounter("upstream_connection_attempts_observed_total")
	assertEq(result, shared.MetricsSuccess, "upstream attempts counter definition")
	return &UpstreamConnectionAttemptsFilterFactory{observedTotal: observedTotal}, nil
}

type UpstreamConnectionAttemptsFilterFactory struct {
	shared.EmptyHttpFilterFactory
	observedTotal shared.MetricID
}

func (f *UpstreamConnectionAttemptsFilterFactory) Create(h shared.HttpFilterHandle) shared.HttpFilter {
	return &UpstreamConnectionAttemptsFilter{handle: h, observedTotal: f.observedTotal}
}

type UpstreamConnectionAttemptsFilter struct {
	shared.EmptyHttpFilter
	handle        shared.HttpFilterHandle
	observedTotal shared.MetricID
}

func (f *UpstreamConnectionAttemptsFilter) OnStreamComplete() {
	remoteAddress, ok := f.handle.GetUpstreamRemoteAddress()
	assert(ok && remoteAddress.Len > 0, "upstream remote address")
	assertEq(len(f.handle.GetUpstreamHostsAttempted()), 1, "upstream hosts attempted")
	assertEq(len(f.handle.GetUpstreamConnectionIDsAttempted()), 1,
		"upstream connection IDs attempted")
	assertEq(f.handle.IncrementCounterValue(f.observedTotal, 1), shared.MetricsSuccess,
		"upstream attempts counter")
}

// -----------------------------------------------------------------------------
// StreamingTerminal
// -----------------------------------------------------------------------------

type StreamingTerminalConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *StreamingTerminalConfigFactory) Create(h shared.HttpFilterConfigHandle, c []byte) (shared.HttpFilterFactory, error) {
	return &StreamingTerminalFilterFactory{}, nil
}

type StreamingTerminalFilterFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *StreamingTerminalFilterFactory) Create(h shared.HttpFilterHandle) shared.HttpFilter {
	p := &StreamingTerminalFilter{handle: h}
	h.SetDownstreamWatermarkCallbacks(p)
	return p
}

type StreamingTerminalFilter struct {
	shared.EmptyHttpFilter
	handle            shared.HttpFilterHandle
	requestClosed     bool
	aboveW            int
	belowW            int
	largeResponseSent int
}

func (p *StreamingTerminalFilter) OnRequestHeaders(headers shared.HeaderMap, endOfStream bool) shared.HeadersStatus {
	p.handle.GetScheduler().Schedule(p.onScheduledStartResponse)
	return shared.HeadersStatusContinue
}

func (p *StreamingTerminalFilter) OnRequestBody(body shared.BodyBuffer, endOfStream bool) shared.BodyStatus {
	if endOfStream {
		p.requestClosed = true
	}
	p.handle.GetScheduler().Schedule(p.onScheduledReadRequest)
	return shared.BodyStatusStopAndBuffer
}

func (p *StreamingTerminalFilter) onScheduledStartResponse() {
	p.handle.SendResponseHeaders([][2]string{{":status", "200"}, {"x-filter", "terminal"}, {"trailers", "x-status"}}, false)
	p.handle.SendResponseData([]byte("Who are you?"), false)
}

func (p *StreamingTerminalFilter) onScheduledReadRequest() {
	if !p.requestClosed {
		buf := p.handle.BufferedRequestBody()
		if buf != nil {
			buf.Drain(buf.GetSize())
		}
		p.sendLargeResponseChunk()
	} else {
		p.handle.SendResponseData([]byte("Thanks!"), false)
		p.handle.SendResponseTrailers([][2]string{
			{"x-status", "finished"},
			{"x-above-watermark-count", strconv.Itoa(p.aboveW)},
			{"x-below-watermark-count", strconv.Itoa(p.belowW)},
		})
	}
}

func (p *StreamingTerminalFilter) sendLargeResponseChunk() {
	if p.largeResponseSent >= 8*1024 {
		return
	}
	size := 1024
	chunk := make([]byte, size)
	for i := 0; i < size; i++ {
		chunk[i] = 'a'
	}
	p.handle.SendResponseData(chunk, false)
	p.largeResponseSent += size
}

func (p *StreamingTerminalFilter) OnAboveWriteBufferHighWatermark() {
	p.aboveW++
}
func (p *StreamingTerminalFilter) OnBelowWriteBufferLowWatermark() {
	p.belowW++
	if p.aboveW == p.belowW {
		p.sendLargeResponseChunk()
	}
}

func (p *StreamingTerminalFilter) OnStreamComplete() {
	// Force the GC to release the scheduler and related C resources.
	runtime.GC()
}

// -----------------------------------------------------------------------------
// BufferLimit
// -----------------------------------------------------------------------------

type BufferLimitConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *BufferLimitConfigFactory) Create(h shared.HttpFilterConfigHandle, c []byte) (shared.HttpFilterFactory, error) {
	return &BufferLimitFilterFactory{}, nil
}

type BufferLimitFilterFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *BufferLimitFilterFactory) Create(h shared.HttpFilterHandle) shared.HttpFilter {
	p := &BufferLimitFilter{handle: h}
	h.SetDownstreamWatermarkCallbacks(p)
	return p
}

type BufferLimitFilter struct {
	shared.EmptyHttpFilter
	handle             shared.HttpFilterHandle
	initialBufferLimit uint64
	aboveW             int
	belowW             int
}

func (p *BufferLimitFilter) OnRequestHeaders(headers shared.HeaderMap, endOfStream bool) shared.HeadersStatus {
	p.initialBufferLimit = p.handle.GetBufferLimit()
	const desiredLimit uint64 = 65536
	if p.initialBufferLimit < desiredLimit {
		p.handle.SetBufferLimit(desiredLimit)
	}
	return shared.HeadersStatusContinue
}

func (p *BufferLimitFilter) OnResponseHeaders(headers shared.HeaderMap, endOfStream bool) shared.HeadersStatus {
	headers.Set("x-initial-buffer-limit", strconv.FormatUint(p.initialBufferLimit, 10))
	headers.Set("x-current-buffer-limit", strconv.FormatUint(p.handle.GetBufferLimit(), 10))
	headers.Set("x-above-watermark-count", strconv.Itoa(p.aboveW))
	headers.Set("x-below-watermark-count", strconv.Itoa(p.belowW))
	return shared.HeadersStatusContinue
}

func (p *BufferLimitFilter) OnAboveWriteBufferHighWatermark() {
	p.aboveW++
}

func (p *BufferLimitFilter) OnBelowWriteBufferLowWatermark() {
	p.belowW++
}

// -----------------------------------------------------------------------------
// HttpStreamBasic / Bidi / Reset
// -----------------------------------------------------------------------------

// Helper for Http Streams
type HttpStreamBasicConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *HttpStreamBasicConfigFactory) Create(h shared.HttpFilterConfigHandle,
	c []byte) (shared.HttpFilterFactory, error) {
	return &HttpStreamBasicFilterFactory{cluster: string(c)}, nil
}

type HttpStreamBasicFilterFactory struct {
	shared.EmptyHttpFilterFactory
	cluster string
}

func (f *HttpStreamBasicFilterFactory) Create(h shared.HttpFilterHandle) shared.HttpFilter {
	return &HttpStreamBasicFilter{handle: h, cluster: f.cluster}
}

type HttpStreamBasicFilter struct {
	shared.EmptyHttpFilter
	handle   shared.HttpFilterHandle
	cluster  string
	streamID uint64
	headers  bool
	data     bool
	complete bool
}

func (p *HttpStreamBasicFilter) OnRequestHeaders(h shared.HeaderMap, end bool) shared.HeadersStatus {
	res, id := p.handle.StartHttpStream(p.cluster,
		[][2]string{{":path", "/"}, {":method", "GET"}, {"host", "example.com"}},
		nil, true, 5000, p)
	if res != shared.HttpCalloutInitSuccess {
		p.handle.SendLocalResponse(500,
			[][2]string{{"x-error", "stream_init_failed"}}, nil, "")
		return shared.HeadersStatusStop
	}
	p.streamID = id
	success := p.handle.SendHttpStreamData(id, nil, true)
	assert(success, "send basic data")
	return shared.HeadersStatusStop
}

func (p *HttpStreamBasicFilter) OnHttpStreamHeaders(id uint64, headers [][2]shared.UnsafeEnvoyBuffer, end bool) {
	assertEq(id, p.streamID, "stream id")
	p.headers = true
	found := false
	for _, h := range headers {
		if h[0].ToUnsafeString() == ":status" && h[1].ToUnsafeString() == "200" {
			found = true
		}
	}
	assert(found, "status 200")
}
func (p *HttpStreamBasicFilter) OnHttpStreamData(id uint64, body []shared.UnsafeEnvoyBuffer, end bool) {
	assertEq(id, p.streamID, "stream id")
	p.data = true
}
func (p *HttpStreamBasicFilter) OnHttpStreamTrailers(id uint64, trailers [][2]shared.UnsafeEnvoyBuffer) {
}
func (p *HttpStreamBasicFilter) OnHttpStreamComplete(id uint64) {
	assertEq(id, p.streamID, "stream id")
	p.complete = true
	p.handle.SendLocalResponse(200,
		[][2]string{{"x-stream-test", "basic"}},
		[]byte("stream_callout_success"), "")
}
func (p *HttpStreamBasicFilter) OnHttpStreamReset(id uint64, reason shared.HttpStreamResetReason) {}

func (p *HttpStreamBasicFilter) OnStreamComplete() {
	assert(p.headers, "headers received")
	assert(p.data, "data received")
	assert(p.complete, "stream complete")
}

// Bidi
type HttpStreamBidirectionalConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *HttpStreamBidirectionalConfigFactory) Create(h shared.HttpFilterConfigHandle,
	c []byte) (shared.HttpFilterFactory, error) {
	return &HttpStreamBidiFilterFactory{cluster: string(c)}, nil
}

type HttpStreamBidiFilterFactory struct {
	shared.EmptyHttpFilterFactory
	cluster string
}

func (f *HttpStreamBidiFilterFactory) Create(h shared.HttpFilterHandle) shared.HttpFilter {
	return &HttpStreamBidiFilter{handle: h, cluster: f.cluster}
}

type HttpStreamBidiFilter struct {
	shared.EmptyHttpFilter
	handle       shared.HttpFilterHandle
	cluster      string
	streamID     uint64
	sentChunks   int
	sentTrailers bool
	recvHeaders  bool
	recvChunks   int
	recvTrailers bool
	complete     bool
}

func (p *HttpStreamBidiFilter) OnRequestHeaders(h shared.HeaderMap, end bool) shared.HeadersStatus {
	res, id := p.handle.StartHttpStream(p.cluster,
		[][2]string{{":path", "/stream"}, {":method", "POST"}, {"host", "example.com"}},
		nil, false, 10000, p)
	if res != shared.HttpCalloutInitSuccess {
		p.handle.SendLocalResponse(500, [][2]string{{"x-error", "stream_init_failed"}}, nil, "")
		return shared.HeadersStatusStop
	}
	p.streamID = id
	assert(p.handle.SendHttpStreamData(id, []byte("chunk1"), false), "c1")
	p.sentChunks++
	assert(p.handle.SendHttpStreamData(id, []byte("chunk2"), false), "c2")
	p.sentChunks++
	assert(p.handle.SendHttpStreamTrailers(id, [][2]string{{"x-request-trailer", "value"}}), "tr")
	p.sentTrailers = true
	return shared.HeadersStatusStop
}
func (p *HttpStreamBidiFilter) OnHttpStreamHeaders(id uint64, headers [][2]shared.UnsafeEnvoyBuffer, end bool) {
	assertEq(id, p.streamID, "id")
	p.recvHeaders = true
}
func (p *HttpStreamBidiFilter) OnHttpStreamData(id uint64, body []shared.UnsafeEnvoyBuffer, end bool) {
	assertEq(id, p.streamID, "id")
	p.recvChunks++
}
func (p *HttpStreamBidiFilter) OnHttpStreamTrailers(id uint64, trailers [][2]shared.UnsafeEnvoyBuffer) {
	assertEq(id, p.streamID, "id")
	p.recvTrailers = true
}
func (p *HttpStreamBidiFilter) OnHttpStreamComplete(id uint64) {
	assertEq(id, p.streamID, "id")
	p.complete = true
	p.handle.SendLocalResponse(200, [][2]string{
		{"x-stream-test", "bidirectional"},
		{"x-chunks-sent", strconv.Itoa(p.sentChunks)},
		{"x-chunks-received", strconv.Itoa(p.recvChunks)},
	}, []byte("bidirectional_success"), "")
}
func (p *HttpStreamBidiFilter) OnHttpStreamReset(id uint64, reason shared.HttpStreamResetReason) {}

func (p *HttpStreamBidiFilter) OnStreamComplete() {
	assert(p.sentTrailers, "sentTrailers")
	assert(p.recvHeaders, "recvHeaders")
	assert(p.recvChunks > 0, "recvChunks")
	assert(p.recvTrailers, "recvTrailers")
	assert(p.complete, "complete")
}

// Reset
type UpstreamResetConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *UpstreamResetConfigFactory) Create(h shared.HttpFilterConfigHandle,
	c []byte) (shared.HttpFilterFactory, error) {
	return &UpstreamResetFilterFactory{cluster: string(c)}, nil
}

type UpstreamResetFilterFactory struct {
	shared.EmptyHttpFilterFactory
	cluster string
}

func (f *UpstreamResetFilterFactory) Create(h shared.HttpFilterHandle) shared.HttpFilter {
	return &UpstreamResetFilter{handle: h, cluster: f.cluster}
}

type UpstreamResetFilter struct {
	shared.EmptyHttpFilter
	handle   shared.HttpFilterHandle
	cluster  string
	streamID uint64
}

func (p *UpstreamResetFilter) OnRequestHeaders(h shared.HeaderMap, end bool) shared.HeadersStatus {
	res, id := p.handle.StartHttpStream(p.cluster,
		[][2]string{{":path", "/reset"}, {":method", "GET"}, {"host", "example.com"}},
		nil, true, 5000, p)
	if res != shared.HttpCalloutInitSuccess {
		p.handle.SendLocalResponse(500, [][2]string{{"x-error", "stream_init_failed"}}, nil, "")
		return shared.HeadersStatusStop
	}
	p.streamID = id
	return shared.HeadersStatusStop
}
func (p *UpstreamResetFilter) OnHttpStreamHeaders(id uint64, headers [][2]shared.UnsafeEnvoyBuffer, end bool) {
}
func (p *UpstreamResetFilter) OnHttpStreamData(id uint64, body []shared.UnsafeEnvoyBuffer, end bool) {
}
func (p *UpstreamResetFilter) OnHttpStreamTrailers(id uint64, trailers [][2]shared.UnsafeEnvoyBuffer) {
}
func (p *UpstreamResetFilter) OnHttpStreamComplete(id uint64) {}
func (p *UpstreamResetFilter) OnHttpStreamReset(id uint64, reason shared.HttpStreamResetReason) {
	assertEq(id, p.streamID, "id")
	p.handle.SendLocalResponse(200, [][2]string{{"x-reset", "true"}}, []byte("upstream_reset"), "")
}

// -----------------------------------------------------------------------------
// HttpConfigCallout: One-shot HTTP callout initiated at config creation time.
// The callout result is stored in the factory and checked by each filter.
// -----------------------------------------------------------------------------

type HttpConfigCalloutConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *HttpConfigCalloutConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	factory := &HttpConfigCalloutFilterFactory{
		calloutDone: new(atomic.Bool),
	}
	res, _ := handle.HttpCallout(
		string(config),
		[][2]string{{":path", "/config-init"}, {":method", "GET"}, {"host", "example.com"}},
		nil, 1000,
		factory,
	)
	if res != shared.HttpCalloutInitSuccess {
		return nil, fmt.Errorf("config callout init failed: %v", res)
	}
	return factory, nil
}

type HttpConfigCalloutFilterFactory struct {
	shared.EmptyHttpFilterFactory
	calloutDone *atomic.Bool
}

func (f *HttpConfigCalloutFilterFactory) OnHttpCalloutDone(calloutID uint64,
	result shared.HttpCalloutResult,
	headers [][2]shared.UnsafeEnvoyBuffer, body []shared.UnsafeEnvoyBuffer) {
	if result == shared.HttpCalloutSuccess {
		f.calloutDone.Store(true)
	}
}

func (f *HttpConfigCalloutFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &HttpConfigCalloutFilter{handle: handle, calloutDone: f.calloutDone}
}

type HttpConfigCalloutFilter struct {
	shared.EmptyHttpFilter
	handle      shared.HttpFilterHandle
	calloutDone *atomic.Bool
}

func (p *HttpConfigCalloutFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	if p.calloutDone.Load() {
		p.handle.SendLocalResponse(200, [][2]string{{"x-config-callout", "success"}}, nil, "")
	} else {
		p.handle.SendLocalResponse(503, [][2]string{{"x-config-callout", "pending"}}, nil, "")
	}
	return shared.HeadersStatusStop
}

// -----------------------------------------------------------------------------
// HttpConfigStream: HTTP stream initiated at config creation time.
// The stream completion is stored and checked by each filter.
// -----------------------------------------------------------------------------

type HttpConfigStreamConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *HttpConfigStreamConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	factory := &HttpConfigStreamFilterFactory{
		streamDone: new(atomic.Bool),
	}
	res, _ := handle.StartHttpStream(
		string(config),
		[][2]string{{":path", "/config-stream"}, {":method", "GET"}, {"host", "example.com"}},
		nil, true, 1000,
		factory,
	)
	if res != shared.HttpCalloutInitSuccess {
		return nil, fmt.Errorf("config stream init failed: %v", res)
	}
	return factory, nil
}

type HttpConfigStreamFilterFactory struct {
	shared.EmptyHttpFilterFactory
	streamDone *atomic.Bool
}

func (f *HttpConfigStreamFilterFactory) OnHttpStreamHeaders(id uint64,
	headers [][2]shared.UnsafeEnvoyBuffer, end bool) {
}

func (f *HttpConfigStreamFilterFactory) OnHttpStreamData(id uint64,
	body []shared.UnsafeEnvoyBuffer, end bool) {
}

func (f *HttpConfigStreamFilterFactory) OnHttpStreamTrailers(id uint64,
	trailers [][2]shared.UnsafeEnvoyBuffer) {
}

func (f *HttpConfigStreamFilterFactory) OnHttpStreamComplete(id uint64) {
	f.streamDone.Store(true)
}

func (f *HttpConfigStreamFilterFactory) OnHttpStreamReset(id uint64,
	reason shared.HttpStreamResetReason) {
}

func (f *HttpConfigStreamFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &HttpConfigStreamFilter{handle: handle, streamDone: f.streamDone}
}

type HttpConfigStreamFilter struct {
	shared.EmptyHttpFilter
	handle     shared.HttpFilterHandle
	streamDone *atomic.Bool
}

func (p *HttpConfigStreamFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	if p.streamDone.Load() {
		p.handle.SendLocalResponse(200, [][2]string{{"x-config-stream", "success"}}, nil, "")
	} else {
		p.handle.SendLocalResponse(503, [][2]string{{"x-config-stream", "pending"}}, nil, "")
	}
	return shared.HeadersStatusStop
}

type HttpStructConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *HttpStructConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	// Parse config as JSON
	var cfg map[string]string = make(map[string]string)
	err := json.Unmarshal(config, &cfg)
	if err != nil {
		return nil, fmt.Errorf("invalid JSON config: %v", err)
	}
	return &HttpStructFilterFactory{cfg: cfg}, nil
}

type HttpStructFilterFactory struct {
	shared.EmptyHttpFilterFactory
	cfg map[string]string
}

func (f *HttpStructFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	for k, v := range f.cfg {
		handle.RequestHeaders().Set(k, v)
	}
	return &shared.EmptyHttpFilter{}
}

// -----------------------------------------------------------------------------
// ListMetadataCallbacks
// -----------------------------------------------------------------------------

type ListMetadataCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *ListMetadataCallbacksConfigFactory) Create(_ shared.HttpFilterConfigHandle, _ []byte) (shared.HttpFilterFactory, error) {
	return &ListMetadataCallbacksFilterFactory{}, nil
}

type ListMetadataCallbacksFilterFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *ListMetadataCallbacksFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &ListMetadataCallbacksFilter{handle: handle}
}

type ListMetadataCallbacksFilter struct {
	shared.EmptyHttpFilter
	handle shared.HttpFilterHandle
}

func (f *ListMetadataCallbacksFilter) OnRequestHeaders(_ shared.HeaderMap, _ bool) shared.HeadersStatus {
	// Build a number list: [10.0, 20.0, 30.0]
	f.handle.AddMetadataListNumber("ns", "numbers", 10.0)
	f.handle.AddMetadataListNumber("ns", "numbers", 20.0)
	f.handle.AddMetadataListNumber("ns", "numbers", 30.0)
	// Build a string list: ["hello", "world"]
	f.handle.AddMetadataListString("ns", "strings", "hello")
	f.handle.AddMetadataListString("ns", "strings", "world")
	// Build a bool list: [true, false]
	f.handle.AddMetadataListBool("ns", "bools", true)
	f.handle.AddMetadataListBool("ns", "bools", false)
	return shared.HeadersStatusContinue
}

func (f *ListMetadataCallbacksFilter) OnResponseHeaders(headers shared.HeaderMap, _ bool) shared.HeadersStatus {
	source := shared.MetadataSourceTypeDynamic

	// Expose number list via response headers.
	numSize, ok := f.handle.GetMetadataListSize(source, "ns", "numbers")
	if ok {
		headers.Set("x-list-num-size", strconv.Itoa(numSize))
		for i := 0; i < numSize; i++ {
			val, ok := f.handle.GetMetadataListNumber(source, "ns", "numbers", i)
			if ok {
				headers.Set(fmt.Sprintf("x-list-num-%d", i), strconv.Itoa(int(val)))
			}
		}
	}

	// Expose string list via response headers.
	strSize, ok := f.handle.GetMetadataListSize(source, "ns", "strings")
	if ok {
		headers.Set("x-list-str-size", strconv.Itoa(strSize))
		for i := 0; i < strSize; i++ {
			val, ok := f.handle.GetMetadataListString(source, "ns", "strings", i)
			if ok {
				headers.Set(fmt.Sprintf("x-list-str-%d", i), string(val.ToBytes()))
			}
		}
	}

	// Expose bool list via response headers.
	boolSize, ok := f.handle.GetMetadataListSize(source, "ns", "bools")
	if ok {
		headers.Set("x-list-bool-size", strconv.Itoa(boolSize))
		for i := 0; i < boolSize; i++ {
			val, ok := f.handle.GetMetadataListBool(source, "ns", "bools", i)
			if ok {
				if val {
					headers.Set(fmt.Sprintf("x-list-bool-%d", i), "true")
				} else {
					headers.Set(fmt.Sprintf("x-list-bool-%d", i), "false")
				}
			}
		}
	}

	return shared.HeadersStatusContinue
}

// -----------------------------------------------------------------------------
// LogLevel
// -----------------------------------------------------------------------------

type LogLevelConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *LogLevelConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &LogLevelFilterFactory{
		configLogLevel:     handle.GetLogLevel(),
		configInfoEnabled:  handle.IsLogLevelEnabled(shared.LogLevelInfo),
		configErrorEnabled: handle.IsLogLevelEnabled(shared.LogLevelError),
	}, nil
}

type LogLevelFilterFactory struct {
	shared.EmptyHttpFilterFactory
	configLogLevel     shared.LogLevel
	configInfoEnabled  bool
	configErrorEnabled bool
}

func (f *LogLevelFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &LogLevelFilter{
		handle:             handle,
		configLogLevel:     f.configLogLevel,
		configInfoEnabled:  f.configInfoEnabled,
		configErrorEnabled: f.configErrorEnabled,
	}
}

type LogLevelFilter struct {
	shared.EmptyHttpFilter
	handle             shared.HttpFilterHandle
	configLogLevel     shared.LogLevel
	configInfoEnabled  bool
	configErrorEnabled bool
}

func (p *LogLevelFilter) OnResponseHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	// tests http filter handle
	headers.Set("x-log-level", strconv.FormatUint(uint64(p.handle.GetLogLevel()), 10))
	headers.Set("x-log-info-enabled", strconv.FormatBool(p.handle.IsLogLevelEnabled(shared.LogLevelInfo)))
	headers.Set("x-log-error-enabled", strconv.FormatBool(p.handle.IsLogLevelEnabled(shared.LogLevelError)))
	// tests filter config handle
	headers.Set("x-config-log-level", strconv.FormatUint(uint64(p.configLogLevel), 10))
	headers.Set("x-config-log-info-enabled", strconv.FormatBool(p.configInfoEnabled))
	headers.Set("x-config-log-error-enabled", strconv.FormatBool(p.configErrorEnabled))
	return shared.HeadersStatusContinue
}

// -----------------------------------------------------------------------------
// GenericSecretCallbacks
// -----------------------------------------------------------------------------

// GenericSecretCallbacksConfigFactory subscribes to a generic secret at config load and exposes the
// value on the response, both as read per-stream and as read from the config context during
// initialization.
type GenericSecretCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *GenericSecretCallbacksConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	// A secret that is not configured anywhere cannot be subscribed to.
	if id := handle.SubscribeGenericSecret("not_configured", ""); id != 0 {
		return nil, fmt.Errorf("subscribing to an unconfigured secret unexpectedly succeeded: %d", id)
	}

	secret := handle.SubscribeGenericSecret(string(config), "")
	if secret == 0 {
		return nil, fmt.Errorf("failed to subscribe to the secret %q", string(config))
	}

	// The value is readable right away from the config context, since a static secret is available
	// before any request is served.
	value, ok := handle.GetGenericSecret(secret)
	if !ok {
		return nil, fmt.Errorf("failed to read the secret %q", string(config))
	}
	return &GenericSecretCallbacksFilterFactory{
		secret: secret,
		// The buffer aliases Envoy memory that is only valid for this callback, so copy it.
		valueAtConfig: string(value.ToBytes()),
	}, nil
}

type GenericSecretCallbacksFilterFactory struct {
	shared.EmptyHttpFilterFactory
	secret        shared.GenericSecretID
	valueAtConfig string
}

func (f *GenericSecretCallbacksFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &GenericSecretCallbacksFilter{
		handle:        handle,
		secret:        f.secret,
		valueAtConfig: f.valueAtConfig,
	}
}

type GenericSecretCallbacksFilter struct {
	shared.EmptyHttpFilter
	handle        shared.HttpFilterHandle
	secret        shared.GenericSecretID
	valueAtConfig string
}

func (p *GenericSecretCallbacksFilter) OnResponseHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	value, ok := p.handle.GetGenericSecret(p.secret)
	assertEq(ok, true, "reading the subscribed secret")
	headers.Set("x-secret-value", value.ToUnsafeString())
	headers.Set("x-secret-value-at-config", p.valueAtConfig)

	// An ID that was never returned by a subscription is not readable.
	_, ok = p.handle.GetGenericSecret(shared.GenericSecretID(12345))
	assertEq(ok, false, "reading an unknown secret ID")

	return shared.HeadersStatusContinue
}

// -----------------------------------------------------------------------------
// RuntimeValues
// -----------------------------------------------------------------------------

// RuntimeValuesConfigFactory reads every runtime type at config creation and caches the values so
// the filter can echo them back on the response, and keeps its handle to read one again from the
// worker thread of each stream.
type RuntimeValuesConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *RuntimeValuesConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &RuntimeValuesFilterFactory{
		boolValue:     handle.GetRuntimeBool("test.runtime_bool", false),
		intValue:      handle.GetRuntimeInt("test.runtime_int", 7),
		numberValue:   handle.GetRuntimeNumber("test.runtime_number", 0.5),
		missingBool:   handle.GetRuntimeBool("test.runtime_missing_bool", true),
		missingInt:    handle.GetRuntimeInt("test.runtime_missing_int", 1234),
		missingNumber: handle.GetRuntimeNumber("test.runtime_missing_number", 2.5),
		configHandle:  handle,
	}, nil
}

type RuntimeValuesFilterFactory struct {
	shared.EmptyHttpFilterFactory
	// Kept from config creation to read the runtime again on the worker thread of a stream.
	configHandle  shared.HttpFilterConfigHandle
	boolValue     bool
	intValue      uint64
	numberValue   float64
	missingBool   bool
	missingInt    uint64
	missingNumber float64
}

func (f *RuntimeValuesFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &RuntimeValuesFilter{factory: f}
}

type RuntimeValuesFilter struct {
	shared.EmptyHttpFilter
	factory *RuntimeValuesFilterFactory
}

func (p *RuntimeValuesFilter) OnResponseHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	f := p.factory
	headers.Set("x-runtime-bool", strconv.FormatBool(f.boolValue))
	headers.Set("x-runtime-int", strconv.FormatUint(f.intValue, 10))
	headers.Set("x-runtime-number", strconv.FormatFloat(f.numberValue, 'g', -1, 64))
	headers.Set("x-runtime-missing-bool", strconv.FormatBool(f.missingBool))
	headers.Set("x-runtime-missing-int", strconv.FormatUint(f.missingInt, 10))
	headers.Set("x-runtime-missing-number", strconv.FormatFloat(f.missingNumber, 'g', -1, 64))
	// These run on the worker thread of the stream.
	headers.Set("x-worker-runtime-int",
		strconv.FormatUint(f.configHandle.GetRuntimeInt("test.runtime_int", 7), 10))
	headers.Set("x-worker-runtime-missing-int",
		strconv.FormatUint(f.configHandle.GetRuntimeInt("test.runtime_missing_int", 1234), 10))
	return shared.HeadersStatusContinue
}

// FilterStateObjectRecreateConfigFactory checks that a Request-lifespan object survives
// recreate_stream and a FilterChain-lifespan one does not.
type FilterStateObjectRecreateConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *FilterStateObjectRecreateConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &FilterStateObjectRecreateFilterFactory{}, nil
}

type FilterStateObjectRecreateFilterFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *FilterStateObjectRecreateFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &FilterStateObjectRecreateFilter{handle: handle}
}

type FilterStateObjectRecreateFilter struct {
	shared.EmptyHttpFilter
	handle shared.HttpFilterHandle
}

type liveExchange struct {
	tokens chan uint64
}

const liveObjectKey = "envoy.test.live_object"

func (p *FilterStateObjectRecreateFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	object, ok := p.handle.GetFilterStateObject(liveObjectKey)
	if !ok {
		exchange := &liveExchange{tokens: make(chan uint64, 1)}
		exchange.tokens <- 0xABCD
		if !p.handle.SetFilterStateObject(liveObjectKey, exchange, shared.FilterStateLifeSpanRequest) {
			panic("failed to store live object")
		}
		if !p.handle.SetFilterStateObject(liveObjectKey+".filter_chain",
			"filter chain marker", shared.FilterStateLifeSpanFilterChain) {
			panic("failed to store filter chain marker")
		}
		if !p.handle.RecreateStream(nil) {
			panic("failed to recreate stream")
		}
		return shared.HeadersStatusStop
	}

	exchange := object.(*liveExchange)
	if _, ok := p.handle.GetFilterStateObject(liveObjectKey + ".filter_chain"); ok {
		p.handle.SendLocalResponse(500, nil, []byte("filter chain object survived recreate"), "")
		return shared.HeadersStatusStop
	}
	token := <-exchange.tokens
	p.handle.SendLocalResponse(200,
		[][2]string{{"x-live-object-value", fmt.Sprintf("%#x", token)}}, nil, "")
	return shared.HeadersStatusStop
}

// -----------------------------------------------------------------------------
// LoadShedPoint
// -----------------------------------------------------------------------------

// LoadShedPointConfigFactory creates filters that send a local reply when the load shed point
// named in the filter config sheds the request. Otherwise the filters tell the upstream in a
// request header whether they got the load shed point.
type LoadShedPointConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *LoadShedPointConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &LoadShedPointFilterFactory{loadShedPoint: handle.GetLoadShedPoint(string(config))}, nil
}

type LoadShedPointFilterFactory struct {
	shared.EmptyHttpFilterFactory
	loadShedPoint shared.LoadShedPoint
}

func (f *LoadShedPointFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &LoadShedPointFilter{
		handle:           handle,
		hasLoadShedPoint: f.loadShedPoint != nil,
		shedLoad:         f.loadShedPoint != nil && f.loadShedPoint.ShouldShedLoad(),
	}
}

type LoadShedPointFilter struct {
	shared.EmptyHttpFilter
	handle           shared.HttpFilterHandle
	hasLoadShedPoint bool
	shedLoad         bool
}

func (p *LoadShedPointFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	if !p.shedLoad {
		if p.hasLoadShedPoint {
			headers.Set("x-load-shed-point", "present")
		} else {
			headers.Set("x-load-shed-point", "absent")
		}
		return shared.HeadersStatusContinue
	}
	p.handle.SendLocalResponse(503, nil, []byte("shed"), "")
	return shared.HeadersStatusStop
}
