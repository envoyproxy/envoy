// Package memory reports the memory of the Go runtime of a dynamic module to Envoy, which sets the
// dynamic_modules.memory.reserved_bytes gauge of the module at each stats flush. A module opts in
// by importing the package for its side effect.
//
//	import _ "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/memory"
//
// The package exports the envoy_dynamic_module_on_program_get_memory_usage event hook, so only a
// module that imports it reports its memory, and Envoy reports nothing for a module that does not.
// The Go SDK enforces no memory limit, so the hook reports its best count of the heap bytes that
// the module holds as its reserved bytes, and zero refused allocations. That count is the memory
// that the Go runtime holds, /memory/classes/total:bytes minus /memory/classes/heap/released:bytes
// in runtime/metrics, which is the quantity that the memory limit of the Go runtime governs. It
// includes the objects on the Go heap, the goroutine stacks, the metadata of the runtime and the
// free heap that the runtime keeps until its scavenger returns it to the operating system. So the
// reported bytes drop only once the scavenger returns the memory that a garbage collection freed,
// which it does gradually. Memory that the module allocates through cgo is not counted. The hook
// returns false when the runtime does not report one of these metrics.
//
// Envoy calls the hook only after envoy_dynamic_module_on_program_init succeeded, from any thread.
// Envoy calls it while it holds a process-wide lock that loading and unloading any module waits
// on, so the hook must return promptly and must not call back into Envoy. The hook reads
// runtime/metrics into samples allocated once. runtime/metrics takes a lock of the runtime that
// every other reader of runtime/metrics in the module shares, so the hook can briefly wait for
// them or for a stop-the-world pause of the runtime.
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
	"unsafe"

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
	// Envoy serializes its calls, so this only keeps a call of the hook from waiting on another.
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

// memoryUsage has the layout of envoy_dynamic_module_type_memory_usage.
type memoryUsage struct {
	reservedBytes      uint64
	refusedAllocations uint64
}

type envoyMemoryUsage = C.envoy_dynamic_module_type_memory_usage

// The export reads the usage that Envoy passes as a memoryUsage.
var (
	_ [unsafe.Sizeof(memoryUsage{}) - unsafe.Sizeof(envoyMemoryUsage{})]struct{}
	_ [unsafe.Sizeof(envoyMemoryUsage{}) - unsafe.Sizeof(memoryUsage{})]struct{}
	_ [unsafe.Offsetof(memoryUsage{}.refusedAllocations) -
		unsafe.Offsetof(envoyMemoryUsage{}.refused_allocations)]struct{}
	_ [unsafe.Offsetof(envoyMemoryUsage{}.refused_allocations) -
		unsafe.Offsetof(memoryUsage{}.refusedAllocations)]struct{}
)

// reportMemoryUsage writes the memory of the Go runtime to usage, and returns whether it did.
func reportMemoryUsage(usage *memoryUsage) (reported bool) {
	defer recovery.Export("envoy_dynamic_module_on_program_get_memory_usage", false, &reported)
	held, ok := readHeldBytes()
	if !ok {
		return false
	}
	usage.reservedBytes = held
	usage.refusedAllocations = 0
	return true
}

//export envoy_dynamic_module_on_program_get_memory_usage
func envoy_dynamic_module_on_program_get_memory_usage(usage *envoyMemoryUsage) C.bool {
	return C.bool(reportMemoryUsage((*memoryUsage)(unsafe.Pointer(usage))))
}
