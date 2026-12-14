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

func TestReadHeldBytesCoversRetainedHeap(t *testing.T) {
	retained = make([]byte, retainedBytes)
	defer func() { retained = nil }()
	if got := mustReadHeldBytes(t); got < retainedBytes {
		t.Fatalf("read %d bytes while retaining %d", got, retainedBytes)
	}
}

func TestReadHeldBytesCoversFreeHeapUntilScavenged(t *testing.T) {
	retained = make([]byte, retainedBytes)
	retained = nil
	runtime.GC()
	// The scavenger returns free heap gradually, so most of it is still held right after the
	// collection.
	held := mustReadHeldBytes(t)
	if held < retainedBytes/2 {
		t.Fatalf("read %d bytes right after releasing %d", held, retainedBytes)
	}
	debug.FreeOSMemory()
	if scavenged := mustReadHeldBytes(t); held-scavenged < retainedBytes/2 {
		t.Fatalf("read %d bytes before and %d bytes after returning %d to the operating system",
			held, scavenged, retainedBytes)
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
	lastReadHeldBytes.Store(unreported)
	defer lastReadHeldBytes.Store(last)
	if got, ok := readHeldBytes(); ok {
		t.Fatalf("read %d bytes while another call reads after a failed read", got)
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

func TestHeldBytesRequiresEveryMetric(t *testing.T) {
	for _, names := range [][2]string{
		{"/memory/classes/total:bytes", "/memory/classes/heap/released:bytes"},
		{"/unknown:bytes", "/memory/classes/heap/released:bytes"},
		{"/memory/classes/total:bytes", "/unknown:bytes"},
	} {
		read := []metrics.Sample{{Name: names[0]}, {Name: names[1]}}
		metrics.Read(read)
		known := names[0] != "/unknown:bytes" && names[1] != "/unknown:bytes"
		if held, ok := heldBytes(read); ok != known || (ok && held == 0) {
			t.Errorf("%v: got %d bytes, reported %v", names, held, ok)
		}
	}
}

func TestReportMemoryUsage(t *testing.T) {
	usage := memoryUsage{refusedAllocations: 7}
	if !reportMemoryUsage(&usage) {
		t.Fatal("did not report the memory usage")
	}
	if usage.reservedBytes == 0 || usage.refusedAllocations != 0 {
		t.Fatalf("reported %+v", usage)
	}
}

func TestReportMemoryUsageReturnsFalseOnPanic(t *testing.T) {
	if reportMemoryUsage(nil) {
		t.Fatal("reported the memory usage to a nil usage")
	}
}
