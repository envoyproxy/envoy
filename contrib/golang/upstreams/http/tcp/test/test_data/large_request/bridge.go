package large_request

import (
	"strings"

	"github.com/envoyproxy/envoy/contrib/golang/common/go/api"
)

// The request a header-only request turns into, larger than a socket takes in one write.
const requestBytes = 8 * 1024 * 1024

type httpTcpBridge struct {
	api.PassThroughHttpTcpBridge

	callbacks api.HttpTcpBridgeCallbackHandler
	config    *config
}

func (f *httpTcpBridge) EncodeHeaders(headerMap api.RequestHeaderMap, dataForSet api.BufferInstance, endOfStream bool) api.HttpTcpBridgeStatus {
	dataForSet.SetString(strings.Repeat("x", requestBytes))

	return api.HttpTcpBridgeContinue
}

func (f *httpTcpBridge) EncodeData(buffer api.BufferInstance, endOfStream bool) api.HttpTcpBridgeStatus {

	return api.HttpTcpBridgeContinue
}

// The first reply of the upstream ends the response, while the upstream connection stays open.
func (f *httpTcpBridge) OnUpstreamData(responseHeaderForSet api.ResponseHeaderMap, buffer api.BufferInstance, endOfStream bool) api.HttpTcpBridgeStatus {

	return api.HttpTcpBridgeEndStream
}

func (*httpTcpBridge) OnDestroy() {
	api.LogInfof("[OnDestroy] , httpTcpBridge destroy")
}
