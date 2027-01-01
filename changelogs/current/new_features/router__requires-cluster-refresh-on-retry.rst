Added ``RetryPolicy::requiresClusterRefreshOnRetry()`` so stateful cross-cluster retry
policies can enforce that cluster refresh is active on every retry. Routes whose effective
configuration combines such a policy with ``hedge_on_per_try_timeout`` are rejected at
configuration load, runtime ``hedge_on_per_try_timeout`` is disabled regardless of source, and
retries and 0-RTT early data are disabled (with retry control headers stripped; any configured
``per_try_timeout`` still applies as in stock Envoy when no retry state exists) when
``downstreamCallbacks()`` is unavailable to refresh the route cluster.
