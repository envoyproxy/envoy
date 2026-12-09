.. _arch_overview_access_logs:

Access logging
==============

An access log has an entry for each request, connection or session that Envoy handles, with what
Envoy knows about it: for example the client, the upstream host, the response code, the bytes sent
and received, and how long it took.

Each access log has:

Where it is configured
    The component whose traffic it logs. A component can have several access logs.
When entries are written
    By default at the end of each stream, connection or session. Entries can also be written at the
    start, and periodically.
Filters
    Which entries are written.
A sink
    Where entries are written to, such as a file, or a logging service.
A format
    What each entry has in it, and how it is laid out. See :ref:`config_access_log_format`.

See the :ref:`access log configuration <config_access_log>` for how to configure them.

Where access logs are configured
--------------------------------

:ref:`HTTP connection manager <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.access_log>`
    An entry for each HTTP request (stream).
:ref:`Router <envoy_v3_api_field_extensions.filters.http.router.v3.Router.upstream_log>`
    An entry for each request to an upstream, so for each retry and each hedged request.
:ref:`Listener <envoy_v3_api_field_config.listener.v3.Listener.access_log>`
    An entry for each downstream connection, whatever the filters of the listener. These are
    independent of the logs of the filters.
:ref:`TCP proxy <envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.access_log>`
    An entry for each proxied TCP connection.
:ref:`UDP proxy <envoy_v3_api_field_extensions.filters.udp.udp_proxy.v3.UdpProxyConfig.access_log>`
    An entry for each UDP session. Its
    :ref:`proxy_access_log <envoy_v3_api_field_extensions.filters.udp.udp_proxy.v3.UdpProxyConfig.proxy_access_log>`
    has an entry for the proxy as a whole, written when it is removed.
:ref:`Cluster manager <envoy_v3_api_field_config.bootstrap.v3.ClusterManager.async_client_upstream_log>`
    An entry for each request to an upstream from Envoy's own HTTP and Envoy gRPC async clients,
    such as those of ``ext_authz`` and ``ext_proc``. Only the file, stdout and stderr sinks can be
    used.
Other components
    The :ref:`Thrift proxy <envoy_v3_api_field_extensions.filters.network.thrift_proxy.v3.ThriftProxy.access_log>`,
    :ref:`generic proxy <envoy_v3_api_field_extensions.filters.network.generic_proxy.v3.GenericProxy.access_log>`,
    :ref:`DNS filter <envoy_v3_api_field_extensions.filters.udp.dns_filter.v3.DnsFilterConfig.access_log>`,
    :ref:`dynamic modules network filter <envoy_v3_api_field_extensions.filters.network.dynamic_modules.v3.DynamicModuleNetworkFilter.access_log>`,
    the reverse tunnel socket interfaces
    (:ref:`downstream <envoy_v3_api_field_extensions.bootstrap.reverse_tunnel.downstream_socket_interface.v3.DownstreamReverseConnectionSocketInterface.access_log>`
    and :ref:`upstream <envoy_v3_api_field_extensions.bootstrap.reverse_tunnel.upstream_socket_interface.v3.UpstreamReverseConnectionSocketInterface.access_log>`)
    and the :ref:`admin server <envoy_v3_api_field_config.bootstrap.v3.Admin.access_log>` have
    their own access logs.

.. _arch_overview_access_log_start:

.. _arch_overview_access_log_periodic:

When entries are written
------------------------

By default, an entry is written at the end of each HTTP stream, TCP connection or UDP session.

Some components can also write an entry when the stream, connection or session starts, when it
connects upstream, or periodically while it lasts:

.. list-table::
  :header-rows: 1
  :widths: 20 40 40

  * - Component
    - At the start or on connect
    - Periodically
  * - HTTP connection manager
    - * :ref:`flush_access_log_on_new_request <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.HcmAccessLogOptions.flush_access_log_on_new_request>`:
        when a request arrives, before the filters run, so before the upstream host is known
      * :ref:`flush_log_on_tunnel_successfully_established <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.HcmAccessLogOptions.flush_log_on_tunnel_successfully_established>`:
        when an upgrade or ``CONNECT`` tunnel is established, with the response code
    - :ref:`access_log_flush_interval <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.HcmAccessLogOptions.access_log_flush_interval>`:
      from when the request arrives
  * - Router
    - :ref:`flush_upstream_log_on_upstream_stream <envoy_v3_api_field_extensions.filters.http.router.v3.Router.UpstreamAccessLogOptions.flush_upstream_log_on_upstream_stream>`:
      when each attempt is given an upstream stream, on a new or an already open connection
    - :ref:`upstream_log_flush_interval <envoy_v3_api_field_extensions.filters.http.router.v3.Router.UpstreamAccessLogOptions.upstream_log_flush_interval>`:
      from when each attempt starts
  * - TCP proxy
    - * :ref:`flush_access_log_on_start <envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.TcpAccessLogOptions.flush_access_log_on_start>`:
        when the connection is accepted, before connecting upstream
      * :ref:`flush_access_log_on_connected <envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.TcpAccessLogOptions.flush_access_log_on_connected>`:
        when the upstream connection is established
    - :ref:`access_log_flush_interval <envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.TcpAccessLogOptions.access_log_flush_interval>`:
      from when the connection is received
  * - UDP proxy
    - :ref:`flush_access_log_on_tunnel_connected <envoy_v3_api_field_extensions.filters.udp.udp_proxy.v3.UdpProxyConfig.UdpAccessLogOptions.flush_access_log_on_tunnel_connected>`:
      when the upstream tunnel is established, when tunneling UDP over HTTP
    - :ref:`access_log_flush_interval <envoy_v3_api_field_extensions.filters.udp.udp_proxy.v3.UdpProxyConfig.UdpAccessLogOptions.access_log_flush_interval>`:
      from when the session starts

The first periodic entry is written one interval after the start, whether or not an upstream
connection has been made. Start and periodic entries are independent of each other.

The :ref:`log type <config_access_log_format_access_log_type>` of each entry says which kind it is,
and the :ref:`log type filter <envoy_v3_api_msg_config.accesslog.v3.LogTypeFilter>` can select
them.

.. _arch_overview_access_log_filters:

Access log filters
------------------

Filters decide which entries are written to a log. Envoy has built-in
:ref:`filters <envoy_v3_api_msg_config.accesslog.v3.AccessLogFilter>`, which can be combined with
``and_filter`` and ``or_filter``, on:

* the response: status code, gRPC status, response flags
* the request: headers, duration, whether tracing was forced (``x-envoy-force-trace``), whether it is
  a health check
* metadata, a runtime fraction (for sampling), and the log type

:ref:`Extension filters <envoy_v3_api_field_config.accesslog.v3.AccessLogFilter.extension_filter>`
add others, such as :ref:`CEL expressions <envoy_v3_api_msg_extensions.access_loggers.filters.cel.v3.ExpressionFilter>`
and :ref:`rate limiting <envoy_v3_api_msg_extensions.access_loggers.filters.process_ratelimit.v3.ProcessRateLimitFilter>`.

.. _arch_overview_access_logs_sinks:

Access logging sinks
--------------------

:ref:`File <envoy_v3_api_msg_extensions.access_loggers.file.v3.FileAccessLog>`
    Writes to a file. Writes are flushed asynchronously, so they never block the network threads.
:ref:`Stdout <envoy_v3_api_msg_extensions.access_loggers.stream.v3.StdoutAccessLog>` and :ref:`stderr <envoy_v3_api_msg_extensions.access_loggers.stream.v3.StderrAccessLog>`
    Write to the standard output or error of the process, on all platforms. As with the file sink,
    writes are flushed asynchronously.
gRPC access log service (ALS)
    Sends entries to a gRPC service, for
    :ref:`HTTP <envoy_v3_api_msg_extensions.access_loggers.grpc.v3.HttpGrpcAccessLogConfig>` or
    :ref:`TCP <envoy_v3_api_msg_extensions.access_loggers.grpc.v3.TcpGrpcAccessLogConfig>`.
:ref:`OpenTelemetry <envoy_v3_api_msg_extensions.access_loggers.open_telemetry.v3.OpenTelemetryAccessLogConfig>`
    Sends entries to an OpenTelemetry collector, as OpenTelemetry log records.
:ref:`Fluentd <envoy_v3_api_msg_extensions.access_loggers.fluentd.v3.FluentdAccessLogConfig>`
    Sends entries over TCP, as
    `Forward Mode events <https://github.com/fluent/fluentd/wiki/Forward-Protocol-Specification-v1#forward-mode>`_
    of the `Fluentd Forward Protocol <https://github.com/fluent/fluentd/wiki/Forward-Protocol-Specification-v1>`_.
    An event may have several entries, depending on the flush interval.
:ref:`Stats <envoy_v3_api_msg_extensions.access_loggers.stats.v3.Config>`
    Records stats from each entry, rather than writing it.
:ref:`Wasm <envoy_v3_api_msg_extensions.access_loggers.wasm.v3.WasmAccessLog>` and :ref:`dynamic modules <config_access_log_dynamic_modules>`
    Pass each entry to your own code.

The file, stdout and stderr sinks write entries in a :ref:`format <config_access_log_format>`.
Fluentd and OpenTelemetry use the same command operators in their own fields (the Fluentd
``record``, and the OpenTelemetry ``body`` and ``attributes``).
