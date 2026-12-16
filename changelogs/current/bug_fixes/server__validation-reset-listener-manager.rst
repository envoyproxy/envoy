Fixed a use-after-free crash during ``--mode validate`` teardown when a listener-owned xDS
subscription (such as VHDS) unsubscribes over a Google gRPC stream after ``ClusterManager`` and
thread-local storage were already shut down. ``ValidationInstance::shutdown()`` now resets
``listener_manager_`` right after ``thread_local_.shutdownGlobalThreading()`` and before shutting
down ``ClusterManager`` and ``thread_local_``.
