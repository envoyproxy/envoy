package memory

import (
	"runtime"
	"runtime/debug"
	"runtime/metrics"
	"sync"
	"testing"
)

const retainedBytes = 64 << 20

var retained []byte

func mustReadHeldBytes(t *testing.T) uint64 {
	t.Helper()
	held, ok := readHeldBytes()
	if !ok {
		t.Fatal("the runtime did not report the held bytes")
	}
	return held
}

func TestHeldBytesCoverFreeHeapAndObjects(t *testing.T) {
	retained = make([]byte, retainedBytes)
	retained = nil
	runtime.GC()
	snapshot := []metrics.Sample{
		{Name: samples[0].Name},
		{Name: samples[1].Name},
		{Name: "/memory/classes/heap/free:bytes"},
		{Name: "/memory/classes/heap/objects:bytes"},
	}
	metrics.Read(snapshot)
	held, ok := heldBytes(snapshot)
	if !ok {
		t.Fatal("the runtime did not report the held bytes")
	}
	free, objects := snapshot[2].Value.Uint64(), snapshot[3].Value.Uint64()
	if held < free || held-free < objects {
		t.Fatalf("held %d bytes, less than %d free and %d in objects", held, free, objects)
	}
}

func TestReadHeldBytesDropsWhenMemoryReturnsToTheOperatingSystem(t *testing.T) {
	retained = make([]byte, retainedBytes)
	live := mustReadHeldBytes(t)
	if live < retainedBytes {
		t.Fatalf("read %d bytes while retaining %d", live, retainedBytes)
	}
	retained = nil
	debug.FreeOSMemory()
	if returned := mustReadHeldBytes(t); returned+retainedBytes/2 > live {
		t.Fatalf("read %d bytes while retaining %d and %d bytes after returning it", live,
			retainedBytes, returned)
	}
}

func TestReadHeldBytesDoesNotAllocate(t *testing.T) {
	if allocations := testing.AllocsPerRun(100, func() { readHeldBytes() }); allocations != 0 {
		t.Fatalf("readHeldBytes allocated %v times per call", allocations)
	}
}

func TestReadHeldBytesReturnsLastReadWhileAnotherCallReads(t *testing.T) {
	last := mustReadHeldBytes(t)
	reading.Store(true)
	defer reading.Store(false)
	retained = make([]byte, retainedBytes)
	defer func() { retained = nil }()
	if got := mustReadHeldBytes(t); got != last {
		t.Fatalf("read %d bytes while another call reads, want the last read %d", got, last)
	}
}

// TestConcurrentReadsAreRaceFree is meant for -race, which reports a call that reads into the
// samples while another call does.
func TestConcurrentReadsAreRaceFree(t *testing.T) {
	var wg sync.WaitGroup
	for range 16 {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for range 100 {
				if held, ok := readHeldBytes(); !ok || held == 0 {
					t.Errorf("read %d bytes, reported %v", held, ok)
					return
				}
			}
		}()
	}
	wg.Wait()
}

func TestHookReportsHeldBytes(t *testing.T) {
	var usage envoyMemoryUsage
	usage.refused_allocations = 7
	if !envoy_dynamic_module_on_program_get_memory_usage(&usage) {
		t.Fatal("did not report the memory usage")
	}
	if usage.reserved_bytes == 0 || usage.refused_allocations != 0 {
		t.Fatalf("reported %d reserved bytes and %d refused allocations", usage.reserved_bytes,
			usage.refused_allocations)
	}
}

func TestHookReturnsFalseOnPanic(t *testing.T) {
	if envoy_dynamic_module_on_program_get_memory_usage(nil) {
		t.Fatal("reported the memory usage to a nil usage")
	}
}

func TestHookReturnsFalseWithoutEveryMetric(t *testing.T) {
	name := samples[1].Name
	samples[1].Name = "/unknown:bytes"
	defer func() { samples[1].Name = name }()
	for call := range 2 {
		var usage envoyMemoryUsage
		if envoy_dynamic_module_on_program_get_memory_usage(&usage) {
			t.Fatalf("call %d reported %d reserved bytes without every metric", call,
				usage.reserved_bytes)
		}
		if held, ok := readHeldBytes(); ok {
			t.Fatalf("call %d read %d bytes without every metric", call, held)
		}
	}
	reading.Store(true)
	held, ok := readHeldBytes()
	reading.Store(false)
	if ok {
		t.Fatalf("read %d bytes while another call reads after a read without every metric", held)
	}
	samples[1].Name = name
	if _, ok := readHeldBytes(); !ok {
		t.Fatal("did not read the held bytes once every metric is back")
	}
}
