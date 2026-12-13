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
or its caller gives up, such as on the route's :ref:`timeout
<envoy_v3_api_field_config.route.v3.RouteAction.timeout>`. The route's :ref:`per_try_timeout
<envoy_v3_api_field_config.route.v3.RetryPolicy.per_try_timeout>` starts only once the request has a
connection, so it does not bound the wait, except for a WebSocket upgrade, whose per-try timeout
starts before the request is queued. :ref:`pending_rq_timeout
<envoy_v3_api_field_config.cluster.v3.Cluster.QueuingPolicies.pending_rq_timeout>` bounds how long
each request may wait in a connection pool's queue, from when it was queued and whatever the queue
policy. The bound is per connection pool attempt, not per request, so a retry and each further
connection pool an HTTP/3 request tries start a new wait. Each queued request holds one timer while
it waits. A request still waiting when the timeout passes is failed by the connection pool, which
keeps any connection still being established unless the pool is being drained for removal and no
other request is queued, and the timeout is not reported to outlier detection. The following cluster
fragment fails a request that waited more than 100 milliseconds, for example for a stream on an
HTTP/2 connection at its concurrent stream limit once the cluster has reached its
``max_connections`` circuit breaker:

.. code-block:: yaml

  connect_timeout: 1s
  queuing_policies:
    pending_rq_timeout: 0.1s

The timeout applies while the connection pool has an established connection to the host that is not
draining, busy or not. A request whose timeout passes while the pool is still establishing one waits
for it to connect or fail, which the cluster's :ref:`connect_timeout
<envoy_v3_api_field_config.cluster.v3.Cluster.connect_timeout>` bounds, and is failed once any
connection connects without serving it. So a host that never accepts a connection still fails the
requests waiting for it with a connect failure, which outlier detection sees. Where the HTTP/3
connectivity grid serves such a request over TCP, or times it out in a TCP pool that has an
established connection, a QUIC handshake that never completes marks HTTP/3 broken. A connection
still being established when another one connects, or when the requests waiting for it time out, can
fail after them, and then no request reports its failure. On HTTP/1 and TCP pools, where a queued
request usually waits for a connection of its own, set the timeout above the expected time to
connect, since such a request is failed at its timeout whenever another connection to the host is
established, or once one connects.

The :ref:`router <config_http_filters_router>` resets a request that timed out in the queue with the
``connection timeout`` reason and the ``UF`` response flag, so it is retried under the
``connect-failure``, ``reset``, ``reset-before-request``, ``5xx`` and ``gateway-error`` :ref:`retry
policies <config_http_filters_router_x-envoy-retry-on>`. Its response code details begin with
``upstream_reset_before_response_started{connection_timeout|pending_request_timeout``, and its
upstream transport failure reason begins with ``pending request timeout``. An HTTP/3 request whose
wait timed out in one connection pool is reset this way even when its other attempt failed to
connect, since the timeout shows that one protocol has or had an established connection to the host,
and its details name both attempts. The access log still names the upstream host whose pool timed
the request out, while that host's own error statistics do not count it. A retry may return to the
same saturated connection pool unless the retry policy skips previously attempted hosts, for example
with the ``envoy.retry_host_predicates.previous_hosts`` predicate. The TCP proxy treats it as a
local connection failure, with or without tunneling, and retries it up to :ref:`max_connect_attempts
<envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.max_connect_attempts>`, after
which the connection carries the ``URX`` response flag. The UDP proxy's tunneling also retries it as
a local connection failure, up to its own connect attempts.

After enabling it, check the ``upstream_rq_pending_timeout`` :ref:`cluster statistic
<config_cluster_manager_cluster_stats>`, which counts each request the pending timeout failed. An
HTTP/3 request whose wait timed out in more than one connection pool counts once for each, and so
does the HTTP/3 attempt the grid keeps after TCP served the request.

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

Observability
-------------

The ``upstream_rq_pending_active`` gauge reports the number of requests currently waiting for a
connection pool connection. For queue policies that report an overloaded state, such as adaptive
LIFO, ``upstream_queue_overloaded`` reports the number of connection pool pending request queues
currently overloaded. Both are documented in the :ref:`cluster statistics
<config_cluster_manager_cluster_stats>`.
