Added the runtime guard ``envoy.restart_features.defer_stat_deletion``, default ``false``. When set
to ``true``, a stat whose last reference is released is deleted later on the main thread, at most
1000 stats per event-loop iteration, instead of right away on the thread that released it. This
keeps a worker thread from deleting a stat while the main thread reads it, for example while
flushing stats sinks or serving admin stats endpoints. As a
:ref:`restart feature <arch_overview_runtime_restart_features>`, the guard is captured only at
startup, which keeps the semantics straightforward and minimizes the overhead per stat deletion, so
set it in a runtime layer that is present at startup, such as a static layer.
