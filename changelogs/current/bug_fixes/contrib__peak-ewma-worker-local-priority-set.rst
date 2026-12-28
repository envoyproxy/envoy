Fixed the ``peak_ewma`` load balancer to build each worker load balancer on that worker's own
priority set instead of the cluster's main thread priority set, and to attach its per-host RTT data on
the main thread when the thread aware load balancer initializes and as hosts are added. Before, every
worker read the main thread's host sets, registered callbacks on them, and attached host data from
worker threads, which raced on shared state. As the endpoint picking policy of
``load_aware_locality``, it now picks from the hosts of the locality that policy chose instead of from
the healthy hosts of the cluster's first priority.
