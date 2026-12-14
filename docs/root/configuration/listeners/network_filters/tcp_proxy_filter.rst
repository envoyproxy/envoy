.. _config_network_filters_tcp_proxy:

TCP proxy
=========

* TCP proxy :ref:`architecture overview <arch_overview_tcp_proxy>`
* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.filters.network.tcp_proxy.v3.TcpProxy``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.network.tcp_proxy.v3.TcpProxy>`

.. _config_network_filters_tcp_proxy_dynamic_cluster:

Dynamic cluster selection
-------------------------

The upstream cluster used by the TCP proxy filter can be dynamically set by
other network filters on a per-connection basis by setting a per-connection
state object under the key ``envoy.tcp_proxy.cluster``. See the
implementation for the details.

.. _config_network_filters_tcp_proxy_subset_lb:

Routing to a subset of hosts
----------------------------

TCP proxy can be configured to route to a subset of hosts within an upstream cluster.

To define metadata that a suitable upstream host must match, use one of the following fields:

#. Use :ref:`TcpProxy.metadata_match<envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.metadata_match>`
   to define required metadata for a single upstream cluster.
#. Use :ref:`ClusterWeight.metadata_match<envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.WeightedCluster.ClusterWeight.metadata_match>`
   to define required metadata for a weighted upstream cluster.
#. Use combination of :ref:`TcpProxy.metadata_match<envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.metadata_match>`
   and :ref:`ClusterWeight.metadata_match<envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.WeightedCluster.ClusterWeight.metadata_match>`
   to define required metadata for a weighted upstream cluster (metadata from the latter will be merged on top of the former).

In addition, dynamic metadata can be set by earlier network filters on the ``StreamInfo``. Setting the dynamic metadata
must happen before ``onNewConnection()`` is called on the ``TcpProxy`` filter to affect load balancing.

.. _config_network_filters_tcp_proxy_receive_before_connect:

Delayed upstream connection establishment
------------------------------------------

By default, the TCP proxy filter establishes the upstream connection immediately when a downstream connection is accepted.
However, in some scenarios it is beneficial to delay upstream connection establishment until certain conditions are met,
such as:

* Inspecting initial downstream data. For example, extracting SNI from TLS ``ClientHello``.
* Waiting for the downstream TLS handshake to complete to access client certificate information.
* Using the negotiated TLS parameters for routing decisions.

There are two ways to configure delayed upstream connection establishment:

Explicit configuration
^^^^^^^^^^^^^^^^^^^^^^

The preferred method is to use :ref:`upstream_connect_mode
<envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.upstream_connect_mode>`
and :ref:`max_early_data_bytes
<envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.max_early_data_bytes>`
configuration fields. These provide explicit control over when the upstream connection is established
and how early data is buffered.

**Upstream Connection Modes:**

* ``IMMEDIATE`` (Default): Establish the upstream connection immediately when the downstream connection is accepted.
  This provides the lowest latency and is the default behavior for backward compatibility.
* ``ON_DOWNSTREAM_DATA``: Wait for initial data from the downstream connection before establishing the upstream
  connection. This allows preceding filters to inspect the initial data before the upstream connection is established.
  This mode **requires** ``max_early_data_bytes`` to be set.
  If the downstream half-closes without sending any data, the connection is closed immediately, without connecting upstream.
  The close reason is ``tcp_proxy_downstream_closed_without_data``, and the connection is counted in ``downstream_cx_closed_without_data``.
* ``ON_DOWNSTREAM_TLS_HANDSHAKE``: Wait for the downstream TLS handshake to complete before establishing the upstream
  connection. This allows access to the full TLS connection information, including client certificates and negotiated
  parameters. This mode is only effective when the downstream connection uses TLS. For non-TLS connections, it behaves
  the same as ``IMMEDIATE``.

**Early Data Buffering:**

The ``max_early_data_bytes`` field controls whether the filter chain can read downstream data before the upstream
connection is established (``receive_before_connect`` mode). When set, downstream data is buffered up to the specified
limit and forwarded once the upstream connection is ready. When the buffer exceeds this limit, the downstream connection
is read-disabled to prevent excessive memory usage.

This field is **independent** of ``upstream_connect_mode``. You can enable early data buffering with any connection mode:

* ``IMMEDIATE`` with early data buffering: Connect immediately but still buffer early data for filter inspection
* ``ON_DOWNSTREAM_TLS_HANDSHAKE`` with early data buffering: Wait for TLS handshake while buffering data
* ``ON_DOWNSTREAM_DATA``: Must have early data buffering enabled (validated at config load time)

Example configuration:

.. code-block:: yaml

  name: envoy.filters.network.tcp_proxy
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.network.tcp_proxy.v3.TcpProxy
    stat_prefix: tcp
    cluster: upstream_cluster
    upstream_connect_mode: ON_DOWNSTREAM_DATA
    max_early_data_bytes: 8192

.. attention::

  The ``ON_DOWNSTREAM_DATA`` mode is not suitable for server-first protocols where the server sends the initial
  greeting (e.g., SMTP, MySQL, POP3). For such protocols, use ``IMMEDIATE`` mode.

Delay Route Selection
^^^^^^^^^^^^^^^^^^^^^

The ``envoy.reloadable_features.tcp_proxy_delay_route_selection`` runtime guard controls whether we delay the
route selection until the filter needs to establish the upstream connection. When unset, the filter will select a
route on new connection.

The moment the selection occurs depends on the connection mode:

* ``IMMEDIATE`` with route selection delay: It has no effect. Route selection still happens on a new connection
* ``ON_DOWNSTREAM_DATA`` with route selection delay: Route selection will happen when the filter first receives
  data from downstream
* ``ON_DOWNSTREAM_TLS_HANDSHAKE`` with route selection delay: Route selection will happen when the downstream TLS
  handshake completes

This will also delay updates to any statistics that are dependent on route selection (e.g. ``downstream_cx_no_route``).

Filter state configuration
^^^^^^^^^^^^^^^^^^^^^^^^^^

The legacy method using filter state is still supported for backward compatibility but is not recommended for new
deployments. This can be done by setting the ``StreamInfo`` filter state object for the key
``envoy.tcp_proxy.receive_before_connect`` to ``true``. Setting this filter state must happen in the
``initializeReadFilterCallbacks()`` callback of the network filter so that it is done before the TCP proxy filter
is initialized.

When the ``envoy.tcp_proxy.receive_before_connect`` filter state is set, the TCP proxy filter receives data before
the upstream connection has been established. In such a case, the TCP proxy filter buffers data it receives before
the upstream connection has been established and flushes it once the upstream connection is established. Filters can
also delay the upstream connection setup by returning ``StopIteration`` from their ``onNewConnection`` and ``onData``
callbacks. On receiving early data, the TCP proxy will read disable the connection until the upstream connection is
established. This is to protect the early buffer from overflowing.

.. note::

  When using the explicit configuration method (``max_early_data_bytes``), the filter state approach
  is ignored. The two methods are mutually exclusive, with the explicit configuration taking precedence.

.. _config_network_filters_tcp_proxy_proxy_protocol_tlvs:

PROXY Protocol TLV Configuration
--------------------------------

The TCP proxy filter supports adding custom TLVs (Type-Length-Value extensions) to upstream
``PROXY`` protocol headers when used with the
:ref:`upstream proxy protocol transport socket <extension_envoy.transport_sockets.upstream_proxy_protocol>`.

Static and Dynamic TLVs
^^^^^^^^^^^^^^^^^^^^^^^

TLVs can be configured using :ref:`proxy_protocol_tlvs
<envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.proxy_protocol_tlvs>`.
Each TLV entry specifies a type (0x00-0xFF) and either a static value or a dynamic value using
:ref:`substitution format strings <config_access_log_format>`.

Example configuration with static and dynamic TLVs:

.. code-block:: yaml

  name: envoy.filters.network.tcp_proxy
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.network.tcp_proxy.v3.TcpProxy
    stat_prefix: tcp
    cluster: upstream_cluster
    proxy_protocol_tlvs:
      - type: 0xE0
        value: "static_value"
      - type: 0xE1
        format_string:
          text_format_source:
            inline_string: "%DYNAMIC_METADATA(envoy.some_filter:some_key)%"

Merging TLVs with Existing PROXY Protocol State
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

When PROXY protocol state already exists (e.g., parsed by a
:ref:`proxy protocol listener filter <config_listener_filters_proxy_protocol>`), the
``proxy_protocol_tlvs`` configured in the TCP proxy filter are ignored by default.

To control how configured TLVs interact with existing state, use
:ref:`proxy_protocol_tlv_merge_policy
<envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.proxy_protocol_tlv_merge_policy>`.
See :ref:`ProxyProtocolTlvMergePolicy
<envoy_v3_api_enum_extensions.filters.network.tcp_proxy.v3.ProxyProtocolTlvMergePolicy>`
for available options.

.. note::

  To ensure the specified TLVs are allowed in the upstream ``PROXY`` protocol header, you must also
  configure ``pass_all_tlvs: true`` or add the TLV types to ``pass_through_tlvs`` in the
  :ref:`ProxyProtocolUpstreamTransport
  <envoy_v3_api_msg_extensions.transport_sockets.proxy_protocol.v3.ProxyProtocolUpstreamTransport>`
  configuration.

.. _config_network_filters_tcp_proxy_tunneling_over_http:

Tunneling TCP over HTTP
-----------------------

The TCP proxy filter can be used to tunnel raw TCP over HTTP ``CONNECT`` or HTTP ``POST`` requests. Refer to :ref:`HTTP upgrades <tunneling-tcp-over-http>` for more information.

TCP tunneling configuration can be used by setting :ref:`Tunneling Config <envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.tunneling_config>`

Additionally, if tunneling was enabled for a TCP session by configuration, it can be dynamically disabled per connection,
by setting a per-connection filter state object under the key ``envoy.tcp_proxy.disable_tunneling``. Refer to the implementation for more details.

Draining before propagating an upstream reset
---------------------------------------------

By default, an upstream TCP reset closes the downstream connection immediately and can discard
buffered response data. On Linux, set
:ref:`upstream_reset_drain_timeout
<envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.upstream_reset_drain_timeout>`
to give the proxy time to flush that data and wait for TCP acknowledgments before resetting the
downstream connection. The timeout starts when the proxy detects the upstream reset. During the
drain, the proxy discards new downstream input. If the timeout expires, the proxy resets the
downstream connection even if some data remains pending. The connection and its buffered data
can remain allocated for up to the configured timeout. A configured buffer high watermark
timeout can end the drain sooner while a buffer remains above its high watermark.

This option requires a Linux downstream TCP socket whose send queue Envoy can inspect.
When the send queue is unavailable, as with downstream ``io_uring`` sockets or sockets with
I/O delegated to a dynamic module, Envoy keeps any graceful close already in progress and
resets other connections immediately. The option applies to direct upstream TCP connections,
including connections that opt out of HTTP tunneling through
``envoy.tcp_proxy.disable_tunneling``. Reset draining waits for bytes held by downstream write
filters only when ``envoy.reloadable_features.connection_close_through_filter_manager`` is enabled.
That runtime flag is disabled by default.
The drain can track transport socket output only while the corresponding bytes remain in Envoy's
write buffer or the kernel's TCP send queue. An expired drain reports ``reset_drain_timeout`` as
the downstream local close reason.

.. _config_network_filters_tcp_proxy_stats:

Statistics
----------

The TCP proxy filter emits both its own downstream statistics,
:ref:`access logs <config_access_log>` for upstream and downstream connections,
as well as many of the
:ref:`cluster upstream statistics <config_cluster_manager_cluster_stats>` where applicable.
The downstream statistics are rooted at *tcp.<stat_prefix>.* with the following statistics:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  downstream_cx_total, Counter, Total number of connections handled by the filter
  downstream_cx_no_route, Counter, Number of connections for which no matching route was found or the cluster for the route was not found
  downstream_cx_drain_close, Counter, Total number of connections closed due to drain close
  downstream_cx_reset_drain_active, Gauge, Number of downstream connections draining after an upstream TCP reset
  downstream_cx_reset_drain_timeout, Counter, Number of downstream reset drains whose deadline expired
  downstream_cx_closed_without_data, Counter, "Total number of connections closed because the downstream half-closed without sending any data in ``ON_DOWNSTREAM_DATA`` mode before any upstream connection was attempted"
  downstream_cx_overload_close, Counter, Total number of connections closed due to overload manager load shedding
  downstream_cx_tx_bytes_total, Counter, Total bytes written to the downstream connection
  downstream_cx_tx_bytes_buffered, Gauge, Total bytes currently buffered to the downstream connection
  downstream_cx_rx_bytes_total, Counter, Total bytes read from the downstream connection
  downstream_cx_rx_bytes_buffered, Gauge, Total bytes currently buffered from the downstream connection
  downstream_flow_control_paused_reading_total, Counter, Total number of times flow control paused reading from downstream
  downstream_flow_control_resumed_reading_total, Counter, Total number of times flow control resumed reading from downstream
  early_data_received_count_total, Counter, Total number of connections where tcp proxy received data before upstream connection establishment is complete
  idle_timeout, Counter, Total number of connections closed due to idle timeout
  max_downstream_connection_duration, Counter, Total number of connections closed due to max_downstream_connection_duration timeout
  on_demand_cluster_attempt, Counter, Total number of connections that requested on demand cluster
  on_demand_cluster_missing, Counter, Total number of connections closed due to on demand cluster is missing
  on_demand_cluster_success, Counter, Total number of connections that requested and received on demand cluster
  on_demand_cluster_timeout, Counter, Total number of connections closed due to on demand cluster lookup timeout
  upstream_flush_total, Counter, Total number of connections that continued to flush upstream data after the downstream connection was closed
  upstream_flush_active, Gauge, Total connections currently continuing to flush upstream data after the downstream connection was closed
  route_delayed_total, Counter, Total number of route selections that were delayed until the filter needs to establish the downstream connection
