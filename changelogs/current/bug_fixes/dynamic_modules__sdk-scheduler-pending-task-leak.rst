Fixed a memory leak in the Go and C++ SDKs of dynamic modules. A task that a module scheduled and
Envoy never ran, for example because the client reset the stream first, stayed in the scheduler. If
the task held the scheduler, directly or, in Go, through a filter that keeps it in a field, neither was
ever freed. The HTTP, network and listener filter and filter configuration schedulers, and the Go stats
sink scheduler, now drop the tasks that have not run when their owner is destroyed, and drop any task
scheduled later. The Go SDK now also deletes the scheduler in Envoy at that point, or when a
``Schedule`` call that is still in progress returns. It used a finalizer before, which could delete the
scheduler during such a call. A Go filter, filter configuration or stats sink whose ``OnDestroy``
panics, and a C++ network or listener filter or configuration whose ``onDestroy`` throws, are now freed.
