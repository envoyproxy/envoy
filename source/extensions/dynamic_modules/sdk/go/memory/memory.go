// Package memory reports the memory of the Go runtime of a dynamic module to Envoy, which sets the
// dynamic_modules.memory.reserved_bytes gauge of the module on a timer of its own every
// stats_flush_interval. A module opts in by importing the package for its side effect.
//
//	import _ "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/memory"
//
// The package exports the envoy_dynamic_module_on_program_get_memory_usage event hook, so only a
// module that imports it reports its memory, and Envoy reports nothing for a module that does not.
// The hook reports the memory that the Go runtime holds as the reserved bytes of the module, which
// is /memory/classes/total:bytes minus /memory/classes/heap/released:bytes in runtime/metrics. That
// is the quantity that the Go runtime tries to keep below its soft memory limit, GOMEMLIMIT. The
// soft limit never refuses an allocation, so the hook reports zero refused allocations. The count
// includes the objects on the Go heap, the goroutine stacks, the metadata of the runtime and the
// free heap that the runtime has not returned to the operating system. The scavenger of the runtime
// can take minutes to return free heap after the module frees memory and can keep some of it
// indefinitely, so the reported bytes can stay above the live memory of the module long after a
// garbage collection. The scavenger returns more free heap as the runtime nears its soft memory
// limit. Memory that the module allocates through cgo is not counted. The hook returns false when
// the runtime does not report one of these metrics. On Linux the Go linker marks the module as
// never unloaded, whatever its do_not_close setting, so its runtime stays resident after the gauge
// returns to 0 when no loaded object holds the module.
//
// Envoy calls the hook only after envoy_dynamic_module_on_program_init succeeded, from any thread,
// while it holds a process-wide lock that loading and unloading any module waits on, so the hook
// returns promptly and calls back into Envoy only to log a panic that it recovers. That lock keeps
// two calls from overlapping, but the ABI documents only the lock and not that two calls never
// overlap, so a call that finds another call reading returns the bytes of the last completed read
// instead of waiting. The hook reads runtime/metrics into samples allocated once, so that it does
// not allocate, and it can still wait briefly on the lock of the runtime that every reader of
// runtime/metrics in the module shares.
package memory

/*
#include <stdbool.h>
#include <stdint.h>
#include "../../../abi/abi.h"
*/
import "C"

import (
	"math"
	"runtime/metrics"
	"sync/atomic"

	"github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/internal/recovery"
)

// unreported is the last read when the runtime did not report one of the metrics. The runtime
// never holds this many bytes.
const unreported = math.MaxUint64

var (
	// samples is only used by the call that set reading.
	samples = []metrics.Sample{
		{Name: "/memory/classes/total:bytes"},
		{Name: "/memory/classes/heap/released:bytes"},
	}
	reading           atomic.Bool
	lastReadHeldBytes atomic.Uint64
)

func init() {
	// The first read builds the table of metrics of the runtime, which allocates.
	readHeldBytes()
}

// heldBytes returns the bytes that the Go runtime holds from samples of
// /memory/classes/total:bytes and /memory/classes/heap/released:bytes, or false when the runtime
// did not report one of them.
func heldBytes(samples []metrics.Sample) (uint64, bool) {
	total, released := samples[0].Value, samples[1].Value
	if total.Kind() != metrics.KindUint64 || released.Kind() != metrics.KindUint64 {
		return 0, false
	}
	return total.Uint64() - released.Uint64(), true
}

// readHeldBytes returns the bytes that the Go runtime holds, or false when the runtime did not
// report them.
func readHeldBytes() (uint64, bool) {
	// The ABI documents only the lock that Envoy holds and not that two calls never overlap, so a
	// call that finds another reading returns the last completed read instead of waiting.
	if !reading.CompareAndSwap(false, true) {
		held := lastReadHeldBytes.Load()
		return held, held != unreported
	}
	defer reading.Store(false)
	metrics.Read(samples)
	held, ok := heldBytes(samples)
	if ok {
		lastReadHeldBytes.Store(held)
	} else {
		lastReadHeldBytes.Store(unreported)
	}
	return held, ok
}

// envoyMemoryUsage lets the tests of the package, which cannot use cgo, call the export.
type envoyMemoryUsage = C.envoy_dynamic_module_type_memory_usage

//export envoy_dynamic_module_on_program_get_memory_usage
func envoy_dynamic_module_on_program_get_memory_usage(usage *envoyMemoryUsage) (reported C.bool) {
	defer recovery.Export("envoy_dynamic_module_on_program_get_memory_usage", C.bool(false), &reported)
	held, ok := readHeldBytes()
	if !ok {
		return false
	}
	usage.reserved_bytes = C.uint64_t(held)
	usage.refused_allocations = 0
	return true
}
