.. _config_cluster_manager_pending_request_queueing:

Pending request queueing
========================

When no upstream connection is immediately available, a connection pool may queue a request while
it establishes a connection or waits for connection capacity. The
:ref:`maximum pending requests circuit breaker
<envoy_v3_api_field_config.cluster.v3.CircuitBreakers.Thresholds.max_pending_requests>` limits how
many requests may wait. A queue policy controls how those requests are selected when capacity
becomes available. A policy may also drop requests to shed load, but it does not change the circuit
breaker limit.

The policy is configured with
:ref:`Cluster.queuing_policies
<envoy_v3_api_field_config.cluster.v3.Cluster.queuing_policies>`. If no policy is configured, Envoy
uses FIFO ordering.

Pending request timeout
-----------------------

By default a request may wait in the queue until it gets a connection, its connection attempt fails
or its caller gives up, such as on the route's :ref:`timeout
<envoy_v3_api_field_config.route.v3.RouteAction.timeout>`. The route's :ref:`per_try_timeout
<envoy_v3_api_field_config.route.v3.RetryPolicy.per_try_timeout>` starts only once the request has a
connection, so it does not bound the wait, except for a WebSocket upgrade, whose per-try timeout
starts before the request is queued. :ref:`pending_rq_timeout
<envoy_v3_api_field_config.cluster.v3.Cluster.QueuingPolicies.pending_rq_timeout>` bounds how long
each request may wait in a connection pool's queue, from when it was queued and whatever the queue
policy. The bound is per connection pool attempt, not per request, so a retry and each further
connection pool an HTTP/3 request tries start a new wait. Each queued request holds one timer while
it waits. The following cluster fails a request that waited more than 100 milliseconds, for
example for a stream on an HTTP/2 connection at its concurrent stream limit once the cluster has
reached its ``max_connections`` circuit breaker. Its timeout sits below ``connect_timeout``, which
trades passive outlier detection of a host that never accepts a connection, as described below:

.. yamlinclude:: _include/pending-request-queueing-timeout.yaml
    :path: static_resources.clusters[name=service]

A request still waiting when the timeout passes is failed by the connection pool, whether the pool
has an established connection or is still establishing one. The pool keeps any connection still
being established, unless the pool is being drained for removal and no other request is queued, so
that connection can serve the next request. A long wait does not by itself show that the host
failed, so the timeout is not reported to outlier detection.

A connect failure reaches outlier detection only through the requests still waiting when it happens,
since the connection pool fails each of them with it. With a timeout below the cluster's
:ref:`connect_timeout <envoy_v3_api_field_config.cluster.v3.Cluster.connect_timeout>`, a request
that started a connection to a host that never accepts it times out before that connection fails, so
passive outlier detection sees fewer connect failures of such a host, and none when no request is
waiting as its connect attempt fails. Likewise an HTTP/3 attempt whose QUIC handshake does not
complete within the timeout ends as a pending timeout, which keeps that request from marking HTTP/3
broken, so for a host whose QUIC handshakes never complete the grid may keep trying HTTP/3 first,
which delays each request's TCP attempt. Set the timeout above ``connect_timeout`` where passive
outlier detection must catch a host that never accepts a connection, or rely on :ref:`active health
checking <arch_overview_health_checking>` to remove such a host. On HTTP/1 and TCP pools, where a
queued request usually waits for a connection of its own, a timeout below the expected time to
connect fails most requests to a new or cold host.

The :ref:`router <config_http_filters_router>` resets a request that timed out in the queue with the
``connection timeout`` reason and the ``UF`` response flag, so it is retried under the
``connect-failure``, ``reset``, ``reset-before-request``, ``5xx`` and ``gateway-error`` :ref:`retry
policies <config_http_filters_router_x-envoy-retry-on>`. Its response code details begin with
``upstream_reset_before_response_started{connection_timeout|pending_request_timeout``, and its
upstream transport failure reason begins with ``pending request timeout``. When the last attempt of
an HTTP/3 request to end times out in the queue and another attempt failed to connect, the HTTP/3
connectivity grid reports that connect failure rather than the pending timeout, and the router
reports it to outlier detection as it does any connect failure. When the router sees the pending
timeout itself, the access log still names the upstream host whose pool timed the request out, while
that host's own error statistics do not count it. A retry may return to the same saturated
connection pool unless the retry policy skips previously attempted hosts, for example with the
``envoy.retry_host_predicates.previous_hosts`` predicate. The retries :ref:`circuit breaker
<arch_overview_circuit_break>` and any retry budget cap the extra load such retries put on a
saturated cluster. The TCP proxy treats it as a local connection failure, with or without tunneling,
and makes up to :ref:`max_connect_attempts
<envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.max_connect_attempts>` attempts
in all, after which the connection carries the ``URX`` response flag. The UDP proxy's tunneling also
treats it as a local connection failure, within its own connect attempts.

After enabling it, check the ``upstream_rq_pending_timeout`` :ref:`cluster statistic
<config_cluster_manager_cluster_stats>`, which counts each wait in a connection pool's queue that
the pending timeout failed. An HTTP/3 request whose wait timed out in more than one connection pool
counts once for each, and so does the HTTP/3 attempt the grid keeps after TCP served the request. To
turn the timeout off, remove the field. A connection pool reads it when it is built, so a cluster
update applies to the connection pools the updated cluster builds.

Queue policies
--------------

FIFO
~~~~

The :ref:`FIFO queue policy
<envoy_v3_api_msg_extensions.queue_policy.fifo.v3.FifoQueuePolicyConfig>` selects the oldest
pending request first.

Adaptive LIFO
~~~~~~~~~~~~~

The :ref:`adaptive LIFO queue policy
<envoy_v3_api_msg_extensions.queue_policy.adaptive_lifo.v3.AdaptiveLifoQueuePolicyConfig>` uses FIFO
ordering until the queue size reaches the configured high watermark. It then selects the most
recently queued request until the queue size reaches or falls below the low watermark. The
watermarks are absolute request counts applied independently to each connection pool's pending
request queue.
Separate watermarks prevent the policy from repeatedly switching order near the overload boundary.

Adaptive LIFO prioritizes newer requests during overload. Older requests may wait longer, and under
sustained overload they may time out before being selected.

The following cluster fragment configures each connection pool to enter LIFO mode when it has 80
pending requests and return to FIFO mode when it has 60 or fewer pending requests:

.. yamlinclude:: _include/pending-request-queueing-adaptive-lifo.yaml
    :path: static_resources.clusters[name=service].queuing_policies

CoDel
~~~~~

The :ref:`CoDel queue policy
<envoy_v3_api_msg_extensions.queue_policy.codel.v3.CodelQueuePolicyConfig>` measures how long
the oldest request has waited in the pending queue, independently of dispatch order. During each
observation interval, it records the minimum sampled delay. If that minimum remains above the
target delay for a complete interval, the queue is considered persistently overloaded. CoDel then
drops the oldest requests whose delay is more than twice the target until queue delay recovers.

CoDel wraps another queue policy. Before dispatch, CoDel checks for requests to drop in enqueue
order. The underlying policy selects the next request to dispatch from the remaining queue. FIFO is
used when no underlying policy is configured. The default target delay is 5 milliseconds and the
default interval is 100 milliseconds. Both values must be positive; sub-millisecond values are
supported, and the interval must exceed the target.

The following cluster fragment uses adaptive LIFO ordering inside CoDel:

.. code-block:: yaml

  queuing_policies:
    pending_rq_policy:
      name: envoy.queue_policy.codel
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.queue_policy.codel.v3.CodelQueuePolicyConfig
        target_delay: 0.005s
        interval: 0.100s
        underlying_queue_policy:
          name: envoy.queue_policy.adaptive_lifo
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.queue_policy.adaptive_lifo.v3.AdaptiveLifoQueuePolicyConfig
            high_watermark: 80
            low_watermark: 60

Observability
-------------

The ``upstream_rq_pending_active`` gauge reports the number of requests currently waiting for a
connection pool connection. For queue policies that report an overloaded state, such as adaptive
LIFO, ``upstream_queue_overloaded`` reports the number of connection pool pending request queues
currently overloaded. ``upstream_rq_pending_dropped`` counts pending requests dropped by a queue
policy, such as CoDel. The ``upstream_rq_pending_timeout`` counter counts each wait that the pending
request timeout failed. All four are documented in the :ref:`cluster statistics
<config_cluster_manager_cluster_stats>`.
