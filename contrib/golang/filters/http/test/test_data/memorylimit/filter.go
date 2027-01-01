// Package memorylimit replies to every request with the memory limit of the Go runtime, so that
// tests can check library_memory_limit_bytes.
package memorylimit

import (
	"runtime/debug"
	"strconv"

	"github.com/envoyproxy/envoy/contrib/golang/common/go/api"
	"github.com/envoyproxy/envoy/contrib/golang/filters/http/source/go/pkg/http"
)

const Name = "memorylimit"

func init() {
	http.RegisterHttpFilterFactoryAndConfigParser(Name, filterFactory, http.NullParser)
}

func filterFactory(c interface{}, callbacks api.FilterCallbackHandler) api.StreamFilter {
	return &filter{callbacks: callbacks}
}

type filter struct {
	api.PassThroughStreamFilter

	callbacks api.FilterCallbackHandler
}

func (f *filter) DecodeHeaders(header api.RequestHeaderMap, endStream bool) api.StatusType {
	// A negative input reads the limit without changing it.
	limit := strconv.FormatInt(debug.SetMemoryLimit(-1), 10)
	f.callbacks.DecoderFilterCallbacks().SendLocalReply(200, "",
		map[string][]string{"x-go-memory-limit": {limit}}, 0, "")
	return api.LocalReply
}
