.. _config_cluster_manager_pending_request_queueing:

Pending request queueing
========================

When no upstream connection is immediately available, a connection pool may queue a request while
it establishes a connection or waits for connection capacity. The
:ref:`maximum pending requests circuit breaker
<envoy_v3_api_field_config.cluster.v3.CircuitBreakers.Thresholds.max_pending_requests>` limits how
many requests may wait. A queue policy controls the order in which those requests are selected when
capacity becomes available; it does not change the circuit breaker limit.

The policy is configured with
:ref:`Cluster.queuing_policies
<envoy_v3_api_field_config.cluster.v3.Cluster.queuing_policies>`. If no policy is configured, Envoy
uses FIFO ordering.

Pending request timeout
-----------------------

By default a request may wait in the queue until it gets a connection, its connection attempt fails
or its caller gives up, such as on the route's
:ref:`timeout <envoy_v3_api_field_config.route.v3.RouteAction.timeout>`. The route's
:ref:`per_try_timeout <envoy_v3_api_field_config.route.v3.RetryPolicy.per_try_timeout>` starts only
once the request has a connection, so it does not bound the wait.
:ref:`pending_rq_timeout <envoy_v3_api_field_config.cluster.v3.Cluster.QueuingPolicies.pending_rq_timeout>`
bounds how long each request may wait in the queue, from when it was queued and whatever the queue
policy. It must be greater than the cluster's
:ref:`connect_timeout <envoy_v3_api_field_config.cluster.v3.Cluster.connect_timeout>`, so that a
host that never accepts is still charged as a connect failure through the connections that queued
requests start. A request still waiting when the timeout passes is failed with a ``connection timeout``
reset, which the router may retry, for example under the ``connect-failure`` retry policy, and which
is not reported to outlier detection. A retry may return to the same saturated connection pool
unless the retry policy skips previously attempted hosts, for example with the
``envoy.retry_host_predicates.previous_hosts`` predicate. The following cluster fragment fails a
request that waited more than 500 milliseconds:

.. code-block:: yaml

  connect_timeout: 0.25s
  queuing_policies:
    pending_rq_timeout: 0.5s

After enabling it, check the ``upstream_rq_pending_timeout``
:ref:`cluster statistic <config_cluster_manager_cluster_stats>`, which counts each request failed
this way, and the response code details that the HTTP router records in the access log, which read
``upstream_reset_before_response_started{connection_timeout|pending_request_timeout}`` for such a
request.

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

.. code-block:: yaml

  queuing_policies:
    pending_rq_policy:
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
currently overloaded. Both are documented in the :ref:`cluster statistics
<config_cluster_manager_cluster_stats>`.
