.. _operations_performance:

Performance
===========

Envoy is architected to optimize scalability and resource utilization by running an event loop on a
:ref:`small number of threads <arch_overview_threading>`. The "main" thread is responsible for
control plane processing, and each "worker" thread handles a portion of the data plane processing.
Envoy exposes up to three statistics to monitor performance of the event loops on all these threads.

* **Loop duration:** Some amount of processing is done on each iteration of the event loop. This
  amount will naturally vary with changes in load. However, if one or more threads have an unusually
  long-tailed loop duration, it may indicate a performance issue. For example, work might not be
  distributed fairly across the worker threads, or there may be a long blocking operation in an
  extension that's impeding progress.

* **Poll delay:** On each iteration of the event loop, the event dispatcher polls for I/O events
  and "wakes up" either when some I/O events are ready to be processed or when a timeout fires,
  whichever occurs first. In the case of a timeout, we can measure the difference between the
  expected wakeup time and the actual wakeup time after polling; this difference is called the "poll
  delay." It's normal to see some small poll delay, usually equal to the kernel scheduler's "time
  slice" or "quantum"---this depends on the specific operating system on which Envoy is
  running---but if this number elevates substantially above its normal observed baseline, it likely
  indicates kernel scheduler delays.

* **Loop CPU time:** Within the span of each loop duration, the event dispatcher can also read
  the thread's CPU clock. When the sum of a thread's loop durations over a flush interval runs well
  above the sum of its loop CPU times, the thread spent that time waiting, for a CPU under a
  throttled quota or on a blocking call, rather than computing. On Linux each read of that clock is
  a system call, and the dispatcher reads it twice in each iteration of the event loop, so this
  statistic is created and recorded only when the restart feature
  ``envoy.restart_features.dispatcher_loop_cpu_time`` is set to true at startup. It is false by
  default.

These statistics can be enabled by setting :ref:`enable_dispatcher_stats <envoy_v3_api_field_config.bootstrap.v3.Bootstrap.enable_dispatcher_stats>`
to true.

.. warning::

  Note that enabling dispatcher stats records a value for each iteration of the event loop on every
  thread. This should normally be minimal overhead, but when using
  :ref:`statsd <envoy_v3_api_msg_config.metrics.v3.StatsdSink>`, it will send each observed value over
  the wire individually because the statsd protocol doesn't have any way to represent a histogram
  summary. Be aware that this can be a very large volume of data.

Event loop statistics
---------------------

The event dispatcher for the main thread has a statistics tree rooted at *server.dispatcher.*, and
the event dispatcher for each worker thread has a statistics tree rooted at
*listener_manager.worker_<id>.dispatcher.*, each with the following statistics:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  loop_duration_us, Histogram, Event loop durations in microseconds
  poll_delay_us, Histogram, Polling delays in microseconds
  loop_cpu_time, Histogram, "CPU time in microseconds that the thread used within each event loop duration, present only with the restart feature above and recorded only on platforms with a thread CPU clock"

Note that any auxiliary threads are not included here.

.. _operations_performance_watchdog:

Watchdog
--------

In addition to event loop statistics, Envoy also include a configurable
:ref:`watchdog <envoy_v3_api_field_config.bootstrap.v3.Bootstrap.watchdogs>`
system that can increment statistics when Envoy is not responsive and
optionally kill the server. The system has two separate watchdog configs, one
for the main thread and one for worker threads; this is helpful as the different
threads have different workloads. The system also has an extension point
allowing for custom actions to be taken based on watchdog events. The
statistics are useful for understanding at a high level whether Envoy's event
loop is not responsive either because it is doing too much work, blocking, or
not being scheduled by the OS.

The watchdog emits aggregated statistics in both *main_thread* and *workers*.
In addition, it emits individual statistics under  *server.<thread_name>.* trees.
*<thread_name>* is equal to *main_thread*, *worker_0*, *worker_1*, etc.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  watchdog_miss, Counter, Number of standard misses
  watchdog_mega_miss, Counter, Number of mega misses
