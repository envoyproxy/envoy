// Package pending_task is what the pending_task filters and sink of the test modules share. Their
// tasks never run, since the host test drops what they post, and the host test observes that the
// garbage collector released the objects that scheduled them.
package pending_task

/*
#include <stdbool.h>
#include <stdint.h>
*/
import "C"
import (
	"runtime"
	"sync/atomic"
	"time"

	"github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/shared"
)

var (
	released atomic.Uint32
	late     func()
	// held keeps every scheduler for good, as a goroutine that waits with nothing else would. It must
	// not keep the owner alive, neither through the scheduler nor through a task that is still in it.
	held []shared.Scheduler
)

// Owner schedules tasks that hold it. The object under test embeds it, so a task holds that object
// too.
type Owner struct {
	// Mode says when a filter schedules its task, or which object is not created.
	Mode      string
	handle    interface{ GetScheduler() shared.Scheduler }
	scheduler shared.Scheduler
	// probe counts as released once it is garbage collected. It points at nothing, since a finalizer
	// is not guaranteed to run for an object in a cycle. The size keeps it out of the allocator for
	// tiny objects, which can hold back a finalizer.
	probe *[32]byte
}

// NewOwner returns an owner that schedules on the scheduler of handle.
func NewOwner(handle interface{ GetScheduler() shared.Scheduler }, mode string) Owner {
	probe := new([32]byte)
	runtime.SetFinalizer(probe, func(*[32]byte) { released.Add(1) })
	return Owner{Mode: mode, handle: handle, probe: probe}
}

func (o *Owner) run() { panic("the task must not run") }

func (o *Owner) getScheduler() {
	o.scheduler = o.handle.GetScheduler()
	held = append(held, o.scheduler)
}

// Schedule schedules a task that holds the owner, which holds the scheduler.
func (o *Owner) Schedule() {
	o.getScheduler()
	o.scheduler.Schedule(o.run)
}

// StartFactory is what a factory or a sink does when it is created. In the mode that schedules in the
// destroy hook, that hook is the first to get the scheduler.
func (o *Owner) StartFactory() {
	if o.Mode != "in_destroy" {
		o.Schedule()
	}
}

// Start is what a filter does in its first hook.
func (o *Owner) Start() {
	switch o.Mode {
	case "before_destroy":
		o.Schedule()
	case "after_destroy":
		o.getScheduler()
		late = func() { o.scheduler.Schedule(o.run) }
	}
}

// Destroy is what a filter does in its destroy hook.
func (o *Owner) Destroy() {
	if o.Mode == "in_destroy" || o.Mode == "throw_in_destroy" {
		o.Schedule()
	}
	o.maybePanic()
}

// DestroyFactory is what a factory or a sink does in its destroy hook.
func (o *Owner) DestroyFactory() {
	o.Schedule()
	o.maybePanic()
}

func (o *Owner) maybePanic() {
	if o.Mode == "throw_in_destroy" {
		panic(o.Mode)
	}
}

// Runs what a filter left for after its destruction, then reports whether count owners were released
// and takes them off the total if so.
//
//export dynamic_module_test_take_released_owners
func dynamic_module_test_take_released_owners(count C.uint32_t) C.bool {
	if late != nil {
		late()
		late = nil
	}
	for range 200 {
		runtime.GC()
		if released.Load() >= uint32(count) {
			released.Add(-uint32(count))
			return true
		}
		// The finalizer goroutine runs after the collection that queued the finalizer.
		time.Sleep(10 * time.Millisecond)
	}
	return false
}
