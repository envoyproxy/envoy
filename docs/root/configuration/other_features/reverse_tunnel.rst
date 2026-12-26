.. _overview_reverse_tunnel:

Reverse tunnels overview
========================

.. attention::

  The reverse tunnels feature is experimental and is currently under active development.

Envoy supports reverse tunnels that enable establishing persistent connections from downstream Envoy
instances to upstream Envoy instances without requiring the upstream to be directly reachable from the
downstream. This feature is particularly useful in scenarios where downstream instances are behind NATs,
firewalls, or in private networks, and need to communicate with upstream instances in public networks
or cloud environments.

Reverse tunnels invert the typical connection model: the downstream Envoy initiates TCP connections to
upstream Envoy instances and keeps them alive for reuse. These connections are established using a
handshake protocol, after which traffic can be forwarded bidirectionally. Services behind the upstream
Envoy can send requests through the tunnel to downstream services behind the initiator Envoy, effectively
treating the normally unreachable downstream services as if they were directly accessible.

.. image:: images/reverse_tunnel_arch.svg
   :width: 90%
   :align: center

.. _config_reverse_tunnel_bootstrap:

Reverse tunnels require the following extensions:

#. **Downstream socket interface**: Registered as a bootstrap extension on the initiator Envoy to initiate and maintain reverse tunnels.
#. **Upstream socket interface**: Registered as a bootstrap extension on the responder Envoy to accept and manage reverse tunnels.
#. **Reverse tunnel network filter**: Configured on the responder Envoy to accept and validate reverse tunnel handshake requests.
#. **Reverse connection cluster**: Configured on the responder Envoy to route data requests to downstream nodes through established reverse tunnels.

.. _config_reverse_tunnel_configuration_files:

.. _config_reverse_tunnel_initiator:

Initiator configuration (downstream Envoy)
-------------------------------------------

The initiator Envoy (downstream) requires the following configuration components to establish reverse tunnels:

.. _config_reverse_tunnel_downstream_socket_interface:

Downstream socket interface
~~~~~~~~~~~~~~~~~~~~~~~~~~~

.. yamlinclude:: /_configs/reverse_connection/initiator-envoy.yaml
    :path:
       bootstrap_extensions[name=envoy.bootstrap.reverse_tunnel.downstream_socket_interface]

This extension enables the initiator Envoy to establish and maintain reverse tunnel connections to the responder Envoy.

.. _config_reverse_tunnel_listener:

Reverse tunnel listener
~~~~~~~~~~~~~~~~~~~~~~~~

The reverse tunnel listener triggers reverse connection initiation to the upstream Envoy and encodes
identity metadata for the local Envoy instance. The listener's address field uses a special ``rc://``
format to specify connection parameters, and its route configuration defines which downstream services
are reachable through the reverse tunnel.

.. yamlinclude:: /_configs/reverse_connection/initiator-envoy.yaml
    :path: static_resources.listeners[name=reverse_conn_listener]

The special ``rc://`` address format encodes connection and identity metadata:

``rc://src_node_id:src_cluster_id:src_tenant_id@remote_cluster:connection_count``

In the example above, this expands to:

* ``src_node_id``: ``downstream-node`` - Unique identifier for this specific Envoy instance.
* ``src_cluster_id``: ``downstream-cluster`` - Logical grouping identifier for this Envoy and its peers.
* ``src_tenant_id``: ``downstream-tenant`` - Tenant identifier for multi-tenant isolation.
* ``remote_cluster``: ``upstream-cluster`` - Name of the upstream cluster to connect to.
* ``connection_count``: ``1`` - Number of reverse connections to establish to **each resolved
  endpoint (host)** of the remote cluster, not per cluster. See
  :ref:`Connection count semantics <config_reverse_tunnel_connection_count>` below.

The identifiers serve the following purposes:

* **src_node_id**: Each node must have a unique ``src_node_id`` across the entire system to ensure proper routing and connection management. Data requests can target a specific node by its ID.
* **src_cluster_id**: Multiple nodes can share the same ``src_cluster_id``, forming a logical group. Data requests sent using the cluster ID will be load balanced across all nodes in that cluster. The ``src_cluster_id`` must not collide with any ``src_node_id``.
* **src_tenant_id**: Used in multi-tenant environments to isolate traffic and resources between different tenants or organizational units.

.. _config_reverse_tunnel_connection_count:

.. note::

  ``connection_count`` is applied **per resolved endpoint (host)**, not per cluster. The initiator
  resolves the remote cluster to its set of hosts and maintains ``connection_count`` connections to
  each one, so each worker's total for a cluster is ``number_of_resolved_endpoints * connection_count``.
  For example, a cluster that resolves to 2 endpoints (such as a ``STRICT_DNS`` cluster or a headless
  ``Service`` with 2 replicas) with ``connection_count: 4`` establishes 8 connections per worker, 4 to
  each endpoint, not 4 shared across the cluster. Each initiator worker holds its own copy of the
  listener with its own dial loop, so the initiator as a whole maintains
  ``workers * number_of_resolved_endpoints * connection_count`` connections. Size your socket budget
  accordingly.

  ``connection_count`` must be between ``0`` and ``1024``. A count of ``0`` keeps the listener idle,
  dialing nothing until a listener update raises the count.

The ``downstream-service`` cluster in the example refers to the service behind the initiator Envoy that will be accessed via reverse tunnels from services behind the responder Envoy.

.. yamlinclude:: /_configs/reverse_connection/initiator-envoy.yaml
    :path: static_resources.clusters[name=downstream-service]

Upstream cluster
~~~~~~~~~~~~~~~~~

Each upstream Envoy to which reverse tunnels should be established requires a cluster configuration.
This cluster can be defined statically in the bootstrap configuration or added dynamically via the
:ref:`Cluster Discovery Service (CDS) <config_cluster_manager_cds>`.

.. yamlinclude:: /_configs/reverse_connection/initiator-envoy.yaml
    :path: static_resources.clusters[name=upstream-cluster]

Multiple cluster support
~~~~~~~~~~~~~~~~~~~~~~~~~

To establish reverse tunnels to multiple upstream clusters simultaneously, use the ``additional_addresses``
field on the listener. Each address in this list specifies an additional upstream cluster and the number
of connections to establish to each of its resolved endpoints.

.. yamlinclude:: _include/reverse-tunnel-initiator.yaml
    :path: static_resources.listeners[name=multi_cluster_listener]

This configuration establishes:

* 2 connections to each resolved endpoint of ``cluster-a``
* 3 connections to each resolved endpoint of ``cluster-b``

(per :ref:`Connection count semantics <config_reverse_tunnel_connection_count>`).

.. _config_reverse_tunnel_tls:

TLS configuration
~~~~~~~~~~~~~~~~~

For secure reverse tunnel establishment, configure a TLS transport socket on each upstream cluster
the listener connects to. The example below shows mutual TLS (mTLS) configuration with certificate
pinning on ``cluster-a`` (``cluster-b`` is configured the same way):

.. yamlinclude:: _include/reverse-tunnel-initiator.yaml
    :path: static_resources.clusters[name=cluster-a]
    :emphasize: transport_socket

This configuration provides mutual TLS authentication between the initiator and responder Envoys.
The client certificate authenticates the initiator when the responder's tunnel listener sets
``require_client_certificate`` with a ``trusted_ca``, while the server certificate and SPKI pinning
authenticate the responder. The default handshake on this connection is an HTTP/1.1 request, so the
example offers only ``http/1.1`` in ALPN. ALPN here does not select the protocol of data requests,
which the reverse connection cluster on the responder sets, as
:ref:`Protocol <config_reverse_connection_protocol>` describes. An initiator that also offers
``h2``, as one moving between protocols might, still completes the handshake when the responder
picks ``h2``, and its data requests still use the cluster's protocol. This TLS session covers only
the handshake, since both ends hand the tunnel's socket on without it. To protect data requests, set
a TLS transport socket on the reverse connection cluster and on the filter chain of the initiator's
``rc://`` listener, the client and the server of a second TLS session over the tunnel. For mutual
TLS on that session, give the cluster a client certificate, give both ends a ``validation_context``
with a ``trusted_ca``, and set ``require_client_certificate`` on the ``rc://`` filter chain. That
session's ALPN selects the initiator's codec, so leave ``h2`` out of the cluster's
``alpn_protocols`` for an HTTP/1.1 cluster, whose pool offers ``http/1.1`` when none is set.

.. _config_reverse_tunnel_responder:

Responder configuration (upstream Envoy)
-----------------------------------------

The responder Envoy (upstream) requires the following configuration components to accept reverse tunnels:

.. _config_reverse_tunnel_upstream_socket_interface:

Upstream socket interface
~~~~~~~~~~~~~~~~~~~~~~~~~

.. yamlinclude:: /_configs/reverse_connection/responder-envoy.yaml
    :path:
       bootstrap_extensions[name=envoy.bootstrap.reverse_tunnel.upstream_socket_interface]

This extension enables the responder Envoy to accept and manage incoming reverse tunnel connections from initiator Envoys.

Tenant isolation can be enabled at the bootstrap level by setting ``enable_tenant_isolation: true`` in the
upstream socket interface configuration:

.. yamlinclude:: /_configs/reverse_connection/responder-envoy-tenant-isolation.yaml
    :path: bootstrap_extensions

When tenant isolation is enabled, Envoy scopes cached reverse tunnel sockets by tenant. The socket interface
concatenates the tenant identifier with the node and cluster identifiers using the ``:`` delimiter (for example
``tenant-a:node-1``). Because the delimiter is part of the composite key, handshake requests that include ``:``
in any of the reverse tunnel headers are rejected with ``400`` to prevent ambiguous lookups. The flag defaults
to ``false`` to preserve existing behaviour.

Lifecycle access logs
~~~~~~~~~~~~~~~~~~~~~

The upstream socket interface can emit access logs for reverse-tunnel lifecycle events directly from
reverse-tunnel-owned code. Configure the ``access_log`` field on
``envoy.bootstrap.reverse_tunnel.upstream_socket_interface`` to log tunnel setup, socket handoff,
tunnel close, and post-handoff HTTP/2 keepalive timeout events:

.. yamlinclude:: /_configs/reverse_connection/responder-envoy.yaml
    :path: bootstrap_extensions

The lifecycle logger emits the following event names:

**Core lifecycle events:**

* ``tunnel_setup`` – emitted when a new reverse tunnel connection is accepted and cached.
* ``socket_handoff`` – emitted when a cached idle socket is handed off to an upstream connection pool.
* ``tunnel_closed`` – emitted when the reverse tunnel connection is closed.
* ``http2_keepalive_timeout`` – emitted when the upstream connection closes locally due to an HTTP/2 keepalive (``PING``) timeout after handoff.

**Idle-phase ping events** (emitted while the socket is idle in the cache):

* ``idle_ping_sent`` – an ``RPING`` probe was sent to verify the idle connection is alive.
* ``idle_ping_ack`` – a read held one or more whole ``RPING`` acknowledgements.
* ``idle_ping_miss`` – no ``RPING`` acknowledgement was received within the expected window, or a
  read held bytes that are not ``RPING``.
* ``idle_ping_timeout`` – the idle connection is being closed because it reached
  ``ping_failure_threshold`` misses. The ``tunnel_closed`` event that follows carries
  ``idle_ping_timeout`` or ``idle_unexpected_data``.

The dynamic metadata namespace is ``envoy.reverse_tunnel.lifecycle``. The emitted fields are
``event``, ``node_id``, ``cluster_id``, ``tenant_id``, ``worker``, ``initiator_worker_id``,
``initiator_connection_id``, ``fd``, ``socket_state``, and, when relevant, ``handoff_kind`` or
``close_reason``. ``worker`` is the acceptor's own worker thread, while ``initiator_worker_id`` and
``initiator_connection_id`` are the worker and connection identifiers advertised by the initiator in
the handshake (empty when the initiator does not advertise them). Envoy's initiator advertises its
per-connection UUID (``connection_key`` in the initiator's lifecycle logs), so the two sides can be
joined on ``initiator_connection_id`` = ``connection_key`` (along with ``initiator_worker_id`` =
``worker_id``).

**Socket state values** (the ``socket_state`` field):

* ``idle`` – the socket is cached and waiting for a data request.
* ``handed_off`` – the socket has been handed off to an upstream connection pool.
* ``in_use`` – the socket is actively being used for upstream traffic.

**Handoff kind values** (the ``handoff_kind`` field, present only in ``socket_handoff`` events):

* ``pool_to_upstream`` – the socket was handed off from the idle cache to the upstream connection pool.
* ``onboarded`` – the socket was handed off from the idle cache to a reverse connection cluster's
  pool as an idle connection, before any request used it. It appears only for a cluster that
  onboards tunnels. Its later ``tunnel_closed`` event reads
  ``socket_state`` ``in_use``, as for any handed-off socket. It records nothing in the worker's
  ``<stat_prefix>.<worker>.cx_upgrade_time`` histogram, which measures how long a socket waits for
  its first request, and records the time from the handoff to its close in
  ``<stat_prefix>.<worker>.cx_post_upgrade_lifetime``.

**Close reason values** (the ``close_reason`` field, present only in ``tunnel_closed`` events):

* ``idle_peer_close`` – the peer closed the connection while it was idle.
* ``idle_read_error`` – a read error occurred on the idle connection.
* ``idle_ping_write_failure`` – writing an ``RPING`` probe to the idle connection failed.
* ``idle_ping_timeout`` – the idle connection was closed because ``RPING`` probes went unanswered.
* ``idle_unexpected_data`` – the idle connection was closed after missed ``RPING`` probes, at least
  one of which was a read holding bytes that are not ``RPING``. Unanswered probes and such reads
  both count as misses. A read of whole ``RPING`` acknowledgements resets the count unless bytes
  that are not ``RPING`` follow them in the same read, and an acknowledgement split across reads
  completes on the read that brings its last byte. A read with no whole ``RPING`` before such bytes
  leaves an outstanding probe's response timer running, so its timeout can add a second miss. When
  the misses reach ``ping_failure_threshold``, the close reason is ``idle_unexpected_data`` if any of
  them was such a read, and ``idle_ping_timeout`` otherwise.
* ``remote_close`` – the peer closed the connection after handoff.
* ``local_close`` – Envoy closed the connection after handoff.
* ``explicit_close`` – the connection was explicitly closed (e.g., during shutdown).

The same identifiers are also copied into connection filter state under these keys:

* ``envoy.reverse_tunnel.node_id``
* ``envoy.reverse_tunnel.cluster_id``
* ``envoy.reverse_tunnel.tenant_id``
* ``envoy.reverse_tunnel.worker``
* ``envoy.reverse_tunnel.initiator_worker_id`` (only when advertised by the initiator)
* ``envoy.reverse_tunnel.initiator_connection_id`` (only when advertised by the initiator)
* ``envoy.reverse_tunnel.fd``

.. _config_reverse_tunnel_idle_close_stats:

Idle close statistics
~~~~~~~~~~~~~~~~~~~~~

The upstream socket interface counts every idle reverse tunnel it closes, whether or not lifecycle
access logs are configured. The counters are rooted at ``<stat_prefix>.idle_close.``, where
``<stat_prefix>`` is the interface's ``stat_prefix`` and defaults to ``reverse_tunnel_acceptor``.
Each counter is named after the ``close_reason`` that the ``tunnel_closed`` event of the same close
carries. The counters exist from startup at zero and sum every worker. A tunnel that was handed off
to an upstream connection pool counts under none of them, and neither does a tunnel closed at
shutdown. An initiator that restarts or drains closes its idle tunnels, so ``idle_peer_close`` and
``idle_read_error`` also rise during its rollouts.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  idle_peer_close, Counter, Idle tunnels the peer closed.
  idle_read_error, Counter, Idle tunnels closed on a read error.
  idle_ping_write_failure, Counter, Idle tunnels closed because an ``RPING`` write failed.
  idle_ping_timeout, Counter, Idle tunnels closed because ``RPING`` probes went unanswered.
  idle_unexpected_data, Counter, Idle tunnels closed after missed probes that include a read holding bytes that are not ``RPING``.

.. _config_reverse_tunnel_idle_socket_stats:

Idle socket statistics
~~~~~~~~~~~~~~~~~~~~~~

With ``enable_detailed_stats`` set, the upstream socket interface keeps a gauge per worker and cluster,
``<stat_prefix>.<worker>.idle.cluster.<cluster>``, of the cluster's idle tunnels that a request on that
worker can take. A request can only take an idle tunnel of its own worker, so a worker can run out of a
cluster's tunnels while others still hold some, and these gauges show which one.

A request for a cluster reaches a node through the cluster of the node's first tunnel on that worker,
so each of the node's tunnels there counts under that cluster, while the per-worker connection gauge
``<stat_prefix>.<worker>.cluster.<cluster>`` counts each tunnel, idle or in use, under its own cluster.
With tenant isolation, the gauge sums every tenant's idle tunnels for the cluster, though a request
takes only its own tenant's. Tunnels accepted by a ``reverse_tunnel`` filter with
:ref:`skip_detailed_stats
<envoy_v3_api_field_extensions.filters.network.reverse_tunnel.v3.ReverseTunnel.skip_detailed_stats>`
set are not counted, and create no gauge. Otherwise, a worker has no idle gauge for a cluster until a
node's first tunnel there registers under it, and the idle gauge stays at 0 once its tunnels leave.
A tunnel onboarded into a reverse connection cluster's pool leaves the gauge too, though requests
still use it there as a pooled connection.

.. _config_reverse_tunnel_network_filter:

Reverse tunnel network filter
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The ``envoy.filters.network.reverse_tunnel`` network filter implements the reverse tunnel handshake
protocol. It validates incoming connection requests and accepts or rejects them based on the handshake
parameters.

.. yamlinclude:: /_configs/reverse_connection/responder-envoy.yaml
    :path: static_resources.listeners[name=rev_conn_api_listener]

.. _config_reverse_connection_cluster:

Reverse connection cluster
~~~~~~~~~~~~~~~~~~~~~~~~~~

The reverse connection cluster is a special cluster type that routes traffic through established reverse
tunnels rather than creating new outbound connections. When a data request arrives at the upstream Envoy
for a downstream node, the cluster looks up a cached reverse tunnel connection to that node and reuses it.

Each data request must include a ``host_id`` that identifies the target downstream node. This ID can be
specified directly in request headers or computed from them. The cluster extracts the ``host_id`` using
the configured ``host_id_format`` field and uses it to look up the appropriate reverse tunnel connection.

When tenant isolation is enabled (via ``enable_tenant_isolation: true`` in the upstream socket interface
bootstrap extension), the cluster **must** be configured with the ``tenant_id_format`` field. The cluster
automatically constructs tenant-scoped identifiers using the formatted tenant ID and the formatted host ID.

.. important::

   When tenant isolation is enabled in the bootstrap configuration, ``tenant_id_format`` is **required**
   for all reverse connection clusters. Envoy will fail to start if tenant isolation is enabled but
   ``tenant_id_format`` is not configured in any reverse connection cluster. Additionally, the tenant
   identifier must be derivable from the request context (i.e., the formatter must evaluate to a non-empty
   value) at runtime. If the tenant identifier cannot be inferred, host selection will fail and the request
   will not be routed. This ensures strict tenant isolation and prevents requests from being routed without
   proper tenant scoping.

To observe post-handoff upstream connection events such as HTTP/2 keepalive timeout, add the reverse
tunnel lifecycle upstream network filter to the reverse connection cluster:

.. yamlinclude:: /_configs/reverse_connection/responder-envoy.yaml
    :path:
       static_resources.clusters[name=reverse_connection_cluster]
       filters

This filter copies the reverse-tunnel identifiers into the handed-off upstream connection's filter
state and emits exactly one ``http2_keepalive_timeout`` access-log event when the upstream
connection closes locally with ``http2_ping_timeout``. The subsequent ``tunnel_closed`` record
reuses the same close reason.

.. yamlinclude:: /_configs/reverse_connection/responder-envoy.yaml
    :path: static_resources.clusters

The reverse connection cluster configuration includes several key fields:

Load balancing policy
^^^^^^^^^^^^^^^^^^^^^

Must be set to ``CLUSTER_PROVIDED`` to delegate load balancing to the custom cluster implementation.

Host ID format
^^^^^^^^^^^^^^

The ``host_id_format`` field uses Envoy's :ref:`formatter system <config_access_log_format_strings>` to
extract the target downstream node identifier from the request context. Supported formatters include:

* ``%REQ(header-name)%``: Extract value from a request header.
* ``%DYNAMIC_METADATA(namespace:key)%``: Extract value from dynamic metadata.
* ``%FILTER_STATE(key)%``: Extract value from filter state.
* ``%DOWNSTREAM_REMOTE_ADDRESS%``: Use the downstream connection address.
* Plain text and combinations of the above.

See the :ref:`config_reverse_connection_egress_listener` section for an example of processing headers
to set the ``host_id``.

.. _config_reverse_connection_protocol:

Protocol
^^^^^^^^

The reverse connection cluster speaks HTTP/2 or HTTP/1.1, as the ``explicit_http_config`` of its
``envoy.extensions.upstreams.http.v3.HttpProtocolOptions`` selects. A cluster without these options
speaks HTTP/1.1. ``auto_config`` and ``use_downstream_protocol_config`` are not tested with reverse
tunnels. Whatever terminates the tunnel on the initiator must accept the same protocol, such as an
HTTP connection manager with ``codec_type: AUTO``, which detects either from the first bytes unless
TLS on data requests negotiates ALPN, and then speaks HTTP/2 for ``h2`` and HTTP/1.1 otherwise, or a
``tcp_proxy`` to a backend that speaks it.

Each responder worker keeps its own tunnels. Under HTTP/2 a worker multiplexes its data requests to a
node over one of the tunnels it holds to that node. Under HTTP/1.1 each tunnel carries one request at a
time.

Connection reuse
^^^^^^^^^^^^^^^^

A request takes a parked tunnel to its node only when the cluster's connection pool on its worker
has no connection that can carry it. The tunnel then stays in the pool and serves later requests to
that node, and it never returns to the parked tunnels. With tenant isolation the node is scoped by
tenant, so a pooled tunnel serves only requests of its own tenant, as the cluster's
``tenant_id_format`` renders it from the request. Derive the value that format reads from a trusted
source, and overwrite or strip any copy a client sends.

.. _config_reverse_connection_http1:

HTTP/1.1 tunnels
^^^^^^^^^^^^^^^^

To run data requests over HTTP/1.1, set ``http_protocol_options`` on the reverse connection cluster.
The example also sets the short pool ``idle_timeout`` that the keepalive paragraph below asks for:

.. code-block:: yaml

  typed_extension_protocol_options:
    envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
      "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
      common_http_protocol_options:
        idle_timeout: 30s
      explicit_http_config:
        http_protocol_options: {}

**Sizing.** Each tunnel carries one request at a time, so a node serves as many requests in flight
as it has tunnels free on the responder worker that handles the request. A request never takes a
tunnel parked on another worker. Each initiator worker dials its own ``connection_count`` tunnels to
each responder host, as :ref:`Connection count semantics <config_reverse_tunnel_connection_count>`
describes, and the responder places each new tunnel on the worker with the fewest parked or
onboarded tunnels to that node, unless the reverse tunnel filter sets ``skip_rebalancing``. So the
initiator's worker count times ``connection_count`` must be at least the responder's worker count
times the peak number of requests in flight to the node on one responder worker. A reverse tunnel
filter with ``enable_connection_limit`` also caps the tunnels it accepts per node at the upstream
socket interface's ``max_connections_per_node``. That cap applies on each responder worker, and it
is best effort.

Every HTTP/1.1 request in flight holds a connection of the cluster, and so does every idle pooled
tunnel, so the cluster's ``max_connections`` and ``max_requests`` circuit breakers, each 1024 by
default, cap the requests in flight across all nodes of the cluster, and ``max_pending_requests``, also
1024, caps the requests waiting for a connection. Raise ``max_connections`` and ``max_requests`` to at
least the total number of tunnels the cluster can hold. ``upstream_cx_overflow`` counts connection
attempts over ``max_connections``, though a node with no connection still gets one,
``upstream_rq_active_overflow`` counts requests over ``max_requests`` and
``upstream_rq_pending_overflow`` counts requests over ``max_pending_requests``.

**A request that finds no tunnel.** A request that finds no free pooled connection and no parked
tunnel on its worker fails with ``503``. Its connection attempt falls back to a standard socket that
cannot connect, and the connect failure then fails every request waiting in the connection pool.
That includes requests whose tunnel the pool already took but whose connection has not yet reported
connected, so one miss can fail a whole burst. The cluster counts these in
``upstream_cx_connect_fail`` and ``upstream_rq_pending_failure_eject``, and the upstream socket
interface counts ``<stat_prefix>.fallback_no_reverse_socket``. For bursty traffic, add
``connect-failure`` to the route's ``retry_on``, size its ``num_retries``, which defaults to 1, and
its ``retry_back_off`` together to outlast a busy tunnel, and raise the cluster's ``max_retries``
circuit breaker, which allows 3 retries in flight by default, to the size of the burst. A retry
succeeds only if a tunnel frees or arrives on the worker before its retries run out.

**Closing a tunnel.** A response with ``Connection: close`` closes its tunnel, as does a draining
initiator, which adds that header to its responses. By default the initiator dials a replacement at
its next maintenance check, every ``maintain_interval`` of its downstream socket interface, which
defaults to 10 seconds. With ``enable_drain_with_goaway`` on the initiator's drain-aware HTTP
connection manager, a draining tunnel dials its replacement when its drain decision fires instead, as
the last paragraph of this section describes. With the
``envoy.reloadable_features.reverse_tunnel_listener_drain`` guard, a draining listener stops dialing,
as :ref:`Listener draining <config_reverse_tunnel_listener_drain>` describes, so its draining tunnels
get no replacement.

**Keepalive.** A parked tunnel keeps receiving ``RPING`` whatever the cluster's protocol. Once a
request takes the tunnel, nothing at the HTTP layer checks it end to end, since HTTP/1.1 has no
ping, and a pooled tunnel that dies without a close shows only when a request on it fails. Set a
short :ref:`idle_timeout <envoy_v3_api_field_config.core.v3.HttpProtocolOptions.idle_timeout>` in
the ``common_http_protocol_options`` shown above, so an idle pooled tunnel closes and the initiator
replaces it with one that ``RPING`` checks. It defaults to one hour. The replacement comes only at
the initiator's next maintenance check, and a pooled tunnel never returns to the parked tunnels, so
a node whose tunnels all closed this way has none until then, up to ``maintain_interval`` plus 15
percent jitter, and its requests fail with ``503``. Pair a short ``idle_timeout`` with a shorter
``maintain_interval`` and with more tunnels than the peak number of requests in flight per responder
worker, or accept that gap. Keep this ``idle_timeout`` below the ``idle_timeout`` of the initiator's
HTTP connection manager, which also defaults to one hour, so the responder closes an idle tunnel
before the initiator does. That timeout also closes a parked tunnel, since ``RPING`` does not reset
it, and the initiator redials it at its next maintenance check.

A request on a dead pooled tunnel that sees no reset waits for the route timeout, so set a
``per_try_timeout`` on the route's retry policy. To retry a request that a dead pooled tunnel resets,
add ``reset`` to the route's ``retry_on``, but only for requests that are safe to send twice.

**Drain signaling is HTTP/2 only.** ``GOAWAY``, the drain ``METADATA`` frame and its delays have no
HTTP/1.1 form, and ``ReverseTunnelUpstreamCodecOptions`` on the cluster and
``/reverse_tunnel/drain_clusters`` do nothing for an HTTP/1.1 tunnel. On the initiator, a
drain-aware HTTP connection manager with ``enable_drain_with_goaway`` still dials a replacement when
an HTTP/1.1 tunnel drains, and the draining tunnel closes after a later response, which carries
``Connection: close``. With ``--drain-strategy immediate`` the drain decision fires at once, so the
replacement comes at once and ``Connection: close`` goes on the next response. With the default
gradual strategy the drain-aware HTTP connection manager checks its drain decision again every 100
ms, so the replacement usually comes early in the drain window, within tens of seconds for the
default ``--drain-time-s`` of 600. With ``envoy.reloadable_features.use_connection_event_drain`` at
its default of true, the HTTP connection manager's own decision puts ``Connection: close`` on a
random response within the first half of that window, and a draining tunnel that carries no response
in that time closes in the last part of a long enough drain window, when the HTTP connection manager
drains it on its own. A parked tunnel that never carried a request has no codec yet, so this path
dials no replacement for it while the listener-drain guard is off.

Observing reachable nodes
^^^^^^^^^^^^^^^^^^^^^^^^^^

Because the cluster materializes an Envoy host for a downstream node only when the first data request for
that node arrives, the :ref:`/clusters <operations_admin_interface_clusters>` admin endpoint would
otherwise not list nodes that are connected but have not yet received traffic. To make the live inventory
discoverable, the cluster additionally reports every currently-reachable node on ``/clusters`` as a
read-only entry, so a client can see what is reachable over reverse tunnels before sending any request.

Each reported node appears as a host whose hostname encodes its ``tenant``, ``cluster`` and ``node``
identifiers as ``tenant:cluster:node`` (the tenant segment is omitted when tenant isolation is
disabled), together with an ``rt_connection_count`` gauge giving the number of established tunnels to
that node. The same hostname is used once the node materializes as a real load-balanced host. These
entries are informational only: they are not load-balanced hosts and do not affect
routing. The list is eventually consistent and is derived from the upstream socket interface's per-node
connection gauges, so it requires ``enable_detailed_stats`` to be set on the upstream socket interface
bootstrap extension. Tunnels accepted by a ``reverse_tunnel`` filter with :ref:`skip_detailed_stats
<envoy_v3_api_field_extensions.filters.network.reverse_tunnel.v3.ReverseTunnel.skip_detailed_stats>` set are not counted, so a node whose tunnels all arrive through such a filter is not
listed. A node drops off the list once its connection count reaches zero.

.. _config_reverse_connection_egress_listener:

Egress listener for data traffic
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

An egress listener on the upstream Envoy accepts data requests and routes them to the reverse connection
cluster. This listener typically includes header processing logic to extract or compute the ``host_id``
that identifies the target downstream node for each request.

.. yamlinclude:: /_configs/reverse_connection/responder-envoy.yaml
    :path: static_resources.listeners[name=egress_listener]

The example above demonstrates using a :ref:`Lua filter <config_http_filters_lua>` to implement flexible
header-based routing logic. This is one of several approaches for computing the ``host_id`` from request
context; alternatives include using other HTTP filters, the ``host_id_format`` field with direct header
mapping, or custom filter implementations. The Lua filter checks request headers in priority order and
sets the ``x-computed-host-id`` header, which the reverse connection cluster uses to look up the appropriate
tunnel connection.

For deployments that enable :ref:`tenant isolation <config_network_filters_reverse_tunnel>`, the repository
includes a companion configuration
:download:`responder-envoy-tenant-isolation.yaml </_configs/reverse_connection/responder-envoy-tenant-isolation.yaml>`.
That variant configures the reverse connection cluster with both ``host_id_format`` and ``tenant_id_format``.

The header priority order is:

#. **x-node-id header**: Highest priority—targets a specific downstream node.
#. **x-cluster-id header**: Fallback—targets a cluster, allowing load balancing across nodes.
#. **None found**: Logs an error and fails cluster matching.

**Example request flows:**

#. **Request with node ID** (highest priority):

   .. code-block:: http

      GET /downstream_service HTTP/1.1
      x-node-id: example-node

   The filter sets ``host_id = "example-node"`` and routes to that specific node.

#. **Request with cluster ID** (fallback):

   .. code-block:: http

      GET /downstream_service HTTP/1.1
      x-cluster-id: example-cluster

   The filter sets ``host_id = "example-cluster"`` and routes to any node in that cluster.

#. **Request with tenant + node IDs** (tenant isolation enabled):

   .. code-block:: http

      GET /downstream_service HTTP/1.1
      x-tenant-id: tenant-a
      x-node-id: example-node

   The cluster uses ``tenant_id_format: "%REQ(x-tenant-id)%"`` and ``host_id_format: "%REQ(x-node-id)%"``
   to automatically construct ``host_id = "tenant-a:example-node"`` internally, ensuring the correct
   tunnel socket is reused while keeping tenants isolated.

   .. note::

      If tenant isolation is enabled and ``tenant_id_format`` is configured, but the tenant ID cannot
      be inferred from the request (e.g., the ``x-tenant-id`` header is missing or the formatter
      evaluates to empty), host selection will fail and the request will not be routed.

.. _config_reverse_tunnel_listener_drain:

Listener draining
-----------------

The runtime guard ``envoy.reloadable_features.reverse_tunnel_listener_drain`` enables the behavior
below and defaults to false. Existing deployments retain their listener-drain and node-selection
behavior until they enable it; ``enable_drain_with_goaway`` alone does not opt into these changes.

When a reverse listener begins draining, the initiator stops pending handshakes and replacement dials
before notifying accepted tunnels. This stop is independent of ``enable_drain_with_goaway`` and is
permanent for that listener. An admin drain with ``skip_exit`` keeps the listener running but does not
resume tunnel initiation. Disabling the guard does not restart a listener that has already stopped
dialing; a full listener replacement is required to initiate tunnels again.
If draining began while the guard was disabled, enabling it stops initiation on the next maintenance,
accept or replacement check. Pending handshakes cannot be accepted into the draining listener after
that check.

With the drain-aware HCM's ``enable_drain_with_goaway`` also enabled, in-place filter-chain updates
request replacement tunnels while leaving existing unused tunnels open until HCM's normal drain
closure. This preserves the grace period for requests while replacement handshakes complete. Admin
listener drains close unused tunnels without replacements. Full listener replacement and hot restart
retain unused tunnels' existing drain grace for the successor; this does not wait indefinitely for
successor readiness. A first request before idle closure is handled by the HTTP codec and follows
its normal GOAWAY sequence. With the guard enabled, the HCM drain decision also respects the listener
direction when ``envoy.reloadable_features.use_connection_event_drain=false``, including
``INBOUND`` listeners during ``drain_listeners?inboundonly``. The default connection-event mode already
respects that scope.

The configured reverse connection count targets the current pool, not the total number of open
tunnels. Repeated in-place updates can overlap multiple draining generations: a count of two can
temporarily leave four old tunnels and two replacements open after two updates. Each old generation
retains its own drain deadline. Further updates can add more overlap until HCM closes the unused
tunnels or the old filter chains are removed. A responder's configured connection limit counts the
still-open draining tunnels too, so it can reject replacements while those tunnels remain open.

With ``enable_drain_with_goaway``, an established tunnel also requests a replacement on any local
drain, including connection rotation, in-place updates and admin drains, unless its listener has
stopped initiation. This applies with either value of the listener-drain guard; enabling the
guard makes whole-listener draining stop initiation as described above. For HTTP/1.1 tunnels see
:ref:`HTTP/1.1 tunnels <config_reverse_connection_http1>`.

Responder exclusion additionally requires ``enable_drain_with_goaway`` in the reverse connection
cluster's ``ReverseTunnelUpstreamCodecOptions``. After receiving GOAWAY or sending the final GOAWAY
during ``/reverse_tunnel/drain_clusters``, a tunnel remains available to existing streams but is no
longer eligible for new streams. An initiator with no eligible tunnels is skipped
during node selection. If the requested node or cluster has only draining tunnels, requests fail
with HTTP 503 and response flag ``UH`` (no healthy upstream), instead of ``UF`` from the previous
fallback connection failure. This local response does not trigger ``connect-failure`` retries that
could retry the previous connection failure. The counter
``cluster.<name>.upstream_rq_all_tunnels_draining`` records these requests instead of
``fallback_no_reverse_socket``. Drain METADATA received from an initiator only notifies the reporter
and does not exclude the tunnel. Responder admin drain sends METADATA to request a replacement before
its final GOAWAY; this requires ``allow_metadata`` on both the responder cluster and initiator HCM.

Regardless of the guard, listener teardown cleans up pending and queued tunnel gauges, emits
``connection_closed`` access logs for queued tunnels, and logs the stop at info level.

.. _config_reverse_tunnel_access_logging:

Access logging
--------------

Both the initiator and responder bootstrap extensions support access logging for reverse tunnel
lifecycle events. Access logs are emitted at key connection lifecycle points, providing visibility
into tunnel establishment, handshake outcomes, and connection teardown.

Initiator access logging
~~~~~~~~~~~~~~~~~~~~~~~~

The initiator (downstream) Envoy can be configured to log reverse tunnel lifecycle events by adding
an ``access_log`` field to the downstream socket interface bootstrap extension:

.. yamlinclude:: /_configs/reverse_connection/initiator-envoy.yaml
    :path: bootstrap_extensions

Any :ref:`access log <arch_overview_access_logs>` type supported by Envoy (file, stdout, gRPC, etc.)
can be used. The access log configuration follows the same format as access logs in other Envoy
components such as the :ref:`TCP proxy <config_network_filters_tcp_proxy>` and
:ref:`HTTP connection manager <config_http_conn_man>`.

Initiator lifecycle events
^^^^^^^^^^^^^^^^^^^^^^^^^^

The initiator emits access log entries at the following lifecycle points:

.. list-table::
   :header-rows: 1
   :widths: 25 75

   * - Event
     - Description
   * - ``handshake_success``
     - A reverse tunnel handshake completed successfully. The connection is now established
       and available for data requests from the responder.
   * - ``handshake_failure``
     - A reverse tunnel handshake failed. The ``error`` field contains the failure reason
       (e.g., HTTP status error, encode error, connection closed).
   * - ``connection_closed``
     - An established reverse tunnel connection was closed. This triggers re-establishment
       on the next maintenance cycle.

Initiator dynamic metadata fields
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

All initiator access log fields are available under the ``envoy.reverse_tunnel.initiator`` dynamic
metadata namespace and can be referenced using the ``%DYNAMIC_METADATA(envoy.reverse_tunnel.initiator:FIELD)%``
:ref:`format string <config_access_log_format_strings>`.

.. list-table::
   :header-rows: 1
   :widths: 20 15 65

   * - Field
     - Type
     - Description
   * - ``event``
     - string
     - The lifecycle event that triggered this log entry. One of: ``handshake_success``,
       ``handshake_failure``, ``connection_closed``.
   * - ``node_id``
     - string
     - The ``src_node_id`` of this initiator Envoy instance, as configured in the ``rc://``
       listener address.
   * - ``cluster_id``
     - string
     - The ``src_cluster_id`` of this initiator Envoy instance, as configured in the ``rc://``
       listener address.
   * - ``tenant_id``
     - string
     - The ``src_tenant_id`` of this initiator Envoy instance, as configured in the ``rc://``
       listener address. Empty if tenant isolation is not used.
   * - ``upstream_cluster``
     - string
     - The name of the upstream cluster that this reverse tunnel connects to.
   * - ``host_address``
     - string
     - The resolved address of the specific upstream host that this connection targets.
   * - ``connection_key``
     - string
     - A per-connection UUID uniquely identifying this reverse tunnel connection instance. Useful for
       correlating handshake and close events for the same connection, and advertised in the
       handshake so it matches ``initiator_connection_id`` in the acceptor's lifecycle logs as well
       as the ``envoy.reverse_tunnel.initiator_connection_id`` filter state on both the initiator's
       accepted ``rc://`` listener connection and the acceptor.
   * - ``worker_id``
     - string
     - The initiator worker thread that opened this connection, as the worker dispatcher name
       (e.g. ``worker_2``). Distinguishes tunnels originating from different workers.
   * - ``connection_id``
     - string
     - The initiator's numeric Envoy connection ID (``Network::Connection::id()``) for this
       connection (empty if no connection was established). Useful for correlating with Envoy
       debug logs and ``%CONNECTION_ID%``.
   * - ``error``
     - string
     - The error message describing the failure reason. Empty string on non-failure events.
       Populated on ``handshake_failure`` events with the failure reason, e.g.,
       ``HTTP handshake failed with status 401``, ``HTTP handshake encode failed``,
       ``Connection closed``.

In addition to dynamic metadata fields, standard Envoy access log format strings such as
``%START_TIME%``, ``%DURATION%``, and ``%CONNECTION_TERMINATION_DETAILS%`` are also available.

.. _config_reverse_connection_security:

Security considerations
-----------------------

Reverse tunnels should be used with appropriate security measures:

* **Authentication**: Implement proper authentication mechanisms for handshake validation as part of the reverse tunnel handshake protocol.
* **Authorization**: Validate that downstream nodes are authorized to connect to upstream clusters.
* **TLS**: TLS can be configured for each upstream cluster that reverse tunnels are established to.
  The TLS session that sets up the tunnel covers only the handshake, so data requests need their
  own, as :ref:`TLS configuration <config_reverse_tunnel_tls>` describes.
