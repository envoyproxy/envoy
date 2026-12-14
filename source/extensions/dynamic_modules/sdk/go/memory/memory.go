// Package memory reports the memory of the Go runtime of a dynamic module to Envoy, which sets the
// dynamic_modules.memory.allocated_bytes gauge of the module at each stats flush. A module opts in
// by importing the package for its side effect.
//
//	import _ "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/memory"
//
// The package exports the envoy_dynamic_module_on_program_get_memory_usage event hook, so only a
// module that imports it reports its memory, and Envoy reports nothing for a module that does not.
// The hook reports the objects on the Go heap, including the ones that the garbage collector has not
// freed yet, and the goroutine stacks, as runtime/metrics reads them. So the reported bytes drop
// only after the next garbage collection, which can take up to two minutes in a module that stops
// allocating. Memory that the module allocates through cgo is not counted. The Go SDK enforces no
// memory limit, so the hook always reports zero refused allocations.
//
// Envoy may call the hook from any thread, concurrently, and it must not block, allocate or call
// back into Envoy. The hook reads runtime/metrics into samples allocated once, and a call that
// finds another call reading returns the bytes of the last completed read instead of waiting.
package memory

/*
#include <stdbool.h>
#include <stdint.h>
#include "../../../abi/abi.h"
*/
import "C"

import (
	"runtime/metrics"
	"sync/atomic"

	"github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/internal/recovery"
)

var (
	// samples is only used by the call that set reading.
	samples = []metrics.Sample{
		{Name: "/memory/classes/heap/objects:bytes"},
		{Name: "/memory/classes/heap/stacks:bytes"},
	}
	reading                atomic.Bool
	lastReadAllocatedBytes atomic.Uint64
)

func init() {
	// The first read builds the table of metrics of the runtime, which allocates.
	readAllocatedBytes()
}

// readAllocatedBytes returns the bytes of the objects on the Go heap and the goroutine stacks.
func readAllocatedBytes() uint64 {
	if !reading.CompareAndSwap(false, true) {
		return lastReadAllocatedBytes.Load()
	}
	defer reading.Store(false)
	metrics.Read(samples)
	var allocatedBytes uint64
	for _, sample := range samples {
		if sample.Value.Kind() == metrics.KindUint64 {
			allocatedBytes += sample.Value.Uint64()
		}
	}
	lastReadAllocatedBytes.Store(allocatedBytes)
	return allocatedBytes
}

//export envoy_dynamic_module_on_program_get_memory_usage
func envoy_dynamic_module_on_program_get_memory_usage(
	usage *C.envoy_dynamic_module_type_memory_usage,
) (reported C.bool) {
	defer recovery.Export("envoy_dynamic_module_on_program_get_memory_usage", C.bool(false), &reported)
	usage.allocated_bytes = C.uint64_t(readAllocatedBytes())
	usage.refused_allocations = 0
	return true
}
