// An HTTP filter module built with the Go SDK that counts the calls Envoy makes into its per-stream
// event hooks. The filter config is a comma separated list of sets of hooks, each a decimal number
// or the name of one SkippableHttpFilterHook value, and the configuration passes each set to
// HttpFilterConfigHandle.DisableHooks in turn while it is created.
//
// Each filter also stores a value with SetData on its request headers, after it checks whether the
// value an earlier filter stored is still there, which it is only when the SDK did not release it,
// and stores it again in its stream complete hook, after the SDK released the first.
package main

/*
#include <stdbool.h>
#include <stdint.h>
*/
import "C"

import (
	"fmt"
	"strconv"
	"strings"

	sdk "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go"
	_ "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/abi"
	"github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/shared"
)

func init() {
	sdk.RegisterHttpFilterConfigFactories(map[string]shared.HttpFilterConfigFactory{
		"disabled_hooks": &configFactory{},
	})
}

func main() {}

// Calls into the six hooks a configuration can disable.
var skippableHookCalls uint64

// What HttpFilterConfigHandle.DisableHooks returned to the last call of the last configuration
// this module created.
var lastDisableHooksResult bool

// Filters that found the value an earlier filter stored with SetData still there.
var unreleasedDataSeen uint64

//export http_disabled_hooks_skippable_calls
func http_disabled_hooks_skippable_calls() C.uint64_t { return C.uint64_t(skippableHookCalls) }

//export http_disabled_hooks_last_disable_result
func http_disabled_hooks_last_disable_result() C.bool { return C.bool(lastDisableHooksResult) }

//export http_disabled_hooks_unreleased_data_seen
func http_disabled_hooks_unreleased_data_seen() C.uint64_t { return C.uint64_t(unreleasedDataSeen) }

var hookNames = map[string]shared.SkippableHttpFilterHook{
	"RequestBody":      shared.SkippableHttpFilterHookRequestBody,
	"RequestTrailers":  shared.SkippableHttpFilterHookRequestTrailers,
	"ResponseHeaders":  shared.SkippableHttpFilterHookResponseHeaders,
	"ResponseBody":     shared.SkippableHttpFilterHookResponseBody,
	"ResponseTrailers": shared.SkippableHttpFilterHookResponseTrailers,
	"StreamComplete":   shared.SkippableHttpFilterHookStreamComplete,
}

type configFactory struct {
	shared.EmptyHttpFilterConfigFactory
}

func (*configFactory) Create(handle shared.HttpFilterConfigHandle, config []byte) (shared.HttpFilterFactory, error) {
	for _, field := range strings.Split(string(config), ",") {
		hooks, ok := hookNames[field]
		if !ok {
			value, err := strconv.ParseUint(field, 10, 64)
			if err != nil {
				return nil, fmt.Errorf("bad set of hooks %q", field)
			}
			hooks = shared.SkippableHttpFilterHook(value)
		}
		lastDisableHooksResult = handle.DisableHooks(hooks)
	}
	return &filterFactory{}, nil
}

type filterFactory struct {
	shared.EmptyHttpFilterFactory
}

func (*filterFactory) Create(handle shared.HttpFilterHandle) shared.HttpFilter {
	return &filter{handle: handle}
}

type filter struct {
	shared.EmptyHttpFilter
	handle shared.HttpFilterHandle
}

func (f *filter) OnRequestHeaders(shared.HeaderMap, bool) shared.HeadersStatus {
	if f.handle.GetData("stored") != nil {
		unreleasedDataSeen++
	}
	f.handle.SetData("stored", true)
	return shared.HeadersStatusContinue
}

func (*filter) OnRequestBody(shared.BodyBuffer, bool) shared.BodyStatus {
	skippableHookCalls++
	return shared.BodyStatusContinue
}

func (*filter) OnRequestTrailers(shared.HeaderMap) shared.TrailersStatus {
	skippableHookCalls++
	return shared.TrailersStatusContinue
}

func (*filter) OnResponseHeaders(shared.HeaderMap, bool) shared.HeadersStatus {
	skippableHookCalls++
	return shared.HeadersStatusContinue
}

func (*filter) OnResponseBody(shared.BodyBuffer, bool) shared.BodyStatus {
	skippableHookCalls++
	return shared.BodyStatusContinue
}

func (*filter) OnResponseTrailers(shared.HeaderMap) shared.TrailersStatus {
	skippableHookCalls++
	return shared.TrailersStatusContinue
}

func (f *filter) OnStreamComplete() {
	skippableHookCalls++
	f.handle.SetData("stored", true)
}
