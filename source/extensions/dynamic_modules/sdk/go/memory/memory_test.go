package memory

import (
	"runtime"
	"sync"
	"testing"
)

const retainedBytes = 64 << 20

var retained []byte

func TestReadAllocatedBytesTracksRetainedHeap(t *testing.T) {
	retained = make([]byte, retainedBytes)
	if got := readAllocatedBytes(); got < retainedBytes {
		t.Fatalf("read %d bytes while retaining %d", got, retainedBytes)
	}
	retained = nil
	runtime.GC()
	if got := readAllocatedBytes(); got >= retainedBytes {
		t.Fatalf("read %d bytes after releasing %d", got, retainedBytes)
	}
}

func TestReadAllocatedBytesDoesNotAllocate(t *testing.T) {
	if allocations := testing.AllocsPerRun(100, func() { readAllocatedBytes() }); allocations != 0 {
		t.Fatalf("readAllocatedBytes allocated %v times per call", allocations)
	}
}

func TestReadAllocatedBytesReturnsLastReadWhileAnotherCallReads(t *testing.T) {
	last := readAllocatedBytes()
	reading.Store(true)
	defer reading.Store(false)
	retained = make([]byte, retainedBytes)
	defer func() { retained = nil }()
	if got := readAllocatedBytes(); got != last {
		t.Fatalf("read %d bytes while another call reads, want the last read %d", got, last)
	}
}

func TestConcurrentReadsReportTheHeap(t *testing.T) {
	var wg sync.WaitGroup
	for range 16 {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for range 100 {
				if readAllocatedBytes() == 0 {
					t.Error("read 0 bytes")
					return
				}
			}
		}()
	}
	wg.Wait()
}
