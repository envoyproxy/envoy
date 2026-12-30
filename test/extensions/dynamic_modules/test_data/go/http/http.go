package main

import (
	"errors"
	"fmt"

	sdk "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go"
	_ "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/abi"
	"github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/shared"
	"github.com/envoyproxy/envoy/test/extensions/dynamic_modules/test_data/go/pending_task"
)

func init() {
	sdk.RegisterHttpFilterConfigFactories(map[string]shared.HttpFilterConfigFactory{
		"downstream_direct_remote_address": &downstreamDirectRemoteAddressConfigFactory{},
		"stats_callbacks":                  &statsCallbacksConfigFactory{},
		"header_callbacks":                 &headerCallbacksConfigFactory{},
		"local_reply_callbacks":            &localReplyCallbacksConfigFactory{},
		"reset_stream":                     &resetStreamConfigFactory{},
		"send_go_away_and_close":           &sendGoAwayAndCloseConfigFactory{},
		"recreate_stream":                  &recreateStreamConfigFactory{},
		"socket_option_callbacks":          &socketOptionCallbacksConfigFactory{},
		"span_callbacks":                   &spanCallbacksConfigFactory{},
		"span_across_callbacks":            &spanAcrossCallbacksConfigFactory{},
		"cluster_callbacks":                &clusterCallbacksConfigFactory{},
		"send_response":                    &sendResponseConfigFactory{},
		"dynamic_metadata_callbacks":       &dynamicMetadataCallbacksConfigFactory{},
		"filter_state_callbacks":           &filterStateCallbacksConfigFactory{},
		"filter_state_object_callbacks":    &filterStateObjectCallbacksConfigFactory{},
		"body_callbacks":                   &bodyCallbacksConfigFactory{},
		"config_init_failure":              &configInitFailureConfigFactory{},
		"pending_task":                     &pendingTaskConfigFactory{},
	})
}

func main() {}

type downstreamDirectRemoteAddressConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *downstreamDirectRemoteAddressConfigFactory) Create(shared.HttpFilterConfigHandle,
	[]byte) (shared.HttpFilterFactory, error) {
	return &downstreamDirectRemoteAddressFilterFactory{}, nil
}

type downstreamDirectRemoteAddressFilterFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *downstreamDirectRemoteAddressFilterFactory) Create(h shared.HttpFilterHandle) shared.HttpFilter {
	return &downstreamDirectRemoteAddressFilter{handle: h}
}

type downstreamDirectRemoteAddressFilter struct {
	shared.EmptyHttpFilter
	handle shared.HttpFilterHandle
}

func (f *downstreamDirectRemoteAddressFilter) OnRequestHeaders(headers shared.HeaderMap,
	_ bool) shared.HeadersStatus {
	address, ok := f.handle.GetDownstreamDirectRemoteAddress()
	if ok {
		headers.Set("x-downstream-peer", address.ToUnsafeString())
	} else {
		headers.Set("x-downstream-peer", "unavailable")
	}
	return shared.HeadersStatusContinue
}

// --- config_init_failure ---
type configInitFailureConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *configInitFailureConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return nil, fmt.Errorf("config init failure")
}

// --- stats_callbacks ---
type statsCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

type statsCallbacksFactory struct {
	shared.EmptyHttpFilterFactory
	streamsTotal      shared.MetricID
	concurrentStreams shared.MetricID
	magicNumber       shared.MetricID
	ones              shared.MetricID
	testCounterVec    shared.MetricID
	testGaugeVec      shared.MetricID
	testHistogramVec  shared.MetricID
}

func (f *statsCallbacksConfigFactory) Create(handle shared.HttpFilterConfigHandle, config []byte) (shared.HttpFilterFactory, error) {
	pluginFactory := &statsCallbacksFactory{}
	pluginFactory.streamsTotal, _ = handle.DefineCounter("streams_total")
	pluginFactory.concurrentStreams, _ = handle.DefineGauge("concurrent_streams")
	pluginFactory.ones, _ = handle.DefineHistogram("ones")
	pluginFactory.magicNumber, _ = handle.DefineGauge("magic_number")
	pluginFactory.testCounterVec, _ = handle.DefineCounter("test_counter_vec", "test_label")
	pluginFactory.testGaugeVec, _ = handle.DefineGauge("test_gauge_vec", "test_label")
	pluginFactory.testHistogramVec, _ = handle.DefineHistogram("test_histogram_vec", "test_label")
	return pluginFactory, nil
}

type statsCallbacksFilter struct {
	factory *statsCallbacksFactory
	handle  shared.HttpFilterHandle
	shared.EmptyHttpFilter
}

func (f *statsCallbacksFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	handle.IncrementCounterValue(f.streamsTotal, 1)
	handle.IncrementGaugeValue(f.concurrentStreams, 1)
	handle.SetGaugeValue(f.magicNumber, 42)
	handle.IncrementCounterValue(f.testCounterVec, 1, "increment")
	handle.IncrementGaugeValue(f.testGaugeVec, 1, "increase")
	handle.IncrementGaugeValue(f.testGaugeVec, 10, "decrease")
	handle.DecrementGaugeValue(f.testGaugeVec, 8, "decrease")
	handle.SetGaugeValue(f.testGaugeVec, 9001, "set")
	handle.RecordHistogramValue(f.testHistogramVec, 1, "record")

	return &statsCallbacksFilter{factory: f, handle: handle}
}

func (p *statsCallbacksFilter) OnRequestHeaders(headers shared.HeaderMap, endOfStream bool) shared.HeadersStatus {
	p.handle.RecordHistogramValue(p.factory.ones, 1)
	header := headers.GetOne("header").ToUnsafeString()
	p.handle.IncrementCounterValue(p.factory.testCounterVec, 1, header)
	p.handle.IncrementGaugeValue(p.factory.testGaugeVec, 1, header)
	p.handle.RecordHistogramValue(p.factory.testHistogramVec, 1, header)
	return shared.HeadersStatusContinue
}

func (p *statsCallbacksFilter) OnStreamComplete() {
	p.handle.DecrementGaugeValue(p.factory.concurrentStreams, 1)
	localVar := "local_var"
	p.handle.IncrementCounterValue(p.factory.testCounterVec, 1, localVar)
	p.handle.IncrementGaugeValue(p.factory.testGaugeVec, 1, localVar)
	p.handle.RecordHistogramValue(p.factory.testHistogramVec, 1, localVar)
}

// --- header_callbacks ---
type headerCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}
type headerCallbacksFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *headerCallbacksConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &headerCallbacksFactory{}, nil
}

type headerCallbacksFilter struct {
	handle shared.HttpFilterHandle
	shared.EmptyHttpFilter
}

func (f *headerCallbacksFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &headerCallbacksFilter{handle: handle}
}

func (p *headerCallbacksFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	p.handle.ClearRouteCache()
	p.handle.RefreshRouteCluster()
	p.handle.DrainConnectionUponCompletion()

	testHeaders(headers)

	// Attribute tests
	if val, ok := p.handle.GetAttributeNumber(shared.AttributeIDSourcePort); !ok || val != 1234 {
		panic(fmt.Sprintf("source port mismatch: %v", val))
	}
	if _, ok := p.handle.GetAttributeString(shared.AttributeIDSourceAddress); !ok {
		panic("source address not found")
	}
	if workerIndex := p.handle.GetWorkerIndex(); workerIndex != 0 {
		panic(fmt.Sprintf("worker index mismatch: %d", workerIndex))
	}

	return shared.HeadersStatusContinue
}

func (p *headerCallbacksFilter) OnRequestTrailers(trailers shared.HeaderMap) shared.TrailersStatus {
	testHeaders(trailers)
	return shared.TrailersStatusContinue
}

func (p *headerCallbacksFilter) OnResponseHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	testHeaders(headers)
	return shared.HeadersStatusContinue
}

func (p *headerCallbacksFilter) OnResponseTrailers(trailers shared.HeaderMap) shared.TrailersStatus {
	testHeaders(trailers)
	return shared.TrailersStatusContinue
}

func testHeaders(headers shared.HeaderMap) {
	// Test single getter API
	if val := headers.GetOne("single").ToUnsafeString(); val != "value" {
		panic(fmt.Sprintf("header single mismatch: %s", val))
	}
	if val := headers.GetOne("non-exist").ToUnsafeString(); val != "" {
		panic(fmt.Sprintf("header non-exist found: %s", val))
	}

	// Test multi getter API
	vals := headers.Get("multi")
	if len(vals) != 2 || vals[0].ToUnsafeString() != "value1" || vals[1].ToUnsafeString() != "value2" {
		panic(fmt.Sprintf("header multi mismatch: %v", vals))
	}
	if len(headers.Get("non-exist")) != 0 {
		panic("header non-exist found/not empty")
	}

	// Test setter API
	headers.Set("new", "value")
	if headers.GetOne("new").ToUnsafeString() != "value" {
		panic("header new mismatch")
	}
	headers.Remove("to-be-deleted")

	// Test adder API
	headers.Add("multi", "value3")
	newVals := headers.Get("multi")
	if len(newVals) != 3 || newVals[0].ToUnsafeString() != "value1" || newVals[1].ToUnsafeString() != "value2" || newVals[2].ToUnsafeString() != "value3" {
		panic(fmt.Sprintf("header multi values mismatch: %v", newVals))
	}

	// Test all getter API
	all := headers.GetAll()
	if len(all) != 5 {
		panic(fmt.Sprintf("header all length mismatch: %d", len(all)))
	}
	if all[0][0].ToUnsafeString() != "single" || all[0][1].ToUnsafeString() != "value" ||
		all[1][0].ToUnsafeString() != "multi" || all[1][1].ToUnsafeString() != "value1" ||
		all[2][0].ToUnsafeString() != "multi" || all[2][1].ToUnsafeString() != "value2" ||
		all[3][0].ToUnsafeString() != "new" || all[3][1].ToUnsafeString() != "value" ||
		all[4][0].ToUnsafeString() != "multi" || all[4][1].ToUnsafeString() != "value3" {
		panic(fmt.Sprintf("header all mismatch: %v", all))
	}
}

// --- send_response ---
type sendResponseConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}
type sendResponseFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *sendResponseConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &sendResponseFactory{}, nil
}

type sendResponseFilter struct {
	handle shared.HttpFilterHandle
	shared.EmptyHttpFilter
}

func (f *sendResponseFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &sendResponseFilter{handle: handle}
}

func (p *sendResponseFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	p.handle.SendLocalResponse(200, [][2]string{{"header1", "value1"}, {"header2", "value2"}},
		[]byte("Hello, World!"), "")
	return shared.HeadersStatusStop
}

// --- local_reply_callbacks ---
type localReplyCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

type localReplyCallbacksFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *localReplyCallbacksConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &localReplyCallbacksFactory{}, nil
}

type localReplyCallbacksFilter struct {
	handle shared.HttpFilterHandle
	shared.EmptyHttpFilter
}

func (f *localReplyCallbacksFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &localReplyCallbacksFilter{handle: handle}
}

func (p *localReplyCallbacksFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	return shared.HeadersStatusContinue
}

func (p *localReplyCallbacksFilter) OnLocalReply(responseCode uint32, details shared.UnsafeEnvoyBuffer, resetImminent bool) shared.LocalReplyStatus {
	return shared.LocalReplyStatusContinueAndResetStream
}

// --- reset_stream ---
type resetStreamConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

type resetStreamFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *resetStreamConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &resetStreamFactory{}, nil
}

type resetStreamFilter struct {
	handle shared.HttpFilterHandle
	shared.EmptyHttpFilter
}

func (f *resetStreamFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &resetStreamFilter{handle: handle}
}

func (p *resetStreamFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	_ = shared.HttpFilterStreamResetReasonLocalRefusedStreamReset
	p.handle.ResetStream(shared.HttpFilterStreamResetReasonLocalReset, "details")
	return shared.HeadersStatusContinue
}

// --- send_go_away_and_close ---
type sendGoAwayAndCloseConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

type sendGoAwayAndCloseFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *sendGoAwayAndCloseConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &sendGoAwayAndCloseFactory{}, nil
}

type sendGoAwayAndCloseFilter struct {
	handle shared.HttpFilterHandle
	shared.EmptyHttpFilter
}

func (f *sendGoAwayAndCloseFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &sendGoAwayAndCloseFilter{handle: handle}
}

func (p *sendGoAwayAndCloseFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	p.handle.SendGoAwayAndClose(true)
	return shared.HeadersStatusContinue
}

// --- recreate_stream ---
type recreateStreamConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

type recreateStreamFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *recreateStreamConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &recreateStreamFactory{}, nil
}

type recreateStreamFilter struct {
	handle shared.HttpFilterHandle
	shared.EmptyHttpFilter
}

func (f *recreateStreamFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &recreateStreamFilter{handle: handle}
}

func (p *recreateStreamFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	if !p.handle.RecreateStream([][2]string{{":status", "302"}, {"location", "/recreated"}}) {
		panic("failed to recreate stream")
	}
	return shared.HeadersStatusContinue
}

// --- socket_option_callbacks ---
type socketOptionCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

type socketOptionCallbacksFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *socketOptionCallbacksConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &socketOptionCallbacksFactory{}, nil
}

type socketOptionCallbacksFilter struct {
	handle shared.HttpFilterHandle
	shared.EmptyHttpFilter
}

func (f *socketOptionCallbacksFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &socketOptionCallbacksFilter{handle: handle}
}

func (p *socketOptionCallbacksFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	if !p.handle.SetSocketOptionInt(1, 2, shared.SocketOptionStatePrebind, shared.SocketDirectionUpstream, 123) {
		panic("failed to set int socket option")
	}
	if !p.handle.SetSocketOptionBytes(3, 4, shared.SocketOptionStateBound, shared.SocketDirectionUpstream, []byte("socket-bytes")) {
		panic("failed to set bytes socket option")
	}
	if value, ok := p.handle.GetSocketOptionInt(1, 2, shared.SocketOptionStatePrebind, shared.SocketDirectionUpstream); !ok || value != 123 {
		panic(fmt.Sprintf("socket option int mismatch: ok=%v value=%d", ok, value))
	}
	if value, ok := p.handle.GetSocketOptionBytes(3, 4, shared.SocketOptionStateBound, shared.SocketDirectionUpstream); !ok ||
		value.ToUnsafeString() != "socket-bytes" {
		panic(fmt.Sprintf("socket option bytes mismatch: ok=%v value=%q", ok, value.ToUnsafeString()))
	}
	headers.Set("x-socket-option-callbacks", "true")
	return shared.HeadersStatusContinue
}

// --- span_callbacks ---
type spanCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

type spanCallbacksFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *spanCallbacksConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &spanCallbacksFactory{}, nil
}

type spanCallbacksFilter struct {
	handle shared.HttpFilterHandle
	shared.EmptyHttpFilter
}

func (f *spanCallbacksFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &spanCallbacksFilter{handle: handle}
}

func (p *spanCallbacksFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	if span := p.handle.GetActiveSpan(); span != nil {
		span.SetTag("key", "value")
		span.SetTags([][2]string{{"batch.key1", "batch.value1"}, {"batch.key2", "batch.value2"}})
		span.SetOperation("operation")
		span.Log("event")
		span.SetSampled(true)
		_, _ = span.GetBaggage("key")
		span.SetBaggage("key", "value")
		_, _ = span.GetTraceID()
		_, _ = span.GetSpanID()
		headers.Set("x-span-sampled", fmt.Sprintf("%t", span.IsSampled()))
		if child := span.SpawnChild("child"); child != nil {
			child.SetTag("child-key", "child-value")
			child.Finish()
		}
	}
	headers.Set("x-span-callbacks", "true")
	return shared.HeadersStatusContinue
}

// --- span_across_callbacks ---
type spanAcrossCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

type spanAcrossCallbacksFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *spanAcrossCallbacksConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &spanAcrossCallbacksFactory{}, nil
}

// spanAcrossCallbacksFilter spawns a child span in OnRequestHeaders, keeps it, and finishes it in
// OnRequestTrailers to show that a span can outlive the event hook that created it.
type spanAcrossCallbacksFilter struct {
	handle    shared.HttpFilterHandle
	childSpan shared.ChildSpan
	shared.EmptyHttpFilter
}

func (f *spanAcrossCallbacksFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &spanAcrossCallbacksFilter{handle: handle}
}

func (p *spanAcrossCallbacksFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	if span := p.handle.GetActiveSpan(); span != nil {
		p.childSpan = span.SpawnChild("child")
	}
	headers.Set("x-span-stored", "true")
	return shared.HeadersStatusContinue
}

func (p *spanAcrossCallbacksFilter) OnRequestTrailers(
	trailers shared.HeaderMap) shared.TrailersStatus {
	if p.childSpan != nil {
		p.childSpan.SetTag("child-key", "child-value")
		p.childSpan.Finish()
		p.childSpan = nil
	}
	return shared.TrailersStatusContinue
}

// --- cluster_callbacks ---
type clusterCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

type clusterCallbacksFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *clusterCallbacksConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &clusterCallbacksFactory{}, nil
}

type clusterCallbacksFilter struct {
	handle shared.HttpFilterHandle
	shared.EmptyHttpFilter
}

func (f *clusterCallbacksFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &clusterCallbacksFilter{handle: handle}
}

func (p *clusterCallbacksFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	if clusterName, ok := p.handle.GetClusterName(); !ok || clusterName.ToUnsafeString() != "fake_cluster" {
		panic(fmt.Sprintf("cluster name mismatch: ok=%v name=%q", ok, clusterName.ToUnsafeString()))
	}
	if counts, ok := p.handle.GetClusterHostCounts(0); !ok || counts.Total != 3 || counts.Healthy != 2 || counts.Degraded != 1 {
		panic(fmt.Sprintf("cluster host counts mismatch: ok=%v counts=%+v", ok, counts))
	}
	if !p.handle.SetUpstreamOverrideHost("127.0.0.1:1", false) {
		panic("failed to set upstream override host")
	}
	headers.Set("x-cluster-callbacks", "true")
	return shared.HeadersStatusContinue
}

// --- dynamic_metadata_callbacks ---
type dynamicMetadataCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}
type dynamicMetadataCallbacksFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *dynamicMetadataCallbacksConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &dynamicMetadataCallbacksFactory{}, nil
}

type dynamicMetadataCallbacksFilter struct {
	handle shared.HttpFilterHandle
	shared.EmptyHttpFilter
}

func (f *dynamicMetadataCallbacksFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &dynamicMetadataCallbacksFilter{handle: handle}
}
func (p *dynamicMetadataCallbacksFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	// No namespace.
	if noNamespace, ok := p.handle.GetMetadataNumber(shared.MetadataSourceTypeDynamic,
		"no_namespace", "key"); ok {
		panic(fmt.Sprintf("expected no metadata, got %v", noNamespace))
	}

	// Set a number.
	p.handle.SetMetadata("ns_req_header", "key", float64(123.0))
	if val, ok := p.handle.GetMetadataNumber(shared.MetadataSourceTypeDynamic,
		"ns_req_header", "key"); !ok || val != 123.0 {
		panic(fmt.Sprintf("metadata key mismatch: %v", val))
	}

	// Try getting a number as string.
	if _, ok := p.handle.GetMetadataString(shared.MetadataSourceTypeDynamic,
		"ns_req_header", "key"); ok {
		panic("metadata type mismatch not detected")
	}

	// Set a whole namespace from a serialized google.protobuf.Struct { "k": "v" }, asserted
	// end-to-end by the C++ integration test in filter_test.cc. The bytes are hand-encoded because
	// the test module has no protobuf dependency:
	//   0a 08              field 1 (fields), LEN 8
	//     0a 01 6b           entry.key   = "k"
	//     12 03 1a 01 76     entry.value = Value { string_value = "v" }
	p.handle.SetMetadataStruct("ns_req_header_struct",
		[]byte{0x0a, 0x08, 0x0a, 0x01, 0x6b, 0x12, 0x03, 0x1a, 0x01, 0x76})

	// Set a whole typed namespace from a serialized google.protobuf.Any, asserted end-to-end by
	// the C++ integration test in filter_test.cc. The bytes are hand-encoded because the test
	// module has no protobuf dependency:
	//   0a 03 74 2f 78     field 1 (type_url) = "t/x"
	//   12 02 01 02        field 2 (value)    = 0x01 0x02
	p.handle.SetTypedMetadata("ns_req_header_typed",
		[]byte{0x0a, 0x03, 0x74, 0x2f, 0x78, 0x12, 0x02, 0x01, 0x02})
	if typeURL, value, ok := p.handle.GetTypedMetadata(shared.MetadataSourceTypeDynamic, "ns_req_header_typed"); !ok || typeURL.ToUnsafeString() != "t/x" || value.ToUnsafeString() != "\x01\x02" {
		panic("typed metadata mismatch")
	}
	if _, _, ok := p.handle.GetTypedMetadata(shared.MetadataSourceTypeDynamic, "missing"); ok {
		panic("unexpected typed metadata")
	}

	// Try getting metadata from router, cluster, and host.
	if val, ok := p.handle.GetMetadataString(shared.MetadataSourceTypeRoute,
		"metadata", "route_key"); !ok || val.ToUnsafeString() != "route" {
		panic(fmt.Sprintf("route metadata mismatch: %v", val))
	}
	if val, ok := p.handle.GetMetadataString(shared.MetadataSourceTypeCluster,
		"metadata", "cluster_key"); !ok || val.ToUnsafeString() != "cluster" {
		panic(fmt.Sprintf("cluster metadata mismatch: %v", val))
	}
	if val, ok := p.handle.GetMetadataString(shared.MetadataSourceTypeHost,
		"metadata", "host_key"); !ok || val.ToUnsafeString() != "host" {
		panic(fmt.Sprintf("host metadata mismatch: %v", val))
	}

	return shared.HeadersStatusContinue
}

func (p *dynamicMetadataCallbacksFilter) OnRequestBody(body shared.BodyBuffer, endOfStream bool) shared.BodyStatus {
	// No namespace.
	if _, ok := p.handle.GetMetadataString(shared.MetadataSourceTypeDynamic, "ns_req_body", "key"); ok {
		panic("expected no metadata")
	}
	// Set a string.
	p.handle.SetMetadata("ns_req_body", "key", "value")
	if val, ok := p.handle.GetMetadataString(shared.MetadataSourceTypeDynamic, "ns_req_body", "key"); !ok || val.ToUnsafeString() != "value" {
		panic("metadata key mismatch")
	}
	// An empty string value is present.
	p.handle.SetMetadata("ns_req_body", "empty_key", "")
	if val, ok := p.handle.GetMetadataString(shared.MetadataSourceTypeDynamic, "ns_req_body", "empty_key"); !ok || val.ToUnsafeString() != "" {
		panic("empty metadata string read as absent")
	}
	// Try getting a string as number.
	if _, ok := p.handle.GetMetadataNumber(shared.MetadataSourceTypeDynamic, "ns_req_body", "key"); ok {
		panic("metadata type mismatch")
	}
	return shared.BodyStatusContinue
}

func (p *dynamicMetadataCallbacksFilter) OnResponseHeaders(headers shared.HeaderMap, endOfStream bool) shared.HeadersStatus {
	// No namespace.
	if _, ok := p.handle.GetMetadataString(shared.MetadataSourceTypeDynamic, "ns_res_header", "key"); ok {
		panic("expected no metadata")
	}
	// Set a number.
	p.handle.SetMetadata("ns_res_header", "key", 123.0)
	if val, ok := p.handle.GetMetadataNumber(shared.MetadataSourceTypeDynamic, "ns_res_header", "key"); !ok || val != 123.0 {
		panic(fmt.Sprintf("metadata key mismatch: %v", val))
	}
	// Try getting a number as string.
	if _, ok := p.handle.GetMetadataString(shared.MetadataSourceTypeDynamic, "ns_res_header", "key"); ok {
		panic("metadata type mismatch")
	}
	return shared.HeadersStatusContinue
}

func (p *dynamicMetadataCallbacksFilter) OnResponseBody(body shared.BodyBuffer, endOfStream bool) shared.BodyStatus {
	// No namespace.
	if _, ok := p.handle.GetMetadataString(shared.MetadataSourceTypeDynamic, "ns_res_body", "key"); ok {
		panic("expected no metadata")
	}
	// Set a string.
	p.handle.SetMetadata("ns_res_body", "key", "value")
	if val, ok := p.handle.GetMetadataString(shared.MetadataSourceTypeDynamic, "ns_res_body", "key"); !ok || val.ToUnsafeString() != "value" {
		panic("metadata key mismatch")
	}
	// Try getting a string as number.
	if _, ok := p.handle.GetMetadataNumber(shared.MetadataSourceTypeDynamic, "ns_res_body", "key"); ok {
		panic("metadata type mismatch")
	}

	// Test bool metadata.
	p.handle.SetMetadata("ns_res_body_bool", "bool_key", true)
	if val, ok := p.handle.GetMetadataBool(shared.MetadataSourceTypeDynamic, "ns_res_body_bool", "bool_key"); !ok || val != true {
		panic("bool metadata mismatch")
	}
	// Set false.
	p.handle.SetMetadata("ns_res_body_bool", "bool_key", false)
	if val, ok := p.handle.GetMetadataBool(shared.MetadataSourceTypeDynamic, "ns_res_body_bool", "bool_key"); !ok || val != false {
		panic("bool metadata mismatch for false")
	}
	// Try getting bool as string (should fail).
	if _, ok := p.handle.GetMetadataString(shared.MetadataSourceTypeDynamic, "ns_res_body_bool", "bool_key"); ok {
		panic("bool/string type mismatch not detected")
	}
	// Try getting bool as number (should fail).
	if _, ok := p.handle.GetMetadataNumber(shared.MetadataSourceTypeDynamic, "ns_res_body_bool", "bool_key"); ok {
		panic("bool/number type mismatch not detected")
	}

	// Test GetMetadataKeys.
	p.handle.SetMetadata("ns_keys_test", "k1", "v1")
	p.handle.SetMetadata("ns_keys_test", "k2", 2.0)
	p.handle.SetMetadata("ns_keys_test", "k3", true)
	keys := p.handle.GetMetadataKeys(shared.MetadataSourceTypeDynamic, "ns_keys_test")
	if len(keys) != 3 {
		panic(fmt.Sprintf("expected 3 keys, got %d", len(keys)))
	}
	keySet := make(map[string]bool)
	for _, k := range keys {
		keySet[k.ToUnsafeString()] = true
	}
	if !keySet["k1"] || !keySet["k2"] || !keySet["k3"] {
		panic(fmt.Sprintf("missing expected keys: %v", keys))
	}

	// Non-existing namespace returns nil.
	if keys := p.handle.GetMetadataKeys(shared.MetadataSourceTypeDynamic, "non_existing_ns"); keys != nil {
		panic("expected nil keys for non-existing namespace")
	}

	// Test GetMetadataNamespaces - we've set metadata in multiple namespaces across phases.
	namespaces := p.handle.GetMetadataNamespaces(shared.MetadataSourceTypeDynamic)
	if len(namespaces) == 0 {
		panic("expected at least one namespace")
	}
	nsSet := make(map[string]bool)
	for _, ns := range namespaces {
		nsSet[ns.ToUnsafeString()] = true
	}
	// We set "ns_keys_test" and "ns_res_body_bool" above in this phase.
	if !nsSet["ns_keys_test"] {
		panic(fmt.Sprintf("missing ns_keys_test in namespaces: %v", namespaces))
	}
	if !nsSet["ns_res_body_bool"] {
		panic(fmt.Sprintf("missing ns_res_body_bool in namespaces: %v", namespaces))
	}

	// Test list metadata.
	p.handle.AddMetadataListNumber("ns_list", "list_key", 1.0)
	p.handle.AddMetadataListNumber("ns_list", "list_key", 2.0)
	p.handle.AddMetadataListNumber("ns_list", "list_key", 3.0)
	p.handle.AddMetadataListString("ns_list", "str_list_key", "hello")
	p.handle.AddMetadataListString("ns_list", "str_list_key", "world")
	p.handle.AddMetadataListBool("ns_list", "bool_list_key", true)
	p.handle.AddMetadataListBool("ns_list", "bool_list_key", false)

	return shared.BodyStatusContinue
}

// --- filter_state_callbacks ---
type filterStateCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}
type filterStateCallbacksFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *filterStateCallbacksConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &filterStateCallbacksFactory{}, nil
}

type filterStateCallbacksFilter struct {
	handle shared.HttpFilterHandle
	shared.EmptyHttpFilter
}

func (f *filterStateCallbacksFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &filterStateCallbacksFilter{handle: handle}
}

func (p *filterStateCallbacksFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	p.testFilterState("req_header_key", "req_header_value")
	if val, ok := p.handle.GetFilterStateTyped("envoy.test.http_typed_object_for_sdk"); ok {
		panic(fmt.Sprintf("unexpected typed filter state: %s", val.ToUnsafeString()))
	}
	if !p.handle.SetFilterStateTyped("envoy.test.http_typed_object_for_sdk", []byte("typed_value")) {
		panic("failed to set typed filter state")
	}
	if val, ok := p.handle.GetFilterStateTyped("envoy.test.http_typed_object_for_sdk"); !ok ||
		val.ToUnsafeString() != "typed_value" {
		panic(fmt.Sprintf("typed filter state mismatch: ok=%v val=%q", ok, val.ToUnsafeString()))
	}
	const typedKey = "envoy.test.http_typed_object_for_sdk"
	if val, ok := p.handle.GetFilterStateFieldString(typedKey, "value"); !ok || val.ToUnsafeString() != "typed_value" {
		panic("unexpected string field")
	}
	if val, ok := p.handle.GetFilterStateFieldInt(typedKey, "length"); !ok || val != int64(len("typed_value")) {
		panic("unexpected integer field")
	}
	if val, ok := p.handle.GetFilterStateFieldString(typedKey, "empty"); !ok || val.Len != 0 {
		panic("expected a present empty string field")
	}
	if val, ok := p.handle.GetFilterStateFieldInt(typedKey, "zero"); !ok || val != 0 {
		panic("expected a present zero integer field")
	}
	if val, ok := p.handle.GetFilterStateFieldInt(typedKey, "delta"); !ok || val != -42 {
		panic("expected a negative integer field")
	}
	if _, ok := p.handle.GetFilterStateFieldString(typedKey, "length"); ok {
		panic("read integer field as string")
	}
	if _, ok := p.handle.GetFilterStateFieldInt(typedKey, "missing"); ok {
		panic("read missing field as integer")
	}
	if !p.handle.SetFilterStateValue("shared_filter_state_key", []byte("shared_filter_state_value"),
		shared.FilterStateLifeSpanConnection, shared.FilterStateStreamSharingSharedWithUpstreamConnection) {
		panic("failed to set filter state value")
	}
	if val, ok := p.handle.GetFilterState("shared_filter_state_key"); !ok ||
		val.ToUnsafeString() != "shared_filter_state_value" {
		panic(fmt.Sprintf("shared filter state mismatch: ok=%v val=%q", ok, val.ToUnsafeString()))
	}
	if !p.handle.HasFilterState("envoy.test.http_typed_object_for_sdk") {
		panic("expected HasFilterState to return true for existing key")
	}
	if p.handle.HasFilterState("nonexistent_key") {
		panic("expected HasFilterState to return false for missing key")
	}
	return shared.HeadersStatusContinue
}

func (p *filterStateCallbacksFilter) OnRequestBody(body shared.BodyBuffer, endOfStream bool) shared.BodyStatus {
	p.testFilterState("req_body_key", "req_body_value")
	// An empty value is present.
	p.handle.SetFilterState("req_body_empty_key", []byte{})
	if val, ok := p.handle.GetFilterState("req_body_empty_key"); !ok || val.ToUnsafeString() != "" {
		panic("empty filter state read as absent")
	}
	return shared.BodyStatusContinue
}

func (p *filterStateCallbacksFilter) OnRequestTrailers(trailers shared.HeaderMap) shared.TrailersStatus {
	p.testFilterState("req_trailer_key", "req_trailer_value")
	return shared.TrailersStatusContinue
}

func (p *filterStateCallbacksFilter) OnResponseHeaders(headers shared.HeaderMap, endOfStream bool) shared.HeadersStatus {
	p.testFilterState("res_header_key", "res_header_value")
	return shared.HeadersStatusContinue
}

func (p *filterStateCallbacksFilter) OnResponseBody(body shared.BodyBuffer, endOfStream bool) shared.BodyStatus {
	p.testFilterState("res_body_key", "res_body_value")
	return shared.BodyStatusContinue
}

func (p *filterStateCallbacksFilter) OnResponseTrailers(trailers shared.HeaderMap) shared.TrailersStatus {
	p.testFilterState("res_trailer_key", "res_trailer_value")
	return shared.TrailersStatusContinue
}

func (p *filterStateCallbacksFilter) OnStreamComplete() {
	p.testFilterState("stream_complete_key", "stream_complete_value")
}

func (p *filterStateCallbacksFilter) testFilterState(key, value string) {
	p.handle.SetFilterState(key, []byte(value))
	if val, ok := p.handle.GetFilterState(key); !ok || val.ToUnsafeString() != value {
		panic(fmt.Sprintf("filter state %s mismatch", key))
	}
	if _, ok := p.handle.GetFilterState("key"); ok {
		panic("filter state key found")
	}
}

// --- filter_state_object_callbacks ---
type filterStateObjectCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}
type filterStateObjectCallbacksFactory struct {
	shared.EmptyHttpFilterFactory
	configHandle shared.HttpFilterConfigHandle
}

func (f *filterStateObjectCallbacksConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &filterStateObjectCallbacksFactory{configHandle: handle}, nil
}

type filterStateObjectCallbacksFilter struct {
	handle       shared.HttpFilterHandle
	configHandle shared.HttpFilterConfigHandle
	shared.EmptyHttpFilter
}

func (f *filterStateObjectCallbacksFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	filter := &filterStateObjectCallbacksFilter{handle: handle, configHandle: f.configHandle}
	// No stream info yet, so the store fails.
	rejected := filter.newTracked("rejected")
	if handle.SetFilterStateObject("go_object", rejected, shared.FilterStateLifeSpanRequest) {
		panic("store without stream info unexpectedly succeeded")
	}
	if !rejected.destroyed {
		panic("rejected filter state object not destroyed")
	}
	return filter
}

type trackedObject struct {
	name         string
	destroyed    bool
	configHandle shared.HttpFilterConfigHandle
}

func (o *trackedObject) OnFilterStateObjectDestroy() {
	if o.destroyed {
		panic(fmt.Sprintf("filter state object %s destroyed twice", o.name))
	}
	o.destroyed = true
	o.configHandle.Log(shared.LogLevelInfo, "filter state object %s destroyed", o.name)
}

type panickingObject struct{}

func (panickingObject) OnFilterStateObjectDestroy() {
	panic("filter state object destructor panic")
}

func (p *filterStateObjectCallbacksFilter) newTracked(name string) *trackedObject {
	return &trackedObject{name: name, configHandle: p.configHandle}
}

func (p *filterStateObjectCallbacksFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	if _, ok := p.handle.GetFilterStateObject("go_object"); ok {
		panic("unexpected filter state object before store")
	}

	first := p.newTracked("first")
	if !p.handle.SetFilterStateObject("go_object", first, shared.FilterStateLifeSpanRequest) {
		panic("failed to store first filter state object")
	}
	if got, ok := p.handle.GetFilterStateObject("go_object"); !ok || got != any(first) {
		panic(fmt.Sprintf("filter state object mismatch after store: ok=%v got=%v", ok, got))
	}

	second := p.newTracked("second")
	if !p.handle.SetFilterStateObject("go_object", second, shared.FilterStateLifeSpanRequest) {
		panic("failed to overwrite filter state object")
	}
	if !first.destroyed {
		panic("first filter state object not destroyed on overwrite")
	}
	if got, ok := p.handle.GetFilterStateObject("go_object"); !ok || got != any(second) {
		panic(fmt.Sprintf("filter state object mismatch after overwrite: ok=%v got=%v", ok, got))
	}

	if !p.handle.SetFilterStateObject("go_plain_object", "plain", shared.FilterStateLifeSpanRequest) {
		panic("failed to store plain filter state object")
	}
	if got, ok := p.handle.GetFilterStateObject("go_plain_object"); !ok || got != "plain" {
		panic(fmt.Sprintf("plain filter state object mismatch: ok=%v got=%v", ok, got))
	}

	if !p.handle.SetFilterStateObject("go_panicking_object", panickingObject{},
		shared.FilterStateLifeSpanFilterChain) {
		panic("failed to store panicking filter state object")
	}

	p.handle.SetFilterState("go_bytes", []byte("bytes"))
	if _, ok := p.handle.GetFilterStateObject("go_bytes"); ok {
		panic("bytes filter state returned as an object")
	}
	return shared.HeadersStatusContinue
}

// --- body_callbacks ---
type bodyCallbacksConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}
type bodyCallbacksFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *bodyCallbacksConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &bodyCallbacksFactory{}, nil
}

type bodyCallbacksFilter struct {
	shared.EmptyHttpFilter
	handle shared.HttpFilterHandle
}

func (f *bodyCallbacksFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &bodyCallbacksFilter{
		handle: handle,
	}
}

func (p *bodyCallbacksFilter) OnRequestBody(body shared.BodyBuffer, endOfStream bool) shared.BodyStatus {
	receivedBodyChunks := body.GetChunks()
	p.handle.Log(shared.LogLevelInfo, "Received body chunks: %v\n", receivedBodyChunks)
	receivedBodySize := body.GetSize()
	body.Drain(receivedBodySize)
	body.Append([]byte("foo"))
	if endOfStream {
		body.Append([]byte("end"))
	}

	bufferedBody := p.handle.BufferedRequestBody()
	bufferedBodyChunks := bufferedBody.GetChunks()
	p.handle.Log(shared.LogLevelInfo, "Buffered body chunks: %v\n", bufferedBodyChunks)
	bufferedBodySize := bufferedBody.GetSize()
	bufferedBody.Drain(bufferedBodySize)
	bufferedBody.Append([]byte("foo"))
	if endOfStream {
		bufferedBody.Append([]byte("end"))
	}

	return shared.BodyStatusContinue
}

func (p *bodyCallbacksFilter) OnResponseBody(body shared.BodyBuffer, endOfStream bool) shared.BodyStatus {
	receivedBodyChunks := body.GetChunks()
	p.handle.Log(shared.LogLevelInfo, "Received body chunks: %v\n", receivedBodyChunks)
	receivedBodySize := body.GetSize()
	body.Drain(receivedBodySize)
	body.Append([]byte("bar"))
	if endOfStream {
		body.Append([]byte("end"))
	}

	bufferedBody := p.handle.BufferedResponseBody()
	bufferedBodyChunks := bufferedBody.GetChunks()
	p.handle.Log(shared.LogLevelInfo, "Buffered body chunks: %v\n", bufferedBodyChunks)
	bufferedBodySize := bufferedBody.GetSize()
	bufferedBody.Drain(bufferedBodySize)
	bufferedBody.Append([]byte("bar"))
	if endOfStream {
		bufferedBody.Append([]byte("end"))
	}

	return shared.BodyStatusContinue
}

// --- pending_task ---

type pendingTaskConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *pendingTaskConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	factory := &pendingTaskFactory{Owner: pending_task.NewOwner(handle, string(config))}
	factory.StartFactory()
	if factory.Mode == "no_config" {
		return nil, errors.New("no_config")
	}
	return factory, nil
}

type pendingTaskFactory struct {
	shared.EmptyHttpFilterFactory
	pending_task.Owner
}

func (f *pendingTaskFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	filter := &pendingTaskFilter{Owner: pending_task.NewOwner(handle, f.Mode)}
	if f.Mode == "no_filter" {
		filter.Schedule()
		return nil
	}
	return filter
}

func (f *pendingTaskFactory) OnDestroy() { f.DestroyFactory() }

type pendingTaskFilter struct {
	shared.EmptyHttpFilter
	pending_task.Owner
}

func (f *pendingTaskFilter) OnRequestHeaders(shared.HeaderMap, bool) shared.HeadersStatus {
	f.Start()
	return shared.HeadersStatusStop
}

func (f *pendingTaskFilter) OnDestroy() { f.Destroy() }
