package abi

/*
#include <stdint.h>
#include "../../../abi/abi.h"

// How many watermark hooks of the module's HTTP filters are on the stack of this thread. A hook of
// one filter can run inside a watermark hook of another, as when that one continues the stream, so
// the count covers every filter of the module rather than each filter's own. It lives in C since Go
// has no thread-local variables, and a hook and the C calls it makes run on the same thread.
static __thread uint32_t http_watermark_hook_depth = 0;

static void enterHttpWatermarkHook(void) { ++http_watermark_hook_depth; }
static void leaveHttpWatermarkHook(void) { --http_watermark_hook_depth; }
static uint32_t httpWatermarkHookDepth(void) { return http_watermark_hook_depth; }
*/
import "C"

import (
	"math"

	"github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/internal/recovery"
	"github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/shared"
)

// httpHookFailure is what the SDK does to the stream the first time a request, response or
// asynchronous hook of an HTTP filter panics, on top of returning the hook's fail-closed status, as
// the Rust and C++ SDKs do. A panic in a notification hook, which is a watermark, local reply or
// stream complete hook, is only logged and leaves the filter running.
type httpHookFailure int

const (
	// httpHookFailureLocalReply sends a 500 local reply, unless the filter sent its own local
	// reply. Envoy resets the stream instead if the response headers have already gone out. For the
	// request path.
	httpHookFailureLocalReply httpHookFailure = iota
	// httpHookFailureResetStream resets the stream. For the response path and the asynchronous
	// hooks, where a response may already be on its way downstream.
	httpHookFailureResetStream
)

// httpFailureEventID is the scheduled event that ends the stream of a filter that failed inside a
// watermark hook. The filter's own scheduler counts its task IDs up from zero and never reaches it.
const httpFailureEventID = math.MaxUint64

// guardHttpFilterHook is the panic barrier of a request or response hook of an HTTP filter,
// deferred before the hook calls the filter. A hook that panics ends the stream as failure says. A
// hook that returns after a nested hook of the same filter failed it returns failClosed too, since
// the stream is ending.
func guardHttpFilterHook[T any](functionName string, h *dymHttpFilterHandle,
	failure httpHookFailure, failClosed T, ret *T) {
	if r := recover(); r != nil {
		recovery.Logger(functionName, r)
		h.fail(failure)
	}
	if h.failed {
		*ret = failClosed
	}
}

// guardHttpFilterVoidHook is the counterpart of guardHttpFilterHook for the asynchronous hooks.
func guardHttpFilterVoidHook(functionName string, h *dymHttpFilterHandle) {
	if r := recover(); r != nil {
		recovery.Logger(functionName, r)
		h.fail(httpHookFailureResetStream)
	}
}

func enterHttpWatermarkHook() { C.enterHttpWatermarkHook() }

func leaveHttpWatermarkHook() { C.leaveHttpWatermarkHook() }

func insideHttpWatermarkHook() bool { return C.httpWatermarkHookDepth() != 0 }

// fail marks the filter failed after a hook panicked and ends the stream once. A nested hook of the
// same filter can panic first and end the stream, so a later failure does nothing. A watermark hook
// of a filter of the module can run while Envoy's codec is writing to the connection, and ending
// the stream there would re-enter that write, so the stream ends from a scheduled event instead.
func (h *dymHttpFilterHandle) fail(failure httpHookFailure) {
	if h.failed {
		return
	}
	h.failed = true
	if !insideHttpWatermarkHook() {
		h.endFailedStream(failure)
		return
	}
	h.deferredFailure = failure
	scheduler := C.envoy_dynamic_module_callback_http_filter_scheduler_new(h.hostPluginPtr)
	C.envoy_dynamic_module_callback_http_filter_scheduler_commit(scheduler, httpFailureEventID)
	C.envoy_dynamic_module_callback_http_filter_scheduler_delete(scheduler)
}

// endFailedStream resets the stream, or sends the 500 of a request hook. The filter is already
// failed, so the local reply hook that the 500 runs skips it. No 500 follows the filter's own local
// reply, since Envoy resets the stream for a local reply made after the response headers went out,
// which would cut the first one off.
func (h *dymHttpFilterHandle) endFailedStream(failure httpHookFailure) {
	if failure == httpHookFailureResetStream {
		h.ResetStream(shared.HttpFilterStreamResetReasonLocalReset, "filter panic")
	} else if !h.localResponseSent {
		h.sendLocalResponse(500, nil, []byte("Internal Server Error: filter panic"),
			"dynamic_module_filter_panic")
	}
}

// failedLocalReplyStatus returns the status of a local reply hook during which a nested hook failed
// the filter. The nested hook could not end the stream, since the dynamic modules filter drops a
// reset or a reply made from inside a local reply hook. The failed filter's response hooks would
// then hold a reply that another filter sent, so the stream is reset instead. The filter's own
// reply, sent before the local reply hook, skips those hooks and goes out, unless the module asked
// for the reset. Inside a watermark hook the failure already waits for a scheduled event.
func failedLocalReplyStatus(moduleStatus shared.LocalReplyStatus,
	ownReply bool) shared.LocalReplyStatus {
	if insideHttpWatermarkHook() {
		return shared.LocalReplyStatusContinue
	}
	if ownReply {
		return moduleStatus
	}
	return shared.LocalReplyStatusContinueAndResetStream
}
