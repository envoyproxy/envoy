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
  each one, so the total for a cluster is ``number_of_resolved_endpoints * connection_count``. For
  example, a cluster that resolves to 2 endpoints (such as a ``STRICT_DNS`` cluster or a headless
  ``Service`` with 2 replicas) with ``connection_count: 4`` establishes 8 connections in total, 4 to
  each endpoint, not 4 shared across the cluster. Size your socket budget accordingly.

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

.. code-block:: yaml

  name: multi_cluster_listener
  address:
    socket_address:
      address: "rc://node-1:downstream-cluster:tenant-a@cluster-a:2"
      port_value: 0
  additional_addresses:
  - address:
      socket_address:
        address: "rc://node-1:downstream-cluster:tenant-a@cluster-b:3"
        port_value: 0
  filter_chains:
  - filters:
    - name: envoy.filters.network.tcp_proxy
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.filters.network.tcp_proxy.v3.TcpProxy
        stat_prefix: tcp
        cluster: dynamic_cluster

This configuration establishes:

* 2 connections to each resolved endpoint of ``cluster-a``
* 3 connections to each resolved endpoint of ``cluster-b``

(per :ref:`Connection count semantics <config_reverse_tunnel_connection_count>`).

TLS configuration
~~~~~~~~~~~~~~~~~

For secure reverse tunnel establishment, configure a TLS transport socket on the upstream cluster.
The example below shows mutual TLS (mTLS) configuration with certificate pinning:

.. code-block:: yaml

  name: upstream-cluster
  type: STRICT_DNS
  connect_timeout: 30s
  transport_socket:
    name: envoy.transport_sockets.tls
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.transport_sockets.tls.v3.UpstreamTlsContext
      common_tls_context:
        tls_certificates:
        - certificate_chain:
            filename: "/etc/ssl/certs/client-cert.pem"
          private_key:
            filename: "/etc/ssl/private/client-key.pem"
        validation_context:
          filename: "/etc/ssl/certs/ca-cert.pem"
          verify_certificate_spki:
          - "NdQcW/8B5PcygH/5tnDNXeA2WS/2JzV3K1PKz7xQlKo="
        alpn_protocols: ["h2", "http/1.1"]
      sni: upstream-envoy.example.com

This configuration provides mutual TLS authentication between the initiator and responder Envoys.
The client certificate authenticates the initiator, while the server certificate and SPKI pinning
authenticate the responder. The ALPN configuration negotiates HTTP/2, which is required for reverse
tunnel operation.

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
* ``idle_ping_ack`` – the peer acknowledged the ``RPING``.
* ``idle_ping_miss`` – no ``RPING`` acknowledgement was received within the expected window, or a
  read of five bytes was not ``RPING``.
* ``idle_ping_timeout`` – the idle connection is being closed because it reached
  ``ping_failure_threshold`` misses. The ``tunnel_closed`` event that follows carries
  ``idle_ping_timeout`` or ``idle_unexpected_data``.

The dynamic metadata namespace is ``envoy.reverse_tunnel.lifecycle``. The emitted fields are
``event``, ``node_id``, ``cluster_id``, ``tenant_id``, ``worker``, ``initiator_worker_id``,
``initiator_connection_id``, ``fd``, ``socket_state``, and, when relevant, ``handoff_kind`` or
``close_reason``. ``worker`` is the acceptor's own worker thread, while ``initiator_worker_id`` and
``initiator_connection_id`` are the worker and connection identifiers advertised by the initiator in
the handshake (empty when the initiator does not advertise them).

**Socket state values** (the ``socket_state`` field):

* ``idle`` – the socket is cached and waiting for a data request.
* ``handed_off`` – the socket has been handed off to an upstream connection pool.
* ``in_use`` – the socket is actively being used for upstream traffic.

**Handoff kind values** (the ``handoff_kind`` field, present only in ``socket_handoff`` events):

* ``pool_to_upstream`` – the socket was handed off from the idle cache to the upstream connection pool.
* ``onboarded`` – the socket was handed off from the idle cache to a reverse connection cluster's
  pool as an idle connection by :ref:`onboarding <config_reverse_tunnel_onboarding>`, before any
  request used it. It appears only for a cluster that onboards tunnels. Its later
  ``tunnel_closed`` event reads ``socket_state`` ``in_use``, as for any handed-off socket. It
  records no ``cx_upgrade_time``,
  which measures how long a socket waits for its first request, and records
  ``cx_post_upgrade_lifetime`` from the hand-off to its close.

**Close reason values** (the ``close_reason`` field, present only in ``tunnel_closed`` events):

* ``idle_peer_close`` – the peer closed the connection while it was idle.
* ``idle_read_error`` – a read error occurred on the idle connection.
* ``idle_ping_write_failure`` – writing an ``RPING`` probe to the idle connection failed.
* ``idle_ping_timeout`` – the idle connection was closed because ``RPING`` probes went unanswered.
* ``idle_unexpected_data`` – the idle connection was closed after missed ``RPING`` probes, at least
  one of which was a read of five bytes that was not ``RPING``. Unanswered probes and such reads
  both count as misses, and an answered ``RPING`` resets the count. A read that is not ``RPING``
  leaves an outstanding probe's response timer running, so its timeout can add a second miss. When
  the misses reach ``ping_failure_threshold``, the close reason is ``idle_unexpected_data`` if any of
  them was such a read, and ``idle_ping_timeout`` otherwise. A read shorter than five bytes is
  dropped, so an ``RPING`` echo split across reads can leave later reads misaligned and close a
  healthy peer's tunnel under this reason too.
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
  idle_unexpected_data, Counter, Idle tunnels closed after missed probes that include a five-byte read that was not ``RPING``.

.. _config_reverse_tunnel_onboarding:

Onboarding
~~~~~~~~~~

.. attention::

   Onboarding is work in progress and is not covered by the threat model.

A parked tunnel is checked only by ``RPING``, which the responder writes and the initiator echoes
below its HTTP codec. The initiator has no check of its own inside the tunnel until a request
arrives. A reverse tunnel listener that sets
:ref:`onboarding <envoy_v3_api_field_extensions.filters.network.reverse_tunnel.v3.ReverseTunnel.onboarding>`
instead moves each tunnel into the named reverse connection cluster's HTTP/2 connection pool at the
first ``RPING`` echo that answers an ``RPING`` the responder wrote. From then on the tunnel is an idle
HTTP/2 connection: the cluster's ``connection_keepalive`` sends HTTP/2 ``PING`` from the responder,
the initiator's HTTP connection manager keepalive sends it from the initiator, and ``RPING`` never
runs on that tunnel again. Both checks cross every hop between the ends, as ``RPING`` does.

.. code-block:: yaml

   - name: envoy.filters.network.reverse_tunnel
     typed_config:
       "@type": type.googleapis.com/envoy.extensions.filters.network.reverse_tunnel.v3.ReverseTunnel
       ping_interval: 10s
       validation:
         node_id_format: "%DOWNSTREAM_PEER_URI_SAN%"
       onboarding:
         responder_cluster: reverse_connection_cluster
         min_idle_per_worker: 1
         enabled:
           default_value: true
           runtime_key: reverse_tunnel.onboarding.enabled

The named cluster must be a static reverse connection cluster that sets
:ref:`onboarding <envoy_v3_api_field_extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig.onboarding>`,
which requires explicit HTTP/2, a ``connection_keepalive`` with an ``interval``, an ``idle_timeout``
of ``0s`` and default-priority ``max_connections`` limits for the cluster and per host:

.. code-block:: yaml

   name: reverse_connection_cluster
   lb_policy: CLUSTER_PROVIDED
   circuit_breakers:
     thresholds:
     - priority: DEFAULT
       max_connections: 10000
     per_host_thresholds:
     - priority: DEFAULT
       max_connections: 2
   cluster_type:
     name: envoy.clusters.reverse_connection
     typed_config:
       "@type": type.googleapis.com/envoy.extensions.clusters.reverse_connection.v3.ReverseConnectionClusterConfig
       host_id_format: "%REQ(x-computed-host-id)%"
       onboarding: true
   typed_extension_protocol_options:
     envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
       "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
       common_http_protocol_options:
         idle_timeout: 0s
       explicit_http_config:
         http2_protocol_options:
           connection_keepalive:
             interval: 4s
             interval_jitter: {value: 10}
             timeout: 12s

**When a tunnel onboards.** An echo that arrives while the responder waits for the answer to its
own ``RPING`` comes from the connection the initiator's listener accepted, so the next bytes the
responder writes reach that connection, on a plaintext or a TLS data phase. A tunnel onboards in
the same call that handles such an echo, if ``enabled`` holds, if back-off holds nothing for it and
if its node keeps at least ``min_idle_per_worker`` other parked tunnels on the same worker. An
``RPING`` outside a deadline window, such as a late echo after a miss or one the initiator sends
on its own, resets the miss count as before, counts ``unsolicited_rping`` and never onboards. The
responder counts the ``RPING`` messages it wrote that no echo has answered yet, and a tunnel
onboards only at an answered echo that leaves none of them in flight, so no echo of an earlier
``RPING`` can arrive on the pooled connection. While the round trip outlasts the ``RPING``
interval, some ``RPING`` is always in flight and the tunnel stays parked. A tunnel the cluster
refuses, for example at its circuit breakers, stays parked with ``RPING`` and tries again at its
next answered echo. Onboarding logs ``socket_handoff`` with a ``handoff_kind`` of ``onboarded``.

**Every initiator must serve HTTP/2.** Onboarding is HTTP/2 only, and every initiator that connects
to an onboarding listener must serve HTTP/2 on its tunnels. An initiator that does not answers no
HTTP/2 ``PING``, so the cluster's keepalive closes the tunnel and onboarding counts it in
``onboarding_failed``. A raw TCP initiator whose ``tcp_proxy`` carries the tunnel would forward the
HTTP/2 preface onboarding sends to its local service, so keep raw TCP initiators off onboarding
listeners. A listener filter on the initiator side that peeks at a tunnel's first bytes, such as
``tls_inspector``, always sees ``RPING`` first, since a tunnel is parked before it onboards.

**Detection budget.** The cluster's ``connection_keepalive`` finds a silent onboarded tunnel within
its ``interval``, the interval's jitter and its ``timeout``. Set the cluster's ``idle_timeout`` to
``0s``, since an onboarded tunnel carries no request until one arrives. The initiator HTTP
connection manager's ``http2_protocol_options.connection_keepalive`` gives the initiator its own
check, and its ``common_http_protocol_options.idle_timeout``, an hour by default, closes an idle
onboarded tunnel unless it is set to ``0s``. A ``PING`` can wait behind the responder's own data on
a busy tunnel, so a short ``timeout`` can close a tunnel whose send queue holds more than it, while
a long one finds a silent tunnel later. The pool's connection sends its first frames with its first
keepalive ``PING`` or the first request, so the initiator's own keepalive starts then.

An onboarded tunnel costs more than a parked one. On one worker, with a 10 s ``ping_interval``
parked against a 4 s cluster keepalive with 10 percent jitter and a 12 s timeout and a 10 s
initiator keepalive with a 15 s timeout, a benchmark of the tunnel's own state measured, as built,
``responder_bytes_per_tunnel`` of about 33.1 KB and ``initiator_bytes_per_tunnel`` of about 32.6 KB
per onboarded tunnel against about 2.3 KB and 4.8 KB parked, ``responder_wakeups_per_tunnel_s`` and
``initiator_wakeups_per_tunnel_s`` of 0.56 and 0.41 against 0.18 and 0.09, and about seven times
the ``cpu_us_per_tunnel_s``. Each end then uses about 0.3 to 0.4 KB less once the two ends have
exchanged their HTTP/2 settings. The pool, the cluster's host and the initiator's connection
manager add to the onboarded figures. A shorter keepalive interval finds a silent tunnel sooner and costs
proportionally more wakeups.

**Parked tunnels.** Onboarding fills only the cluster's default pool for the node. A request uses
that pool only when it keys it: at the default route priority, with no upstream socket options,
and with no transport socket options, that is no SNI, SAN or ALPN override and no hashable filter
state. A request that keys any other pool needs a parked tunnel,
so each node keeps ``min_idle_per_worker`` tunnels parked on each worker, one by default. The floor
is per worker: a node needs more tunnels than the floor on a worker before any of them onboards
there. Set it to ``0`` only when every request keys the default pool. A request whose pool misses
on a node with onboarded tunnels counts ``fallback_onboarded_node``. An onboarded tunnel keeps its
place in the per-worker count that rebalancing reads until it closes, so a redial still lands on
the worker short of tunnels for that node. Requests routed by cluster identifier prefer a node with
parked or onboarded tunnels on the worker. A verified node can claim any cluster identifier, so bind
``validation.cluster_id_format`` too when requests are routed by cluster identifier. The floor counts
the node's parked tunnels on the worker that are not draining and carry any onboarding config, not
those a listener without onboarding accepted.

**Connection limits.** With ``enable_connection_limit``, ``max_connections_per_node`` must exceed
``min_idle_per_worker``, and onboarded tunnels count against it. Onboarding creates at most the
cluster's default-priority ``max_connections`` hosts in total, one budget that every tenant and
node shares, so the nodes of one tenant can use all of it, after which every other node's tunnels
stay parked with ``RPING`` and count ``onboarding_refused``. A cluster with
``enable_drain_with_goaway`` needs room in that limit for each draining tunnel's replacement.

**Who may onboard.** An onboarded tunnel becomes a connection to the host its node identifier
names, so the identifier must be bound to a verified source. The listener fails to load unless
``validation.node_id_format``, or ``validation.tenant_id_format`` under tenant isolation, is
exactly one ``%DYNAMIC_METADATA(...)%`` or ``%FILTER_STATE(...)%`` operator, or exactly
``%DOWNSTREAM_PEER_URI_SAN%``, ``%DOWNSTREAM_PEER_DNS_SAN%`` or ``%DOWNSTREAM_PEER_SUBJECT%``, with
no length suffix and nothing else. When any of the node, tenant or cluster formats contains
``peer`` in any case, as a ``%DOWNSTREAM_PEER_...%`` operator, a ``%CEL(...)%`` peer attribute or
a ``%COALESCE(...)%`` over a peer operator does, a handshake whose connection did not validate the
peer certificate is rejected with ``403``. Dynamic metadata and filter state
count as verified only when a filter or hop that verified the peer sets them, as
``jwt_validator`` does for its claims; it publishes no claims for a missing or failed token, so a
binding on them fails closed. PROXY protocol TLVs are controlled by the peer unless
only a trusted hop can connect to the listener. When only the tenant is bound, any node identifier
of that tenant can be claimed, as for a parked tunnel.

**Back-off.** An onboarded tunnel that closes within the cluster keepalive's ``interval``, its
jitter, its ``timeout`` and one second of onboarding counts ``onboarding_failed``, and its node
backs off on every worker for one ``ping_interval`` with its jitter, ten seconds for a redial and
that window, so a node with a single tunnel backs off too. When only the tenant is bound, the whole
tenant backs off. The back-off table holds at most 4096 entries, and a full table refuses onboarding
to every node it does not hold and counts ``onboarding_backoff_overflow``; those tunnels stay
parked with ``RPING``.

**Configuration updates.** One onboarding listener per cluster is supported. Listeners are not
told apart: of the live onboarding configs for a cluster, the newest one that has accepted a tunnel
onboards, the others' parked tunnels stay on ``RPING`` and count ``onboarding_stale``, and each
change of that choice at an accepted tunnel counts ``onboarding_superseded``, with a warning logged
once. With two listeners on one cluster the newer one onboards once it accepts a tunnel, whichever
accepts first. Two filter chains of one listener that onboard into the same cluster fail to load
when they are built in one listener build. An in-place update that adds a second such chain beside
a kept one loads, and the two behave as two listeners do, the newer chain onboarding once it
accepts a tunnel. An onboarding filter chain delivered by filter chain discovery, an onboarding
filter config delivered after its listener initialized, and ``onboarding`` together with
``custom_handshake`` fail to load.

Each tunnel carries its listener's onboarding config. When an updated config for the same
cluster, from an update of the listener or from a listener moved to another port, accepts a
tunnel, tunnels parked under the old config stop onboarding with no wait on its drain and
keep ``RPING`` until they redial. A tunnel the old version accepts late changes nothing. An update
the listener rejects, or one that never warms, changes nothing. When the elected config's filter
config is destroyed, the newest remaining config that has accepted a tunnel onboards again. An
in-place update that keeps the onboarding filter chain unchanged and changes another chain leaves
the kept chain onboarding.

**Rollback.** ``enabled`` is required, and its ``runtime_key`` must be outside
``envoy.reloadable_features.`` and ``envoy.restart_features.``. Setting the runtime key false stops
new onboarding at once, and an answered echo while it is off counts ``onboarding_disabled``. Each
onboarding config reads its own key, so for an immediate stop set false every runtime key that the
listener's onboarding configs in use name, the draining versions' too. Unsetting ``onboarding``,
removing the filter or its filter chain, or removing the listener stops onboarding when the old
filter config is destroyed at the end of its drain; until then its parked tunnels can still
onboard, so set the runtime keys false first for an immediate stop. Tunnels already onboarded stay
in the pool, checked by HTTP/2 ``PING``, until they close. A listener identity on the network
filter factory context is what would let an update that unsets ``onboarding`` stop it at once.

.. _config_reverse_tunnel_onboarding_stats:

Onboarding statistics
^^^^^^^^^^^^^^^^^^^^^

The upstream socket interface counts onboarding under ``<stat_prefix>.``, summed across workers.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  onboarded, Counter, Tunnels moved into their cluster's pool.
  onboarding_refused, Counter, "Answered echoes on a tunnel whose cluster refused it, or whose node backs off."
  onboarding_failed, Counter, Onboarded tunnels that closed within the failure window.
  onboarding_backoff_overflow, Counter, "Onboardings refused, or failures not held, because the back-off table was full."
  onboarding_reserved, Counter, Answered echoes on a tunnel that the per-worker floor keeps parked.
  onboarding_stale, Counter, "Answered echoes on a tunnel whose onboarding config is not the one elected for its cluster, or whose filter config is gone."
  onboarding_disabled, Counter, Answered echoes on a tunnel while the ``enabled`` runtime flag is off.
  onboarding_superseded, Counter, "Accepted tunnels that changed the onboarding config elected for their cluster."
  unsolicited_rping, Counter, "RPING reads on a parked tunnel that answer no outstanding RPING."
  fallback_onboarded_node, Counter, Pool misses for a node that has onboarded tunnels on the worker.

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

Protocol
^^^^^^^^

Only HTTP/2 is supported for reverse connections. This is required to support multiplexing multiple
data requests over a single TCP connection.

Connection reuse
^^^^^^^^^^^^^^^^

Once a connection is established to a specific downstream node, it is cached and reused for all subsequent
requests to that node. Each data request is multiplexed as a new HTTP/2 stream on the existing connection,
avoiding the overhead of establishing new connections.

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
bootstrap extension. A node drops off the list once its connection count reaches zero.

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

With ``enable_drain_with_goaway``, an established HTTP/2 tunnel also requests a replacement on any
local drain, including connection rotation, in-place updates and admin drains, unless its listener
has stopped initiation. This applies with either value of the listener-drain guard; enabling the
guard makes whole-listener draining stop initiation as described above.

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
     - A unique identifier for this specific reverse tunnel connection instance. Useful for
       correlating handshake and close events for the same connection.
   * - ``worker_id``
     - string
     - The initiator worker thread that opened this connection, as the worker dispatcher name
       (e.g. ``worker_2``). Distinguishes tunnels originating from different workers.
   * - ``connection_id``
     - string
     - The initiator's per-connection identifier for this connection. Combined with ``worker_id``,
       distinguishes individual tunnels from the same initiator instance.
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
