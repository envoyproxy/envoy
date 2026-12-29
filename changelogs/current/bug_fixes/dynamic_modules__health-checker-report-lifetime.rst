Fixed a crash in the dynamic modules health checker when a cluster was removed or replaced while a health
check result reported by the module was waiting to run on the main thread. The waiting result kept the
health checker alive and then used the destroyed cluster. A waiting result no longer holds a reference to
the health checker, and a result that runs after the host or the cluster is gone is dropped.
