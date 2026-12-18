.. _config_http_filters_grpc_stats:

gRPC Statistics
===============

* gRPC :ref:`architecture overview <arch_overview_grpc>`
* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.filters.http.grpc_stats.v3.FilterConfig``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.http.grpc_stats.v3.FilterConfig>`
* This filter can be enabled to emit a :ref:`filter state object
  <envoy_v3_api_msg_extensions.filters.http.grpc_stats.v3.FilterObject>`
* The filter state object textual representation is ``request_message_count,response_message_count``.

This filter enables telemetry of gRPC calls. It counts the number of successful
and failed calls, optionally grouping them by the gRPC method name.
Additionally, the filter detects message boundaries in streaming gRPC calls and
emits the message counts for both uni-directional and bi-directional calls.

See more info on the wire format in `gRPC over HTTP/2 <https://github.com/grpc/grpc/blob/master/doc/PROTOCOL-HTTP2.md>`_.

Note by default, the router filter will emit translated HTTP status code stats (from the cluster namespace) for gRPC requests that generate some types
of local responses (e.g. upstream timeout). If only incrementing gRPC specific metrics is preferred, this behavior can be avoided by setting
the field :ref:`suppress_grpc_request_failure_code_stats <envoy_v3_api_field_extensions.filters.http.router.v3.Router.suppress_grpc_request_failure_code_stats>`
within the router filter itself.

The filter emits statistics in the *cluster.<route target cluster>.grpc.* namespace. Depending on the
configuration, the stats may be prefixed with ``<grpc service>.<grpc method>.``; the stats in the table below
are shown in this form. See the documentation for
:ref:`individual_method_stats_allowlist <envoy_v3_api_field_extensions.filters.http.grpc_stats.v3.FilterConfig.individual_method_stats_allowlist>`
and :ref:`stats_for_all_methods <envoy_v3_api_field_extensions.filters.http.grpc_stats.v3.FilterConfig.stats_for_all_methods>`.

To enable *upstream_rq_time* (v3 API only) see :ref:`enable_upstream_stats <envoy_v3_api_field_extensions.filters.http.grpc_stats.v3.FilterConfig.enable_upstream_stats>`.

Upstream HTTP filter
--------------------

The gRPC statistics filter can also be configured as an upstream HTTP filter on a cluster. This is
useful for collecting statistics for mirrored requests, which do not pass through the downstream
HTTP filter chain. Configure the filter on the mirror target cluster to emit statistics under that
cluster's ``cluster.<name>.grpc.`` namespace. The upstream filter chain must end with
``envoy.filters.http.upstream_codec``.

For example, add the following protocol options to an HTTP/2 mirror target cluster.
A request mirroring policy must be configured separately to send mirrored requests
to this cluster.

.. code-block:: yaml

  typed_extension_protocol_options:
    envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
      "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
      explicit_http_config:
        http2_protocol_options: {}
      http_filters:
      - name: envoy.filters.http.grpc_stats
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.grpc_stats.v3.FilterConfig
          stats_for_all_methods: true
      - name: envoy.filters.http.upstream_codec
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.upstream_codec.v3.UpstreamCodec

This example enables per-method statistics with ``stats_for_all_methods: true``,
which should only be used with trusted clients. Omit this option to collect
aggregate statistics, or configure ``individual_method_stats_allowlist`` to limit
per-method statistics to selected services and methods.

Connect RPC
-----------

In addition to supporting gRPC, this filter also transparently supports telemetry for RPC calls using the `Connect protocol <https://connectrpc.com>`_.

Connect calls will be counted in the same stats as equivalent gRPC calls.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  <grpc service>.<grpc method>.success, Counter, Total successful service/method calls
  <grpc service>.<grpc method>.failure, Counter, Total failed service/method calls
  <grpc service>.<grpc method>.total, Counter, Total service/method calls
  <grpc service>.<grpc method>.request_message_count, Counter, Total request message count for service/method calls
  <grpc service>.<grpc method>.response_message_count, Counter, Total response message count for service/method calls
  <grpc service>.<grpc method>.upstream_rq_time, Histogram, Request time milliseconds
