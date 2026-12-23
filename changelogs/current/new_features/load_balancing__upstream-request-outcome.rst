Added ``HostLbPolicyData::onUpstreamRequestOutcome()``, which per-host data of a load balancing
policy opts into with ``receivesUpstreamRequestOutcome()``. It reports each attempt of an HTTP
request that Envoy sends to the host through an upstream HTTP filter chain, as the router does, when
the host's final response headers arrive, with their status and latency, or when the attempt ends
without them after the whole request was sent, so a latency-aware policy can measure its hosts
without a companion HTTP filter.
