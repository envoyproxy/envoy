Fixed the contrib Peak EWMA load balancer to build each worker load balancer on that worker's own
priority set instead of the cluster's main thread priority set, and to attach its per-host RTT data on
the main thread when the thread aware load balancer initializes and as hosts are added. Before, every
worker read the main thread's host sets, registered callbacks on them, and attached host data from
worker threads, which raced on shared state.
