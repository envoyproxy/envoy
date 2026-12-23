package main

import (
	"runtime/debug"
	"strconv"
	"sync"

	sdk "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go"
	_ "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/abi"
	_ "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/memory"
	"github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/shared"
)

func init() {
	sdk.RegisterHttpFilterConfigFactories(map[string]shared.HttpFilterConfigFactory{
		"memory": &memoryFilterConfigFactory{},
	})
}

func main() {}

// The memory that the module retains until a request releases it.
var (
	retainedMutex sync.Mutex
	retained      [][]byte
)

type memoryFilterConfigFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (f *memoryFilterConfigFactory) Create(handle shared.HttpFilterConfigHandle,
	config []byte) (shared.HttpFilterFactory, error) {
	return &memoryFilterFactory{}, nil
}

type memoryFilterFactory struct {
	shared.EmptyHttpFilterFactory
}

func (f *memoryFilterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &memoryFilter{handle: handle}
}

// memoryFilter retains the number of bytes in the x-retain-bytes request header, releases all the
// retained memory when the x-release request header is present, and replies without an upstream.
type memoryFilter struct {
	shared.EmptyHttpFilter
	handle shared.HttpFilterHandle
}

func (p *memoryFilter) OnRequestHeaders(headers shared.HeaderMap,
	endOfStream bool) shared.HeadersStatus {
	if bytes, err := strconv.Atoi(headers.GetOne("x-retain-bytes").ToUnsafeString()); err == nil {
		retainedMutex.Lock()
		retained = append(retained, make([]byte, bytes))
		retainedMutex.Unlock()
	}
	if headers.GetOne("x-release").ToUnsafeString() != "" {
		retainedMutex.Lock()
		retained = nil
		retainedMutex.Unlock()
		// The released memory leaves the reported bytes only once the runtime returns it to the
		// operating system.
		debug.FreeOSMemory()
	}
	p.handle.SendLocalResponse(200, nil, nil, "")
	return shared.HeadersStatusStop
}
