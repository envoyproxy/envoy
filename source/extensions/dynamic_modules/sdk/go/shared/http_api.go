//go:generate mockgen -source=http_api.go -destination=mocks/mock_http_api.go -package=mocks
package shared

type HeadersStatus int32

const (
	// '2' is preserved for ContinueAndDontEndStream and is not exposed here.

	// HeadersStatusContinue indicates that the headers can continue to be processed by
	// next plugin in the chain and nothing will be stopped.
	HeadersStatusContinue HeadersStatus = 0
	// HeadersStatusStop indicates that the headers processing should stop at this plugin.
	// And when the body or trailers are received, the onRequestBody or onRequestTrailers
	// of this plugin will be called. And the filter chain will continue or still hang
	// based on the returned status of onRequestBody or onRequestTrailers.
	// Of course the continueRequestStream or continueResponseStream can be called to continue
	// the processing manually.
	HeadersStatusStop HeadersStatus = 1
	// HeadersStatusStopAndBuffer indicates that the headers processing should stop at this plugin.
	// And even if the body or trailers are received, the onRequestBody or onRequestTrailers
	// of this plugin will NOT be called and the body will be buffered. The only way to continue
	// the processing is to call continueRequestStream or continueResponseStream manually.
	// This is useful when you want to wait a certain condition to be met before continuing
	// the processing (For example, waiting for the result of an asynchronous operation).
	HeadersStatusStopAllAndBuffer HeadersStatus = 3
	// Similar to HeadersStatusStopAllAndBuffer. But when there are too big body data buffered,
	// the HeadersStatusStopAllAndBuffer will result in 413 (Payload Too Large) response to the
	// client. But with this status, the watermarking will be used to disable reading from client
	// or server.
	HeadersStatusStopAllAndWatermark HeadersStatus = 4
	HeadersStatusDefault             HeadersStatus = HeadersStatusContinue
)

type BodyStatus int32

const (
	// BodyStatusContinue indicates that the body can continue to be processed by next plugin
	// in the chain. And if the onRequestHeaders or onResponseHeaders of this plugin returned
	// HeadersStatusStop before, the headers processing will continue.
	BodyStatusContinue BodyStatus = 0
	// BodyStatusStopAndBuffer indicates that the body processing should stop at this plugin.
	// And the body will be buffered.
	BodyStatusStopAndBuffer BodyStatus = 1
	// BodyStatusStopAndWatermark indicates that the body processing should stop at this plugin.
	// And watermarking will be used to disable reading from client or server if there are too
	// big body data buffered.
	BodyStatusStopAndWatermark BodyStatus = 2
	// BodyStatusStopNoBuffer indicates that the body processing should stop at this plugin.
	// No body data will be buffered.
	BodyStatusStopNoBuffer BodyStatus = 3
	BodyStatusDefault      BodyStatus = BodyStatusContinue
)

type TrailersStatus int32

const (
	// TrailersStatusContinue indicates that the trailers can continue to be processed by next plugin
	// in the chain. And if the onRequestHeaders, onResponseHeaders, onRequestBody or onResponseBody
	// of this plugin have returned stop status before, the processing will continue after this.
	TrailersStatusContinue TrailersStatus = 0
	// TrailersStatusStop indicates that the trailers processing should stop at this plugin. The
	// only way to continue the processing is to call continueRequestStream or continueResponseStream
	// manually.
	TrailersStatusStop    TrailersStatus = 1
	TrailersStatusDefault TrailersStatus = TrailersStatusContinue
)

// LocalReplyStatus is returned from HttpFilter.OnLocalReply to control whether Envoy should
// send the local reply to the client or reset the stream instead.
type LocalReplyStatus int32

const (
	// LocalReplyStatusContinue indicates that the local reply should continue to be sent after all
	// filters are informed.
	LocalReplyStatusContinue LocalReplyStatus = 0
	// LocalReplyStatusContinueAndResetStream indicates that the local reply notification should
	// continue to all filters, but the stream should be reset instead of sending the local reply.
	LocalReplyStatusContinueAndResetStream LocalReplyStatus = 1
	LocalReplyStatusDefault                LocalReplyStatus = LocalReplyStatusContinue
)

// HttpFilter is the interface to implement your own plugin logic. This is a simplified version and could
// not implement flexible stream control. But it should be enough for most of the use cases.
//
// When a request, response or asynchronous hook panics, the SDK logs the panic and ends the stream.
// A request hook sends a 500, or resets the stream if the response headers have already gone out,
// unless the filter sent its own local reply. A response or asynchronous hook resets the stream.
// The SDK never calls the filter again apart from OnDestroy, so a resource that OnStreamComplete or
// a callout callback releases must be released in OnDestroy. From then on, the methods of
// HttpFilterHandle that continue the stream or send a response do nothing, and RecreateStream
// returns false. A panic in a watermark hook, OnLocalReply or OnStreamComplete is only logged.
type HttpFilter interface {
	// OnRequestHeaders will be called when the request headers are received.
	// Returns the status to control the plugin chain processing.
	OnRequestHeaders(headers HeaderMap, endOfStream bool) HeadersStatus

	// OnRequestBody will be called when the request body are received. This may be called multiple times.
	// Returns the status to control the plugin chain processing.
	OnRequestBody(body BodyBuffer, endOfStream bool) BodyStatus

	// OnRequestTrailers will be called when the request trailers are received.
	// Returns the status to control the plugin chain processing.
	OnRequestTrailers(trailers HeaderMap) TrailersStatus

	// OnResponseHeaders will be called when the response headers are received.
	// Returns the status to control the plugin chain processing.
	OnResponseHeaders(headers HeaderMap, endOfStream bool) HeadersStatus

	// OnResponseBody will be called when the response body is received. This may be called multiple
	// times.
	// Returns the status to control the plugin chain processing.
	OnResponseBody(body BodyBuffer, endOfStream bool) BodyStatus

	// OnResponseTrailers will be called when the response trailers are received.
	// Returns the status to control the plugin chain processing.
	OnResponseTrailers(trailers HeaderMap) TrailersStatus

	// OnStreamComplete is called when the stream processing is complete and before access logs
	// are flushed.
	// This is a good place to do any final processing or cleanup before the request is fully
	// completed. It is not called after a request, response or asynchronous hook of the filter
	// panicked.
	OnStreamComplete()

	// OnDestroy is called when the HTTP filter instance is being destroyed. This is called
	// after OnStreamComplete and access logs are flushed. This is a good place to release
	// any per-stream resources.
	OnDestroy()

	// OnLocalReply is called when a local reply is being sent. The filter can either let the
	// reply proceed (LocalReplyStatusContinue) or ask Envoy to reset the stream instead
	// (LocalReplyStatusContinueAndResetStream). This is invoked before the reply leaves
	// Envoy and before any stream reset.
	//
	// details is a short description of why the local reply is being sent (e.g.
	// "buffer overflow", "rate limit exceeded"). The buffer aliases Envoy memory; copy
	// before retaining past this call. resetImminent is true if Envoy is going to reset
	// the stream after this call.
	OnLocalReply(responseCode uint32, details UnsafeEnvoyBuffer, resetImminent bool) LocalReplyStatus
}

type EmptyHttpFilter struct {
}

func (p *EmptyHttpFilter) OnRequestHeaders(headers HeaderMap, endOfStream bool) HeadersStatus {
	return HeadersStatusDefault
}

func (p *EmptyHttpFilter) OnRequestBody(body BodyBuffer, endOfStream bool) BodyStatus {
	return BodyStatusDefault
}

func (p *EmptyHttpFilter) OnRequestTrailers(trailers HeaderMap) TrailersStatus {
	return TrailersStatusDefault
}

func (p *EmptyHttpFilter) OnResponseHeaders(headers HeaderMap, endOfStream bool) HeadersStatus {
	return HeadersStatusDefault
}

func (p *EmptyHttpFilter) OnResponseBody(body BodyBuffer, endOfStream bool) BodyStatus {
	return BodyStatusDefault
}

func (p *EmptyHttpFilter) OnResponseTrailers(trailers HeaderMap) TrailersStatus {
	return TrailersStatusDefault
}

func (p *EmptyHttpFilter) OnStreamComplete() {
}

func (p *EmptyHttpFilter) OnDestroy() {
}

func (p *EmptyHttpFilter) OnLocalReply(responseCode uint32, details UnsafeEnvoyBuffer, resetImminent bool) LocalReplyStatus {
	return LocalReplyStatusDefault
}

// HttpFilterFactory is the factory interface for creating stream plugins.
// This is used to create instances of the stream plugin at runtime when a new request is received.
// The implementation of this interface should be thread-safe and hold the parsed configuration.
type HttpFilterFactory interface {
	// Create creates a HttpFilter instance.
	//
	// Returning nil causes filter creation to fail, and Envoy answers the request with a 500. A
	// factory that wants a stream to pass through returns &EmptyHttpFilter{} instead. A typed nil
	// pointer is not nil as an HttpFilter, so return the untyped nil.
	Create(handle HttpFilterHandle) HttpFilter

	// OnDestroy is called when the factory is being destroyed. This is a good place to clean up any
	// resources. This usually happens when the configuration is updated and all existing streams
	// using this factory are closed. It is called on the main thread.
	OnDestroy()
}

type EmptyHttpFilterFactory struct {
}

func (f *EmptyHttpFilterFactory) Create(handle HttpFilterHandle) HttpFilter {
	return &EmptyHttpFilter{}
}

func (f *EmptyHttpFilterFactory) OnDestroy() {
}

// HttpFilterConfigFactory is the factory interface for creating stream plugin configurations.
// This is used to create
// PluginConfig based on the unparsed configuration. The HttpFilterConfigFactory should parse the unparsedConfig
// and create a PluginFactory instance.
// The implementation of this interface should be thread-safe and be stateless in most cases.
type HttpFilterConfigFactory interface {
	// Create creates a HttpFilterFactory based on the unparsed configuration.
	Create(handle HttpFilterConfigHandle, unparsedConfig []byte) (HttpFilterFactory, error)

	// CreatePerRoute creates a per-route configuration based on the unparsed configuration.
	CreatePerRoute(unparsedConfig []byte) (any, error)
}

type EmptyHttpFilterConfigFactory struct {
}

func (f *EmptyHttpFilterConfigFactory) Create(handle HttpFilterConfigHandle,
	unparsedConfig []byte) (HttpFilterFactory, error) {
	return &EmptyHttpFilterFactory{}, nil
}

func (f *EmptyHttpFilterConfigFactory) CreatePerRoute(unparsedConfig []byte) (any, error) {
	return nil, nil
}
