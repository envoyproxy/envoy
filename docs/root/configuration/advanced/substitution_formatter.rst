.. _config_advanced_substitution_formatter:

Substitution formatter
======================

A substitution format is text with *command operators*, such as ``%RESPONSE_CODE%``, which Envoy
replaces with values from the request, connection or session that it is handling.

.. The substitution formatter was first used for access logging, so many labels on this page
   contain "access_log". They are kept, for the links to them.

Where it is used
----------------

:ref:`Access logs <config_access_log_format>`
    What each entry has in it.
:ref:`Header values <envoy_v3_api_field_config.core.v3.HeaderValue.value>`
    Such as in ``request_headers_to_add`` and ``response_headers_to_add``.
:ref:`Local replies <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.LocalReplyConfig.body_format>`
    The bodies of responses that Envoy sends itself.
:ref:`Tracing tags <envoy_v3_api_field_type.tracing.v3.CustomTag.value>`
    The values of custom tags.
Other fields
    Such as filter state values and PROXY protocol TLVs. Their docs say so.

Where a field takes a
:ref:`SubstitutionFormatString <envoy_v3_api_msg_config.core.v3.SubstitutionFormatString>`, its
:ref:`formatters <envoy_v3_api_field_config.core.v3.SubstitutionFormatString.formatters>` can add
:ref:`operators from extensions <config_advanced_substitution_extensions>`.

.. _config_advanced_substitution_syntax:

Syntax
------

An operator is one of:

.. code-block:: none

  %COMMAND%
  %COMMAND(ARGUMENT)%
  %COMMAND:LENGTH%
  %COMMAND(ARGUMENT):LENGTH%

``COMMAND``
    Upper case letters, digits and ``_``. An unknown command is a configuration error.
``ARGUMENT``
    Required, optional or not allowed, as each operator says. It ends at the first ``)`` that is
    followed by ``%`` or ``:LENGTH%``, so it can contain other ``)`` characters, such as in
    ``%CEL(request.url_path.contains('v1beta3'))%``.
``LENGTH``
    The most characters to write. Longer values are cut short. Only operators shown with ``:Z``
    take it, with or without an argument: ``%PATH:10%`` is valid.

``%%`` writes a ``%``.

Values
------

What an operator gives depends on what Envoy is handling: an HTTP request, a TCP connection or a
UDP session (or a Thrift request). Each operator says which it applies to, where that is not all
of them.

Where an operator does not apply, or has no value, it writes ``-``, or ``0`` where its description
says so. Header values and tracing tags write nothing instead.

Some operators give a value even when there is nothing to give, so these rules do not apply to
them: ``CONNECTION_ID`` and ``UPSTREAM_CONNECTION_ID`` give ``0``, ``RESPONSE_FLAGS`` gives ``-``,
and ``LOCAL_REPLY_BODY`` gives an empty string.

Values are strings, except in JSON, where an operator is the whole value of a key. There, an
operator with no value writes ``null``, and operators that give numbers, booleans, objects or
lists keep their types, as their descriptions say. So ``"%DURATION%"`` gives a number, but
``"%DURATION%.0"`` gives a string. See :ref:`format dictionaries
<config_access_log_format_dictionaries>`.

These are the defaults. With :ref:`omit_empty_values
<envoy_v3_api_field_config.core.v3.SubstitutionFormatString.omit_empty_values>`, an operator with
no value writes nothing instead of ``-``, and in JSON, a key whose whole value has no value is left
out.

.. _config_advanced_substitution_operators:

Command operators
-----------------

Time
^^^^

.. _config_access_log_format_start_time:

``%START_TIME%``
  When the request, connection or session started, in UTC, with milliseconds:

  HTTP and Thrift
    The start of the request.
  TCP
    The start of the downstream connection.
  UDP
    The start of the session.

  Takes an optional `format string <https://en.cppreference.com/w/cpp/io/manip/put_time>`_, which
  can also use:

  ``%s``
    Seconds since the epoch.
  ``%f``, ``%1f`` to ``%9f``
    Fractions of a second, with that many digits (9 by default): ``%3f`` for milliseconds, ``%6f``
    for microseconds, ``%9f`` for nanoseconds.

  For example:

  .. code-block:: none

    %START_TIME(%Y/%m/%dT%H:%M:%S%z)%
    %START_TIME(%s)%
    # Seconds, with milliseconds, such as 1527590590.528
    %START_TIME(%s.%3f)%
    %START_TIME(%s.%6f)%
    %START_TIME(%s.%9f)%

  A string in JSON.

.. _config_access_log_format_start_time_local:

``%START_TIME_LOCAL%``
  As :ref:`START_TIME <config_access_log_format_start_time>`, in the local time zone.

.. _config_access_log_format_emit_time:

``%EMIT_TIME%``
  When the entry is written, with milliseconds. Takes the same format strings as
  :ref:`START_TIME <config_access_log_format_start_time>`.

.. _config_access_log_format_emit_time_local:

``%EMIT_TIME_LOCAL%``
  As :ref:`EMIT_TIME <config_access_log_format_emit_time>`, in the local time zone.

Durations
^^^^^^^^^

All are numbers in JSON.

.. _config_access_log_format_duration:

``%DURATION%``
  Milliseconds:

  HTTP and Thrift
    From the start of the request to the last byte of the response sent.
  TCP
    The length of the downstream connection.
  UDP
    The length of the session.

``%REQUEST_DURATION%``
  Milliseconds from the start of the request to the last byte of it received from the downstream.

  HTTP only.

``%REQUEST_TX_DURATION%``
  Milliseconds from the start of the request to the last byte of it sent upstream.

  HTTP only.

``%RESPONSE_DURATION%``
  Milliseconds from the start of the request to the first byte of the response received from the
  upstream.

  HTTP only.

``%RESPONSE_TX_DURATION%``
  Milliseconds from the first byte of the response received from the upstream to the last byte
  sent downstream.

  HTTP only.

``%ROUNDTRIP_DURATION%``
  Milliseconds from the start of the request to the final acknowledgement from the downstream.

  HTTP/3 only.

``%DOWNSTREAM_HANDSHAKE_DURATION%``
  Milliseconds from the start to the end of the TLS handshake:

  TCP
    From the start of the connection.
  HTTP
    From the start of the request, so it is negative, as the handshake ends before the request
    starts. Use ``%COMMON_DURATION(DS_CX_BEG:DS_HS_END:ms)%`` for the connection's.

``%DOWNSTREAM_CX_RTT%``
  The last round trip time of the downstream connection, in milliseconds, as the transport (such as
  the kernel's TCP stack) measures it.

  HTTP and TCP.

``%UPSTREAM_CONNECTION_POOL_READY_DURATION%``
  Milliseconds from when the upstream request was created to when the connection pool was ready.

  HTTP and TCP.

.. _config_access_log_format_common_duration:

``%COMMON_DURATION(START:END:PRECISION)%``
  The time from ``START`` to ``END``, in ``PRECISION``: ``ms``, ``us`` or ``ns``.

  ``START`` and ``END`` are (case-sensitive):

  ``DS_CX_BEG``, ``DS_CX_END``
    When the downstream connection was accepted, and closed. Unlike the ``US_CX_*`` points, these
    are the start and end of the connection itself, not of making it.
  ``DS_HS_BEG``, ``DS_HS_END``
    The start (when the ``ClientHello`` was received) and end of the downstream TLS handshake.
  ``DS_RX_BEG``, ``DS_RX_HDR_END``, ``DS_RX_END``
    The start of receiving the downstream request, the end of its headers, and its end.
  ``US_CX_BEG``, ``US_CX_END``
    The start and end of making the upstream TCP connection.
  ``US_HS_END``
    The end of the upstream TLS handshake.
  ``US_TX_BEG``, ``US_TX_END``
    The start and end of sending the upstream request.
  ``US_RX_BEG``, ``US_RX_BODY_BEG``, ``US_RX_END``
    The start of receiving the upstream response, the start of its body, and its end.
  ``DS_TX_BEG``, ``DS_TX_END``
    The start and end of sending the downstream response.
  Anything else
    A custom time point, set by a filter with that name.

  For HTTP, all are available. For TCP, only ``DS_CX_*``, ``DS_HS_*`` and ``US_CX_*``. Not for UDP.

  .. note::

    The connection points (``DS_CX_BEG``, ``US_CX_*``, ``US_HS_END``) are the same for each request on
    a connection. ``DS_CX_END`` is only set for requests that are active when the connection closes.

  .. note::

    With independent half-close for HTTP/2 and HTTP/3, a ``*_TX_END`` can be before a ``*_RX_END``,
    when the upstream half-closes before the downstream. Where ``END`` is before ``START``, there is
    no value (``-``, or ``null`` in JSON).

Bytes
^^^^^

All are numbers in JSON. Where there is nothing to count, they give ``0``.

.. _config_access_log_format_bytes_received:

``%BYTES_RECEIVED%``
  HTTP and Thrift
    The bytes of the request body received from the downstream.
  TCP
    The bytes received from the downstream on the connection.
  UDP
    The bytes received from the downstream in the session.

.. _config_access_log_format_bytes_sent:

``%BYTES_SENT%``
  HTTP and Thrift
    The bytes of the response body sent to the downstream, and for WebSocket connections, the
    response headers.
  TCP
    The bytes sent to the downstream on the connection.
  UDP
    The bytes sent to the downstream in the session.

  The bytes sent and received are independent, so can be very different: for example a large
  upload with a small response.

``%REQUEST_HEADERS_BYTES%``, ``%RESPONSE_HEADERS_BYTES%``, ``%RESPONSE_TRAILERS_BYTES%``
  The uncompressed bytes of the request headers, response headers, or response trailers.

  HTTP only; elsewhere ``0``.

``%DOWNSTREAM_WIRE_BYTES_SENT%``, ``%DOWNSTREAM_WIRE_BYTES_RECEIVED%``
  The bytes sent to, or received from, the downstream, on the wire:

  HTTP
    By the stream. For pipelined HTTP/1.1 requests, the bytes received include those of the
    requests after this one in the pipeline.
  TCP
    By the TCP proxy.
  UDP
    ``0``.

``%DOWNSTREAM_HEADER_BYTES_SENT%``, ``%DOWNSTREAM_HEADER_BYTES_RECEIVED%``
  The header bytes sent to, or received from, the downstream, by the stream.

  HTTP only; elsewhere ``0``.

``%DOWNSTREAM_DECOMPRESSED_HEADER_BYTES_SENT%``, ``%DOWNSTREAM_DECOMPRESSED_HEADER_BYTES_RECEIVED%``
  As ``DOWNSTREAM_HEADER_BYTES_*``, decompressed.

  HTTP only; elsewhere ``0``.

``%UPSTREAM_WIRE_BYTES_SENT%``, ``%UPSTREAM_WIRE_BYTES_RECEIVED%``
  The bytes sent to, or received from, the upstream:

  HTTP
    By the stream.
  TCP
    By the TCP proxy.
  UDP
    By the stream, when tunneling over HTTP.

``%UPSTREAM_HEADER_BYTES_SENT%``, ``%UPSTREAM_HEADER_BYTES_RECEIVED%``
  The header bytes sent to, or received from, the upstream:

  HTTP
    By the stream.
  TCP and UDP
    When tunneling over HTTP.

``%UPSTREAM_DECOMPRESSED_HEADER_BYTES_SENT%``, ``%UPSTREAM_DECOMPRESSED_HEADER_BYTES_RECEIVED%``
  As ``UPSTREAM_HEADER_BYTES_*``, decompressed.

  HTTP only; elsewhere ``0``.

``%BYTES_RETRANSMITTED%``, ``%PACKETS_RETRANSMITTED%``
  The body bytes, or packets, that were retransmitted.

  HTTP/3 only; elsewhere ``0``.

Request and response
^^^^^^^^^^^^^^^^^^^^

``%PROTOCOL%``, ``%UPSTREAM_PROTOCOL%``
  The downstream, or upstream, protocol: ``HTTP/1.0``, ``HTTP/1.1``, ``HTTP/2`` or ``HTTP/3``.

  HTTP only.

``%RESPONSE_CODE%``
  The HTTP response code. ``0`` if no response was started, which usually means that the client
  disconnected, and for TCP and UDP.

  For ``100-continue``, the code of the final response: ``200`` if a ``100`` is followed by a
  ``200``, but ``100`` if the connection was then closed.

  A number in JSON.

.. _config_access_log_format_response_code_details:

``%RESPONSE_CODE_DETAILS(X)%``
  Why the response has its code, and what set it: the upstream or Envoy. Spaces are replaced with
  ``_``, unless ``X`` is ``ALLOW_WHITESPACES``.

  HTTP only.

.. _config_access_log_format_response_flags:

``%RESPONSE_FLAGS%``, ``%RESPONSE_FLAGS_LONG%``
  More about the response or connection, if anything, with the short or long names below. For
  TCP, the response codes in the descriptions do not apply.

  HTTP and TCP:

  .. csv-table::
    :header: Long name, Short name, Description
    :widths: 1, 1, 3

    ``NoHealthyUpstream``, ``UH``, "No healthy upstream hosts in the upstream cluster, with a ``503`` response code."
    ``UpstreamConnectionFailure``, ``UF``, "Upstream connection failure, with a ``503`` response code."
    ``UpstreamOverflow``, ``UO``, "Upstream overflow (:ref:`circuit breaking <arch_overview_circuit_break>`), with a ``503`` response code."
    ``NoRouteFound``, ``NR``, "No :ref:`route configured <arch_overview_http_routing>` for the request, with a ``404`` response code; or no matching filter chain for a downstream connection."
    ``UpstreamRetryLimitExceeded``, ``URX``, "The :ref:`upstream retry limit (HTTP) <envoy_v3_api_field_config.route.v3.RetryPolicy.num_retries>` or :ref:`maximum connect attempts (TCP) <envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.max_connect_attempts>` was reached."
    ``NoClusterFound``, ``NC``, "Upstream cluster not found."
    ``DurationTimeout``, ``DT``, "The request or connection exceeded :ref:`max_connection_duration <envoy_v3_api_field_config.core.v3.HttpProtocolOptions.max_connection_duration>` or :ref:`max_downstream_connection_duration <envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.max_downstream_connection_duration>`."

  HTTP only:

  .. csv-table::
    :header: Long name, Short name, Description
    :widths: 1, 1, 3

    ``DownstreamConnectionTermination``, ``DC``, "Downstream connection termination."
    ``FailedLocalHealthCheck``, ``LH``, "The local service failed its :ref:`health check <arch_overview_health_checking>`, with a ``503`` response code."
    ``UpstreamRequestTimeout``, ``UT``, "Upstream request timeout, with a ``504`` response code."
    ``LocalReset``, ``LR``, "Connection local reset, with a ``503`` response code."
    ``UpstreamRemoteReset``, ``UR``, "Upstream remote reset, with a ``503`` response code."
    ``UpstreamConnectionTermination``, ``UC``, "Upstream connection termination, with a ``503`` response code."
    ``DelayInjected``, ``DI``, "The request was delayed by :ref:`fault injection <config_http_filters_fault_injection>`."
    ``FaultInjected``, ``FI``, "The request was aborted with a response code from :ref:`fault injection <config_http_filters_fault_injection>`."
    ``RateLimited``, ``RL``, "The request was rate limited locally by the :ref:`HTTP rate limit filter <config_http_filters_rate_limit>`, with a ``429`` response code."
    ``UnauthorizedExternalService``, ``UAEX``, "The request was denied by the external authorization service."
    ``RateLimitServiceError``, ``RLSE``, "The request was rejected because of an error in the rate limit service."
    ``InvalidEnvoyRequestHeaders``, ``IH``, "The request set an invalid value for a :ref:`strictly checked header <envoy_v3_api_field_extensions.filters.http.router.v3.Router.strict_check_headers>`, with a ``400`` response code."
    ``StreamIdleTimeout``, ``SI``, "Stream idle timeout, with a ``408`` or ``504`` response code."
    ``DownstreamProtocolError``, ``DPE``, "The downstream request had an HTTP protocol error."
    ``UpstreamProtocolError``, ``UPE``, "The upstream response had an HTTP protocol error."
    ``UpstreamMaxStreamDurationReached``, ``UMSDR``, "The upstream request reached its maximum stream duration."
    ``ResponseFromCacheFilter``, ``RFCF``, "The response was served from an Envoy cache filter."
    ``NoFilterConfigFound``, ``NFCF``, "The request was ended because a filter's configuration was not received in time."
    ``OverloadManagerTerminated``, ``OM``, "The overload manager ended the request."
    ``DnsResolutionFailed``, ``DF``, "The request was ended because DNS resolution failed."
    ``DropOverload``, ``DO``, "The request was dropped by :ref:`drop_overloads <envoy_v3_api_field_config.endpoint.v3.ClusterLoadAssignment.Policy.drop_overloads>`, with a ``503`` response code."
    ``DownstreamRemoteReset``, ``DR``, "The response details are ``http2.remote_reset`` or ``http2.remote_refuse``."
    ``UnconditionalDropOverload``, ``UDO``, "The request was dropped because :ref:`drop_overloads <envoy_v3_api_field_config.endpoint.v3.ClusterLoadAssignment.Policy.drop_overloads>` is ``100%``, with a ``503`` response code."

``%GRPC_STATUS(X)%``
  The `gRPC status <https://github.com/googleapis/googleapis/blob/master/google/rpc/code.proto>`_,
  as ``X``: ``CAMEL_STRING`` (the default, such as ``InvalidArgument``), ``SNAKE_STRING`` (such as
  ``INVALID_ARGUMENT``) or ``NUMBER`` (such as ``3``).

``%GRPC_STATUS_NUMBER%``
  The gRPC status, as a number.

``%LOCAL_REPLY_BODY%``
  The body of a response that Envoy sent itself.

``%CUSTOM_FLAGS%``
  Flags set by filters, separated by commas, for logging their own events.

Headers, path and query
^^^^^^^^^^^^^^^^^^^^^^^

All are HTTP only.

.. _config_access_log_format_req:

``%REQUEST_HEADER(X?Y):Z%``, or ``%REQ(X?Y):Z%``
  The request header ``X``, or if it is not set, ``Y`` (which is optional). Only the first value of
  the header is written.

``%REQUEST_HEADER_MULTI(X?Y):Z%``, or ``%REQ_MULTI(X?Y):Z%``
  As ``REQUEST_HEADER``, but with all values of the header, separated by commas.

``%RESPONSE_HEADER(X?Y):Z%``, or ``%RESP(X?Y):Z%``
  As ``REQUEST_HEADER``, from the response headers.

``%RESPONSE_HEADER_MULTI(X?Y):Z%``, or ``%RESP_MULTI(X?Y):Z%``
  As ``REQUEST_HEADER_MULTI``, from the response headers.

``%RESPONSE_TRAILER(X?Y):Z%``, or ``%TRAILER(X?Y):Z%``
  As ``REQUEST_HEADER``, from the response trailers.

``%RESPONSE_TRAILER_MULTI(X?Y):Z%``, or ``%TRAILER_MULTI(X?Y):Z%``
  As ``REQUEST_HEADER_MULTI``, from the response trailers.

``%PATH(X:Y):Z%``
  The request path. Both arguments are optional.

  ``X`` is:

  ``WQ``
    With the query (the default).
  ``NQ``
    Without the query.

  ``Y`` is where the path is taken from:

  ``ORIG``
    The ``x-envoy-original-path`` header.
  ``PATH``
    The ``:path`` header.
  ``ORIG_OR_PATH``
    The ``x-envoy-original-path`` header if it is set, otherwise ``:path`` (the default).

``%QUERY_PARAM(X):Z%``
  The query parameter ``X``.

``%QUERY_PARAMS(X):Z%``
  All of the query parameters, as ``X``, which is optional:

  ``ORIG``
    As they are in the path (the default).
  ``DECODED``
    URL decoded.

Routing and upstream hosts
^^^^^^^^^^^^^^^^^^^^^^^^^^

``%ROUTE_NAME%``
  The name of the route.

  HTTP and TCP.

``%VIRTUAL_CLUSTER_NAME%``
  The name of the matched virtual cluster, if any.

  HTTP only.

``%ROUTE_RESOLUTION_TIME_US%``
  The wall time, in microseconds, spent resolving the route for the request.

  HTTP only. A number in JSON.

``%ROUTE_RESOLUTION_COUNT%``
  How many times the route was resolved for the request.

  HTTP only; ``0`` if it was not. A number in JSON.

``%UPSTREAM_CLUSTER%``
  The upstream cluster of the upstream host, by its :ref:`alt_stat_name
  <envoy_v3_api_field_config.cluster.v3.Cluster.alt_stat_name>` if it has one.

``%UPSTREAM_CLUSTER_RAW%``
  The upstream cluster of the upstream host, by its name, whether or not it has an
  ``alt_stat_name``.

.. _config_access_log_format_upstream_host:

``%UPSTREAM_HOST%``
  The main address of the upstream host, such as ``ip:port``.

.. _config_access_log_format_upstream_host_name:

``%UPSTREAM_HOST_NAME%``
  The name of the upstream host (such as its DNS name), or if it has none, its main address.

.. _config_access_log_format_upstream_host_name_without_port:

``%UPSTREAM_HOST_NAME_WITHOUT_PORT%``
  As ``UPSTREAM_HOST_NAME``, without the port.

.. _config_access_log_format_upstream_hosts_attempted:

``%UPSTREAM_HOSTS_ATTEMPTED%``
  The addresses of the upstream hosts that were tried for the request, including retries, separated
  by commas.

.. _config_access_log_format_upstream_hosts_attempted_without_port:

``%UPSTREAM_HOSTS_ATTEMPTED_WITHOUT_PORT%``
  As ``UPSTREAM_HOSTS_ATTEMPTED``, without the ports.

.. _config_access_log_format_upstream_host_names_attempted:

``%UPSTREAM_HOST_NAMES_ATTEMPTED%``
  As ``UPSTREAM_HOSTS_ATTEMPTED``, with the name of each host (such as its DNS name), or if it has
  none, its main address.

.. _config_access_log_format_upstream_host_names_attempted_without_port:

``%UPSTREAM_HOST_NAMES_ATTEMPTED_WITHOUT_PORT%``
  As ``UPSTREAM_HOST_NAMES_ATTEMPTED``, without the ports.

``%UPSTREAM_REQUEST_ATTEMPT_COUNT%``
  How many times the request (HTTP), connection (TCP) or tunnel (UDP tunneling over HTTP) was
  tried upstream. ``0`` if it was not, and for UDP without tunneling. A number in JSON.

Addresses
^^^^^^^^^

Addresses with ports are IP addresses: other kinds of address have no port.

Downstream addresses can be from the :ref:`PROXY protocol <config_listener_filters_proxy_protocol>`,
and the downstream remote address from :ref:`x-forwarded-for
<config_http_conn_man_headers_x-forwarded-for>`, rather than the connection itself. The
``DOWNSTREAM_DIRECT_*`` operators always give those of the connection itself.

The ``*_WITHOUT_PORT(MASK_PREFIX_LEN)`` operators take an optional prefix length: ``0`` to ``32`` for
IPv4, or ``0`` to ``128`` for IPv6. With it, the address is masked to that many bits, in CIDR
notation. For example, for ``10.1.10.23``:

* ``%DOWNSTREAM_REMOTE_ADDRESS_WITHOUT_PORT%`` gives ``10.1.10.23``
* ``%DOWNSTREAM_REMOTE_ADDRESS_WITHOUT_PORT(16)%`` gives ``10.1.0.0/16``

and for ``2001:db8:1234:5678:9abc:def0:1234:5678``,
``%DOWNSTREAM_REMOTE_ADDRESS_WITHOUT_PORT(64)%`` gives ``2001:db8:1234:5678::/64``.

``%DOWNSTREAM_REMOTE_ADDRESS%``, ``%DOWNSTREAM_REMOTE_ADDRESS_WITHOUT_PORT(MASK_PREFIX_LEN)%``, ``%DOWNSTREAM_REMOTE_PORT%``
  The remote (client) address of the downstream connection, which can be from the PROXY protocol
  or ``x-forwarded-for``.

``%DOWNSTREAM_DIRECT_REMOTE_ADDRESS%``, ``%DOWNSTREAM_DIRECT_REMOTE_ADDRESS_WITHOUT_PORT(MASK_PREFIX_LEN)%``, ``%DOWNSTREAM_DIRECT_REMOTE_PORT%``
  The remote address of the downstream connection itself.

``%DOWNSTREAM_LOCAL_ADDRESS%``, ``%DOWNSTREAM_LOCAL_ADDRESS_WITHOUT_PORT(MASK_PREFIX_LEN)%``, ``%DOWNSTREAM_LOCAL_PORT%``
  The local address of the downstream connection, which can be from the PROXY protocol.

  For connections redirected by iptables ``REDIRECT``, this is the original destination, as restored
  by the :ref:`original destination filter <config_listener_filters_original_dst>`. For connections
  redirected by iptables ``TPROXY`` to a listener with ``transparent`` set, it is the original
  destination too.

``%DOWNSTREAM_DIRECT_LOCAL_ADDRESS%``, ``%DOWNSTREAM_DIRECT_LOCAL_ADDRESS_WITHOUT_PORT(MASK_PREFIX_LEN)%``, ``%DOWNSTREAM_DIRECT_LOCAL_PORT%``
  The local address of the downstream connection itself (the port is the listener's).

``%DOWNSTREAM_LOCAL_ADDRESS_ENDPOINT_ID%``, ``%DOWNSTREAM_DIRECT_LOCAL_ADDRESS_ENDPOINT_ID%``
  The endpoint ID of the local address, for a downstream connection through an :ref:`internal
  listener <config_internal_listener>`. Only Envoy internal addresses have an endpoint ID.

``%UPSTREAM_LOCAL_ADDRESS%``, ``%UPSTREAM_LOCAL_ADDRESS_WITHOUT_PORT(MASK_PREFIX_LEN)%``, ``%UPSTREAM_LOCAL_PORT%``
  The local address of the upstream connection.

.. _config_access_log_format_upstream_remote_address:

``%UPSTREAM_REMOTE_ADDRESS%``, ``%UPSTREAM_REMOTE_ADDRESS_WITHOUT_PORT(MASK_PREFIX_LEN)%``, ``%UPSTREAM_REMOTE_PORT%``
  The remote address of the upstream connection. The same as :ref:`UPSTREAM_HOST
  <config_access_log_format_upstream_host>` if the host has one address, and the connection was
  made.

``%UPSTREAM_REMOTE_ADDRESS_ENDPOINT_ID%``
  The endpoint ID of the address of an upstream connection through an :ref:`internal listener
  <config_internal_listener>`.

Connections and streams
^^^^^^^^^^^^^^^^^^^^^^^

.. _config_access_log_format_connection_id:

``%CONNECTION_ID%``
  An ID of the downstream connection, for matching entries for it across logs, or its periodic
  entries. Very likely unique within a run of Envoy, but not across instances or restarts.

.. _config_access_log_format_upstream_connection_id:

``%UPSTREAM_CONNECTION_ID%``
  As ``CONNECTION_ID``, for the upstream connection.

.. _config_access_log_format_upstream_connection_ids_attempted:

``%UPSTREAM_CONNECTION_IDS_ATTEMPTED%``
  The IDs of the upstream connections that were tried for the request, including retries,
  separated by commas.

.. _config_access_log_format_stream_id:

``%STREAM_ID%``
  An ID of the stream (an HTTP request, a TCP connection, and so on), for matching entries for it
  across logs, or its periodic entries. Unlike ``CONNECTION_ID``, it is meant to be unique across
  instances and restarts. For HTTP, it is the same as the ``x-request-id`` header. Use it rather
  than ``CONNECTION_ID`` or ``%REQ(X-REQUEST-ID)%`` in most cases.

``%LISTENER_NAME%``
  The :ref:`name <envoy_v3_api_field_config.listener.v3.Listener.name>` of the listener that
  accepted the downstream connection.

``%FILTER_CHAIN_NAME%``
  The :ref:`name <envoy_v3_api_field_config.listener.v3.FilterChain.name>` of the network filter
  chain of the downstream connection.

.. _config_access_log_format_downstream_detected_close_type:

``%DOWNSTREAM_DETECTED_CLOSE_TYPE%``
  How the downstream connection was closed: ``Normal``, ``LocalReset`` or ``RemoteReset``. Only in
  entries written after it was closed.

  HTTP and TCP.

.. _config_access_log_format_upstream_detected_close_type:

``%UPSTREAM_DETECTED_CLOSE_TYPE%``
  As ``DOWNSTREAM_DETECTED_CLOSE_TYPE``, for the upstream connection.

.. _config_access_log_format_downstream_local_close_reason:

``%DOWNSTREAM_LOCAL_CLOSE_REASON%``
  Why Envoy closed the downstream connection, if it did.

  HTTP and TCP.

.. _config_access_log_format_upstream_local_close_reason:

``%UPSTREAM_LOCAL_CLOSE_REASON%``
  Why Envoy closed the upstream connection, if it did.

  HTTP and TCP.

.. _config_access_log_format_connection_termination_details:

``%CONNECTION_TERMINATION_DETAILS%``
  Why Envoy ended the connection, for L4 reasons, if it gives one.

  HTTP and TCP.

.. _config_access_log_format_downstream_transport_failure_reason:

``%DOWNSTREAM_TRANSPORT_FAILURE_REASON%``
  Why the downstream connection failed in its transport socket (such as in the TLS handshake), as
  the transport socket gives it. See :ref:`TLS troubleshooting
  <arch_overview_ssl_trouble_shooting>` for common TLS failures.

  Only in :ref:`listener access logs <envoy_v3_api_field_config.listener.v3.Listener.access_log>`.

.. _config_access_log_format_upstream_transport_failure_reason:

``%UPSTREAM_TRANSPORT_FAILURE_REASON%``
  Why the upstream connection failed in its transport socket (such as in the TLS handshake), as
  the transport socket gives it. See :ref:`TLS troubleshooting
  <arch_overview_ssl_trouble_shooting>` for common TLS failures.

  HTTP, TCP, and UDP tunneling over HTTP.

TLS
^^^

These apply to HTTP, TCP and Thrift, where the connection uses TLS, except that
``REQUESTED_SERVER_NAME`` can give the host of a plaintext HTTP request, and ``XFCC_VALUE`` reads a
request header.

``%REQUESTED_SERVER_NAME(X:Y)%``
  The server name (SNI) the downstream asked for, or the request's host. Both arguments are
  optional.

  ``X`` is:

  ``SNI_ONLY``
    The SNI (the default).
  ``SNI_FIRST``
    The SNI, or if it is not set, the host.
  ``HOST_FIRST``
    The host, or if there is none (such as for TCP), the SNI.

  ``Y`` is where the host is taken from:

  ``ORIG``
    The ``x-envoy-original-host`` header.
  ``HOST``
    The ``:authority`` header.
  ``ORIG_OR_HOST``
    The ``x-envoy-original-host`` header if it is set, otherwise ``:authority`` (the default).

.. _config_access_log_format_upstream_server_name:

``%UPSTREAM_SERVER_NAME%``
  The SNI sent to the upstream.

``%DOWNSTREAM_TLS_VERSION%``, ``%UPSTREAM_TLS_VERSION%``
  The TLS version of the downstream, or upstream, connection, such as ``TLSv1.3``.

``%DOWNSTREAM_TLS_CIPHER%``, ``%UPSTREAM_TLS_CIPHER%``
  The OpenSSL name of the cipher suite of the downstream, or upstream, connection.

``%DOWNSTREAM_TLS_GROUP%``, ``%UPSTREAM_TLS_GROUP%``
  The TLS group used for key agreement on the downstream, or upstream, connection.

``%DOWNSTREAM_TLS_SESSION_ID%``, ``%UPSTREAM_TLS_SESSION_ID%``
  The TLS session ID of the downstream, or upstream, connection.

``%TLS_JA3_FINGERPRINT%``
  The `JA3 <https://github.com/salesforce/ja3>`_ fingerprint (an MD5 hash) of the downstream
  ``ClientHello``, which identifies kinds of client by their cipher suites, extensions, curves and so
  on.

``%TLS_JA4_FINGERPRINT%``
  The `JA4 <https://github.com/FoxIO-LLC/ja4>`_ fingerprint of the downstream ``ClientHello``. Unlike
  JA3, it does not depend on the order of the cipher suites and extensions. Its format is
  ``a_b_c``:

  ``a``
    The protocol (``t`` for TLS, ``q`` for QUIC), the TLS version, whether there is an SNI, the
    number of cipher suites and of extensions, and the first and last characters of the first ALPN
    protocol.
  ``b``
    A hash of the sorted cipher suites.
  ``c``
    A hash of the sorted extensions and the signature algorithms.

The certificates of the downstream connection:

``%DOWNSTREAM_PEER_SUBJECT%``, ``%DOWNSTREAM_LOCAL_SUBJECT%``
  The subject of the peer (client), or local, certificate.

``%DOWNSTREAM_PEER_ISSUER%``
  The issuer of the client certificate.

``%DOWNSTREAM_PEER_SERIAL%``
  The serial number of the client certificate.

``%DOWNSTREAM_PEER_FINGERPRINT_256%``, ``%DOWNSTREAM_PEER_FINGERPRINT_1%``
  The SHA256, or SHA1, fingerprint of the client certificate, hex encoded.

``%DOWNSTREAM_PEER_CHAIN_FINGERPRINTS_256%``, ``%DOWNSTREAM_PEER_CHAIN_FINGERPRINTS_1%``, ``%DOWNSTREAM_PEER_CHAIN_SERIALS%``
  As the operators above, for each of the client certificates, separated by commas.

``%DOWNSTREAM_PEER_ISSUER_FINGERPRINT_256%``, ``%DOWNSTREAM_PEER_ISSUER_SERIAL%``
  The SHA256 fingerprint (hex encoded), or serial number, of the issuer (CA) certificate of a
  validated client certificate. The client certificate has to be validated: for example with
  ``require_client_certificate`` and a ``validation_context``.

``%DOWNSTREAM_PEER_CERT%``
  The client certificate, URL-encoded PEM.

``%DOWNSTREAM_PEER_CERT_CHAIN%``
  The client certificate chain, including the client certificate, URL-encoded PEM.

.. _config_access_log_format_downstream_peer_cert_v_start:

.. _config_access_log_format_downstream_peer_cert_v_end:

``%DOWNSTREAM_PEER_CERT_V_START%``, ``%DOWNSTREAM_PEER_CERT_V_END%``
  When the client certificate is valid from, and to. Take the same format strings as
  :ref:`START_TIME <config_access_log_format_start_time>`.

``%DOWNSTREAM_PEER_URI_SAN%``, ``%DOWNSTREAM_PEER_DNS_SAN%``, ``%DOWNSTREAM_PEER_IP_SAN%``, ``%DOWNSTREAM_PEER_EMAIL_SAN%``, ``%DOWNSTREAM_PEER_OTHERNAME_SAN%``
  The URIs, DNS names, IP addresses, emails or OtherNames in the SAN of the client certificate.

``%DOWNSTREAM_LOCAL_URI_SAN%``, ``%DOWNSTREAM_LOCAL_DNS_SAN%``, ``%DOWNSTREAM_LOCAL_IP_SAN%``, ``%DOWNSTREAM_LOCAL_EMAIL_SAN%``, ``%DOWNSTREAM_LOCAL_OTHERNAME_SAN%``
  As above, for the local certificate.

``%XFCC_VALUE(KEY)%``
  The value of ``KEY`` from the :ref:`x-forwarded-client-cert
  <config_http_conn_man_headers_x-forwarded-client-cert>` header, from the first (oldest) element
  that has it. ``KEY`` is one of ``By``, ``Hash``, ``Cert``, ``Chain``, ``Subject``, ``URI`` or
  ``DNS``, in any case.

  HTTP only.

The certificates of the upstream connection:

``%UPSTREAM_PEER_SUBJECT%``
  The subject of the server certificate.

``%UPSTREAM_PEER_ISSUER%``
  The issuer of the server certificate.

``%UPSTREAM_PEER_CERT%``
  The server certificate, URL-encoded PEM.

.. _config_access_log_format_upstream_peer_cert_v_start:

.. _config_access_log_format_upstream_peer_cert_v_end:

``%UPSTREAM_PEER_CERT_V_START%``, ``%UPSTREAM_PEER_CERT_V_END%``
  When the server certificate is valid from, and to. Take the same format strings as
  :ref:`START_TIME <config_access_log_format_start_time>`.

``%UPSTREAM_PEER_URI_SAN%``, ``%UPSTREAM_PEER_DNS_SAN%``, ``%UPSTREAM_PEER_IP_SAN%``
  The URIs, DNS names or IP addresses in the SAN of the server certificate.

``%UPSTREAM_LOCAL_URI_SAN%``, ``%UPSTREAM_LOCAL_DNS_SAN%``, ``%UPSTREAM_LOCAL_IP_SAN%``
  As above, for the local certificate.

Metadata and filter state
^^^^^^^^^^^^^^^^^^^^^^^^^

The metadata operators take a ``NAMESPACE``, and optionally a ``KEY``, with nested keys separated by
``:``. For example, with this metadata:

.. code-block:: none

  com.test.my_filter: {"test_key": "foo", "test_object": {"inner_key": "bar"}}

.. list-table::
  :header-rows: 1

  * - Operator
    - Gives
  * - ``%METADATA(ROUTE:com.test.my_filter)%``
    - ``{"test_key": "foo", "test_object": {"inner_key": "bar"}}``
  * - ``%METADATA(ROUTE:com.test.my_filter:test_key)%``
    - ``foo``
  * - ``%METADATA(ROUTE:com.test.my_filter:test_object)%``
    - ``{"inner_key": "bar"}``
  * - ``%METADATA(ROUTE:com.test.my_filter:test_object:inner_key)%``
    - ``bar``
  * - ``%METADATA(ROUTE:com.unknown_filter)%``, ``%METADATA(ROUTE:com.test.my_filter:unknown_key)%``
    - ``-``
  * - ``%METADATA(ROUTE:com.test.my_filter):25%``
    - ``{"test_key": "foo", "test``

In text, objects and lists are written as JSON. In JSON, values keep their types (strings,
numbers, booleans, objects and lists), and only strings are cut short to ``Z``.

``%METADATA(TYPE:NAMESPACE:KEY*):Z%``
  :ref:`Metadata <envoy_v3_api_msg_config.core.v3.Metadata>` of ``TYPE``, which is one of
  (case-sensitive):

  ``DYNAMIC``
    Dynamic metadata, set by filters.
  ``CLUSTER``
    The upstream cluster's.
  ``ROUTE``
    The route's.
  ``UPSTREAM_HOST``
    The upstream host's.
  ``LISTENER``
    The listener's.
  ``LISTENER_FILTER_CHAIN``
    The listener filter chain's.
  ``VIRTUAL_HOST``
    The virtual host's.

  Each type is available where its source is: dynamic, listener and filter chain metadata for HTTP,
  TCP and UDP; route and virtual host metadata for HTTP; cluster and upstream host metadata where
  there is an upstream.

.. _config_access_log_format_dynamic_metadata:

``%DYNAMIC_METADATA(NAMESPACE:KEY*):Z%``
  :ref:`Dynamic metadata <envoy_v3_api_msg_config.core.v3.Metadata>`, set by filters with
  *setDynamicMetadata* on :repo:`StreamInfo <envoy/stream_info/stream_info.h>`. The same as
  ``%METADATA(DYNAMIC:...)%``, which will replace it.


  The UDP proxy sets metadata in the ``udp.proxy.session`` namespace for each session, with the
  keys:

  ``cluster_name``
    The name of the cluster.
  ``bytes_sent``, ``bytes_received``
    The bytes sent to, and received from, the downstream. Deprecated since 1.32.0: use
    ``%BYTES_SENT%`` and ``%BYTES_RECEIVED%``.
  ``errors_sent``
    How many errors there were sending datagrams to the downstream.
  ``datagrams_sent``, ``datagrams_received``
    The datagrams sent to, and received from, the downstream.

  and in the ``udp.proxy.proxy`` namespace for the UDP proxy as a whole, with the keys:

  ``bytes_sent``, ``bytes_received``
    The bytes sent to, and received from, the downstream. Deprecated since 1.32.0: use
    ``%BYTES_SENT%`` and ``%BYTES_RECEIVED%``.
  ``errors_sent``, ``errors_received``
    How many errors there were sending datagrams to, and receiving them from, the downstream.
  ``datagrams_sent``, ``datagrams_received``
    The datagrams sent to, and received from, the downstream.
  ``no_route``
    How many times no upstream cluster was found.
  ``session_total``
    How many sessions there have been.
  ``idle_timeout``
    How many sessions have reached their idle timeout.

  For example:

  .. code-block:: none

    [%START_TIME%] %DYNAMIC_METADATA(udp.proxy.session:cluster_name)%
    %DYNAMIC_METADATA(udp.proxy.session:datagrams_sent)%
    %DYNAMIC_METADATA(udp.proxy.session:datagrams_received)%
    %DYNAMIC_METADATA(udp.proxy.session:errors_sent)%

  The :ref:`Thrift proxy <config_network_filters_thrift_proxy>` sets metadata in the
  ``thrift.proxy`` namespace, with the keys:

  ``method``
    The name of the method.
  ``cluster``
    The name of the cluster.
  ``passthrough``
    Whether passthrough is supported for the request and response.
  ``request:transport_type``, ``request:protocol_type``, ``request:message_type``
    The transport, protocol and message type of the request.
  ``response:transport_type``, ``response:protocol_type``, ``response:message_type``, ``response:reply_type``
    The transport, protocol, message and reply type of the response.

  For example:

  .. code-block:: none

    [%START_TIME%] %DYNAMIC_METADATA(thrift.proxy:method)%
    %DYNAMIC_METADATA(thrift.proxy:cluster)%
    %DYNAMIC_METADATA(thrift.proxy:request:message_type)%
    %DYNAMIC_METADATA(thrift.proxy:response:reply_type)%
    %BYTES_RECEIVED% %BYTES_SENT% %DURATION% %UPSTREAM_HOST%

.. _config_access_log_format_cluster_metadata:

``%CLUSTER_METADATA(NAMESPACE:KEY*)%``
  The upstream cluster's :ref:`metadata <envoy_v3_api_msg_config.core.v3.Metadata>`. The same as
  ``%METADATA(CLUSTER:...)%``, which will replace it. It does not take a length: use
  ``%METADATA(CLUSTER:...):Z%`` to cut it short.

  Where there is an upstream cluster.

.. _config_access_log_format_upstream_host_metadata:

``%UPSTREAM_METADATA(NAMESPACE:KEY*)%``
  The upstream host's :ref:`metadata <envoy_v3_api_msg_config.core.v3.Metadata>`. The same as
  ``%METADATA(UPSTREAM_HOST:...)%``, which will replace it. It does not take a length: use
  ``%METADATA(UPSTREAM_HOST:...):Z%`` to cut it short.

  Where there is an upstream host.

.. _config_access_log_format_filter_state:

``%FILTER_STATE(KEY:F:FIELD?):Z%``
  The :ref:`filter state <arch_overview_data_sharing_between_filters>` object ``KEY``: of the
  request for HTTP, or of the connection for TCP and UDP.

  ``F`` is optional, and is how the object is written:

  ``TYPED``
    As JSON (the default). If it cannot be written as JSON, such as when it has a type that Envoy
    does not know, it has no value.
  ``PLAIN``
    As a string.
  ``FIELD``
    Only its field ``FIELD``, as a string.

  With ``TYPED``, in JSON, values keep their types and are written in full: ``Z`` does not apply,
  even to strings. ``PLAIN`` and ``FIELD`` always give strings.

``%UPSTREAM_FILTER_STATE(KEY:F:FIELD?):Z%``
  As ``FILTER_STATE``, from the upstream connection's filter state, set by upstream components,
  such as clusters or transport sockets.

  Where there is upstream filter state: in the router's :ref:`upstream_log
  <envoy_v3_api_field_extensions.filters.http.router.v3.Router.upstream_log>`, and in TCP proxy
  access logs.

Tracing and IDs
^^^^^^^^^^^^^^^

``%TRACE_ID%``
  The trace ID of the request.

  HTTP only.

``%SPAN_ID%``
  The span ID of the active (downstream) span. Not all tracers give one.

  HTTP only.

``%UNIQUE_ID%``
  A new UUID.

Envoy and its environment
^^^^^^^^^^^^^^^^^^^^^^^^^

``%HOSTNAME%``
  The system host name.

``%ENVOY_VERSION%``
  The version of Envoy, with the repository revision and build type.

``%ENVIRONMENT(X):Z%``
  The environment variable ``X``, read when the configuration is loaded. If it is not set, ``-``,
  in JSON, header values and tracing tags too.

.. _config_access_log_format_access_log_type:

``%ACCESS_LOG_TYPE%``
  Which kind of access log entry this is, and so when it was written. ``NotSet`` for other entries.

  ``TcpConnectionStart``
    When the TCP proxy accepted a connection.
  ``TcpUpstreamConnected``
    When the TCP proxy connected upstream.
  ``TcpPeriodic``
    A periodic entry of the TCP proxy.
  ``TcpConnectionEnd``
    When a connection of the TCP proxy ended.
  ``DownstreamStart``
    When the HTTP connection manager received a request.
  ``DownstreamTunnelSuccessfullyEstablished``
    When the HTTP connection manager sent response headers that establish a tunnel.
  ``DownstreamPeriodic``
    A periodic entry of the HTTP connection manager.
  ``DownstreamEnd``
    When a stream of the HTTP connection manager ended.
  ``UpstreamPoolReady``
    When the router was given an upstream stream for the request.
  ``UpstreamPeriodic``
    A periodic entry of the router.
  ``UpstreamEnd``
    When a request of the router ended.
  ``UdpTunnelUpstreamConnected``
    When the UDP proxy connected upstream, when tunneling over HTTP.
  ``UdpPeriodic``
    A periodic entry of the UDP proxy.
  ``UdpSessionEnd``
    When a session of the UDP proxy ended.

  See :ref:`when entries are written <arch_overview_access_log_start>`.

Expressions and fallbacks
^^^^^^^^^^^^^^^^^^^^^^^^^

``%CEL(EXPRESSION):Z%``
  The value of a `CEL <https://github.com/google/cel-spec>`_ expression of Envoy's
  :ref:`attributes <arch_overview_attributes>`, as a string. Errors give ``-``. For example:

  .. code-block:: none

    %CEL(response.code)%
    %CEL(connection.mtls)%
    %CEL(request.headers['x-envoy-original-path']):10%
    %CEL(request.headers['x-log-mtls'] || request.url_path.contains('v1beta3'))%

  Available where the attributes it uses are: request and response attributes for HTTP, and
  connection, metadata and filter state attributes for TCP and UDP too.

``%TYPED_CEL(EXPRESSION):Z%``
  As ``CEL``, but in JSON keeping the type of the value. Types that JSON does not have are written
  as:

  Bytes
    Base64 encoded strings.
  Durations
    Seconds, as strings: ``duration("1h30m")`` gives ``"5400s"``.
  Timestamps
    UTC, as strings: ``timestamp("2023-08-26T12:39:00-07:00")`` gives
    ``"2023-08-26T19:39:00+00:00"``.
  Maps and lists
    Objects and lists, if their keys can be strings and their values can be JSON.

  Typed dynamic metadata is in ``metadata.typed_filter_metadata``. For example,
  ``%TYPED_CEL(metadata.typed_filter_metadata['envoy.ai.token_usage'].output_tokens)%`` gives the
  output token count from the :ref:`AI protocol manager
  <config_http_filters_ai_protocol_manager_token_usage_cel>`, as a number.

  Available where the attributes it uses are, as for ``CEL``.

.. _config_access_log_format_coalesce:

``%COALESCE(JSON_CONFIG):Z%``
  The first of several operators that has a value. For example, the SNI, or if there is none, the
  ``:authority`` header:

  .. code-block:: none

    %COALESCE({"operators": ["REQUESTED_SERVER_NAME", {"command": "REQ", "param": ":authority"}]})%

  ``JSON_CONFIG`` is a JSON object with a list of ``operators``. Each is either the name of a
  command that takes no argument, or an object with:

  ``command``
    The name of the command, such as ``REQ``. Required.
  ``param``
    Its argument, such as ``:authority``.
  ``max_length``
    The most characters to write.

  Any built-in command can be used. ``Z`` applies to the result.

  An empty value counts as a value. The runtime guard
  ``envoy.reloadable_features.coalesce_formatter_accept_empty_values`` set to ``false`` restores the
  old behavior, where empty values are skipped.

  A ``)`` in ``JSON_CONFIG`` can end the operator early (see :ref:`syntax
  <config_advanced_substitution_syntax>`): write it as ``\u0029``.

  Available where the operators in it are.

.. _config_advanced_substitution_extensions:

Formatter extensions
--------------------

These operators are from extensions, which have to be configured in the
:ref:`formatters <envoy_v3_api_field_config.core.v3.SubstitutionFormatString.formatters>` of the
format. (``CEL``, ``TYPED_CEL``, ``METADATA`` and ``XFCC_VALUE`` are extensions too, but are
available without configuration.)

``%FILE_CONTENT(X:Y):Z%``
  The content of the file at path ``X``, which is reloaded when it changes. ``Y`` is optional: a
  directory to watch, and reload the file when it changes (see :ref:`watched_directory
  <envoy_v3_api_field_config.core.v3.DataSource.watched_directory>`).

  .. validated-code-block:: yaml
    :type-name: envoy.config.core.v3.TypedExtensionConfig

    name: envoy.formatter.file_content
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.formatter.file_content.v3.FileContent

``%SECRET(X):Z%``
  The secret ``X`` of the extension's configuration. For example, ``%SECRET(my-api-token)%`` with:

  .. validated-code-block:: yaml
    :type-name: envoy.config.core.v3.TypedExtensionConfig

    name: envoy.formatter.generic_secret
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.formatter.generic_secret.v3.GenericSecret
      secret_configs:
        my-api-token:
          name: bearer-token
          sds_config:
            ads: {}

``%REQ_WITHOUT_QUERY(X?Y):Z%``
  As ``REQUEST_HEADER``, without the query. Deprecated: use ``%PATH(NQ)%``.

  HTTP only.
