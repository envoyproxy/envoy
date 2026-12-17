Fixed data races in the ``peak_ewma`` load balancer. Every worker attached its data to a host
that other workers were already routing to, an unsynchronized write that a host added by an
update could reach while requests were in flight, and every worker's load balancer read the main
thread's priority set instead of its own. The data is now attached on the main thread before the
hosts reach the workers, and each worker's load balancer reads its own priority set.
