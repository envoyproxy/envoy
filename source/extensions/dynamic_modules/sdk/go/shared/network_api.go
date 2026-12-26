//go:generate mockgen -source=network_api.go -destination=mocks/mock_network_api.go -package=mocks
package shared

// NetworkFilter is the interface to implement your own network filter logic.
type NetworkFilter interface {
	// OnNewConnection is called once a TCP connection has been accepted and the filter instance has
	// been created for it.
	//
	// Returning NetworkFilterStatusContinue lets iteration proceed to later filters immediately.
	// Returning NetworkFilterStatusStop keeps the later filters waiting. They start when the filter
	// calls NetworkFilterHandle.ContinueReading or NetworkFilterHandle.InjectReadData, or returns
	// NetworkFilterStatusContinue from OnRead, as EmptyNetworkFilter does. They also start when an
	// earlier filter continues with an empty buffer, for example after it consumed all the data,
	// since OnRead is not called for an empty buffer before the end of the stream.
	//
	// A filter that waits for a decision returns NetworkFilterStatusStop from OnRead until it has
	// the decision. When the decision arrives outside OnRead, the filter then calls
	// ContinueReading, since Envoy does not call OnRead when the decision arrives. Such a filter is
	// placed first in the chain. A later filter such as the TCP proxy can keep reads disabled at
	// least until it starts, so OnRead may not be called while the later filters wait, and a
	// decision that needs data from the connection may never come.
	OnNewConnection() NetworkFilterStatus

	// OnRead is called when data has been read from the downstream side and is about to continue
	// through the read filter chain toward the upstream.
	//
	// data exposes the current read buffer owned by Envoy. endOfStream is true when the downstream
	// side has half-closed and this callback is processing the final read data. Returning
	// NetworkFilterStatusContinue invokes the later filters, also when OnNewConnection returned
	// NetworkFilterStatusStop. NetworkFilterStatusStop does not invoke them for this read. Data
	// from the connection that the filter leaves in the buffer stays there, and the next call sees
	// it again, but there is no next call until more data or the end of the stream arrives, reads
	// are enabled again, or an earlier filter continues or injects data. Outside OnRead,
	// NetworkFilterHandle.ContinueReading passes the data on without waiting. Envoy does not keep
	// data that an earlier filter injected, so the filter copies what it needs of it before it
	// returns NetworkFilterStatusStop.
	OnRead(data NetworkBuffer, endOfStream bool) NetworkFilterStatus

	// OnWrite is called when data is about to be written in the upstream -> downstream direction.
	//
	// data exposes the current write buffer owned by Envoy. endOfStream is true when this callback
	// is processing the final write-side data. Returning NetworkFilterStatusStop does not invoke
	// the later write filters for this write, and ContinueReading does not resume it.
	OnWrite(data NetworkBuffer, endOfStream bool) NetworkFilterStatus

	// OnEvent is called for connection lifecycle events such as connect, remote close, and local
	// close.
	OnEvent(event NetworkConnectionEvent)

	// OnDestroy is called when the filter instance is being destroyed and should release any
	// resources tied to the connection.
	OnDestroy()

	// OnAboveWriteBufferHighWatermark is called when the connection write buffer crosses above its
	// configured high watermark.
	OnAboveWriteBufferHighWatermark()

	// OnBelowWriteBufferLowWatermark is called when the connection write buffer drops from above
	// the high watermark to below the low watermark again.
	OnBelowWriteBufferLowWatermark()

	// OnWriteBufferDrained is called after a write to the transport socket leaves the connection's
	// own write buffer empty, once NetworkFilterHandle.EnableWriteBufferDrainedEvents has been
	// called. Bytes a write filter is still holding are not in that buffer.
	//
	// Envoy delivers it on the worker thread from its event loop, after the write and any callback
	// it ran inside have returned, so it never runs inside another callback of this filter. Writes
	// that empty the buffer before it runs raise it once. It is called only if, when it runs, the
	// buffer is still empty and the connection is still open, and not once both directions have
	// ended, as far as this filter has seen.
	OnWriteBufferDrained()
}

type EmptyNetworkFilter struct {
}

func (p *EmptyNetworkFilter) OnNewConnection() NetworkFilterStatus {
	return NetworkFilterStatusDefault
}

func (p *EmptyNetworkFilter) OnRead(data NetworkBuffer, endOfStream bool) NetworkFilterStatus {
	return NetworkFilterStatusDefault
}

func (p *EmptyNetworkFilter) OnWrite(data NetworkBuffer, endOfStream bool) NetworkFilterStatus {
	return NetworkFilterStatusDefault
}

func (p *EmptyNetworkFilter) OnEvent(event NetworkConnectionEvent) {
}

func (p *EmptyNetworkFilter) OnDestroy() {
}

func (p *EmptyNetworkFilter) OnAboveWriteBufferHighWatermark() {
}

func (p *EmptyNetworkFilter) OnBelowWriteBufferLowWatermark() {
}

func (p *EmptyNetworkFilter) OnWriteBufferDrained() {
}

// NetworkFilterFactory is the factory interface for creating network filters.
// The implementation of this interface should be thread-safe and hold the parsed configuration.
type NetworkFilterFactory interface {
	// Create constructs the per-connection NetworkFilter instance for a newly accepted TCP
	// connection.
	//
	// Returning nil causes filter creation to fail and the connection to be closed.
	Create(handle NetworkFilterHandle) NetworkFilter

	// OnDestroy is called when Envoy is destroying this factory, usually after configuration has
	// been replaced and all connections using it have drained.
	OnDestroy()
}

type EmptyNetworkFilterFactory struct {
}

func (f *EmptyNetworkFilterFactory) Create(handle NetworkFilterHandle) NetworkFilter {
	return &EmptyNetworkFilter{}
}

func (f *EmptyNetworkFilterFactory) OnDestroy() {
}

// NetworkFilterConfigFactory is the factory interface for creating network filter configurations.
// The implementation of this interface should be thread-safe and usually stateless.
type NetworkFilterConfigFactory interface {
	// Create parses the supplied configuration bytes and returns a thread-safe
	// NetworkFilterFactory for subsequent connections.
	//
	// Returning an error rejects the filter configuration.
	Create(handle NetworkFilterConfigHandle, unparsedConfig []byte) (NetworkFilterFactory, error)
}

type EmptyNetworkFilterConfigFactory struct {
}

func (f *EmptyNetworkFilterConfigFactory) Create(handle NetworkFilterConfigHandle,
	unparsedConfig []byte) (NetworkFilterFactory, error) {
	return &EmptyNetworkFilterFactory{}, nil
}
