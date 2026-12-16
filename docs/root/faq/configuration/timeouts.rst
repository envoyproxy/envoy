.. _faq_configuration_timeouts:

How do I configure timeouts?
============================

Envoy has many timeouts, for connections, for streams, for routes, and for TCP. This page covers the
ones that most deployments need to think about. It is not a full list.

.. contents::
  :local:
  :depth: 2

Which timeout do I need?
------------------------

Streaming responses are cut off after 15 seconds
    The route :ref:`timeout <envoy_v3_api_field_config.route.v3.RouteAction.timeout>` defaults to 15
    seconds for the whole response. Set it to ``0`` for streaming routes, and use the route
    :ref:`idle_timeout <envoy_v3_api_field_config.route.v3.RouteAction.idle_timeout>` instead. See
    :ref:`faq_configuration_route_timeouts`.
Long or streaming uploads are not timed out
    The route ``timeout`` only starts once the whole request has been received. Use the route
    ``idle_timeout``, or :ref:`max_stream_duration <envoy_v3_api_field_config.route.v3.RouteAction.max_stream_duration>`,
    which start when the request starts.
Slow clients hold streams or connections open
    Use the connection manager's
    :ref:`request_headers_timeout <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.request_headers_timeout>`
    and :ref:`request_timeout <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.request_timeout>`
    (both off by default), and the listener's
    :ref:`transport_socket_connect_timeout <envoy_v3_api_field_config.listener.v3.FilterChain.transport_socket_connect_timeout>`
    for TLS handshakes.
Idle connections are closed too soon, or kept open too long
    An HTTP connection is closed when it has had no requests for its
    :ref:`idle_timeout <envoy_v3_api_field_config.core.v3.HttpProtocolOptions.idle_timeout>`, and a
    TCP proxy connection when it has had no traffic for its
    :ref:`idle_timeout <envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.idle_timeout>`.
    Both are an hour by default.
Clients stick to one Envoy of a pool, or to old upstream addresses
    Set :ref:`max_connection_duration <envoy_v3_api_field_config.core.v3.HttpProtocolOptions.max_connection_duration>`,
    so that connections are drained and reopened.
Retries do not happen, as the request has already timed out
    Set a :ref:`per_try_timeout <envoy_v3_api_field_config.route.v3.RetryPolicy.per_try_timeout>`
    shorter than the route ``timeout``.
Upstream connections take too long to open
    The cluster :ref:`connect_timeout <envoy_v3_api_field_config.cluster.v3.Cluster.connect_timeout>`,
    5 seconds by default, includes the TLS handshake.
Envoy is under memory pressure
    Have the overload manager shorten timeouts: see :ref:`faq_configuration_scaled_timeouts`.

Summary
-------

.. list-table::
  :header-rows: 1
  :widths: 30 25 30 15

  * - Timeout
    - Set on
    - Ends
    - Default
  * - :ref:`idle_timeout <envoy_v3_api_field_config.core.v3.HttpProtocolOptions.idle_timeout>`
    - connection manager, cluster
    - an HTTP connection with no streams
    - 1 hour
  * - :ref:`max_connection_duration <envoy_v3_api_field_config.core.v3.HttpProtocolOptions.max_connection_duration>`
    - connection manager, cluster
    - an HTTP connection, once its streams finish
    - none
  * - :ref:`drain_timeout <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.drain_timeout>`
    - connection manager
    - the grace period of a draining HTTP/2 connection
    - 5 seconds
  * - :ref:`request_headers_timeout <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.request_headers_timeout>`
    - connection manager
    - a stream whose request headers take too long
    - none
  * - :ref:`request_timeout <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.request_timeout>`
    - connection manager
    - a stream whose request takes too long
    - none
  * - :ref:`stream_idle_timeout <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.stream_idle_timeout>`
    - connection manager (route ``idle_timeout``)
    - a stream with no activity
    - 5 minutes
  * - :ref:`max_stream_duration <envoy_v3_api_field_config.core.v3.HttpProtocolOptions.max_stream_duration>`
    - connection manager, cluster (route ``max_stream_duration``)
    - a stream, however active
    - none
  * - :ref:`timeout <envoy_v3_api_field_config.route.v3.RouteAction.timeout>`
    - route
    - a request whose response is not complete
    - 15 seconds
  * - :ref:`per_try_timeout <envoy_v3_api_field_config.route.v3.RetryPolicy.per_try_timeout>`
    - route retry policy
    - an attempt whose response has not started
    - route ``timeout``
  * - :ref:`per_try_idle_timeout <envoy_v3_api_field_config.route.v3.RetryPolicy.per_try_idle_timeout>`
    - route retry policy
    - an attempt with no activity
    - none
  * - :ref:`connect_timeout <envoy_v3_api_field_config.cluster.v3.Cluster.connect_timeout>`
    - cluster
    - an upstream connection that is not established
    - 5 seconds
  * - :ref:`pending_rq_timeout <envoy_v3_api_field_config.cluster.v3.Cluster.QueuingPolicies.pending_rq_timeout>`
    - cluster
    - a request waiting in a connection pool's queue
    - none
  * - :ref:`idle_timeout <envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.idle_timeout>`
    - TCP proxy
    - a proxied TCP connection with no traffic
    - 1 hour
  * - :ref:`idle_timeout <envoy_v3_api_field_extensions.upstreams.tcp.v3.TcpProtocolOptions.idle_timeout>`
    - cluster (TCP)
    - a pooled upstream TCP connection that is not in use
    - 10 minutes
  * - :ref:`transport_socket_connect_timeout <envoy_v3_api_field_config.listener.v3.FilterChain.transport_socket_connect_timeout>`
    - listener filter chain
    - a downstream connection whose TLS handshake is not complete
    - none

HTTP/gRPC
---------

Where to set the HTTP protocol options
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

``idle_timeout``, ``max_connection_duration`` and ``max_stream_duration`` are
:ref:`HttpProtocolOptions <envoy_v3_api_msg_config.core.v3.HttpProtocolOptions>`, which are set:

* for downstream connections, in the connection manager's
  :ref:`common_http_protocol_options <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.common_http_protocol_options>`
* for upstream connections, in the
  :ref:`common_http_protocol_options <envoy_v3_api_field_extensions.upstreams.http.v3.HttpProtocolOptions.common_http_protocol_options>`
  of the cluster's
  :ref:`typed_extension_protocol_options <envoy_v3_api_field_config.cluster.v3.Cluster.typed_extension_protocol_options>`,
  keyed by :ref:`HttpProtocolOptions <envoy_v3_api_msg_extensions.upstreams.http.v3.HttpProtocolOptions>`

.. _faq_configuration_connection_timeouts:

Connection timeouts
^^^^^^^^^^^^^^^^^^^

These apply to an HTTP connection, and all of the streams that it carries.

:ref:`idle_timeout <envoy_v3_api_field_config.core.v3.HttpProtocolOptions.idle_timeout>`
    Closes a connection that has had no active streams for this long. Only streams count: TCP
    keepalives and HTTP/2 PINGs do not keep a connection open.

    Downstream connections are :ref:`drained <faq_configuration_draining>` first. Upstream
    connections are closed straight away.

    Defaults to 1 hour. Setting it to ``0`` turns it off, which is likely to leak connections, for
    example when TCP FIN packets are lost.
:ref:`max_connection_duration <envoy_v3_api_field_config.core.v3.HttpProtocolOptions.max_connection_duration>`
    Starts to close a connection this long after it was opened. Downstream connections are
    :ref:`drained <faq_configuration_draining>`. Upstream connections take no new requests. Either
    way, the connection closes when its active streams have finished, so it is not a limit on how
    long streams last: for that, use ``max_stream_duration``. Not set by default.

    Use it to spread the clients of a pool of edge proxies across the pool, especially as the pool
    grows and shrinks, and to move upstream connections to new addresses when a DNS name resolves
    differently while the old hosts stay healthy.

    For downstream connections,
    :ref:`max_connection_duration_jitter <envoy_v3_api_field_config.core.v3.HttpProtocolOptions.max_connection_duration_jitter>`
    adds a random time of up to ``max_connection_duration * jitter / 100``, so that connections
    opened together do not all reconnect together.

See also :ref:`faq_configuration_timeouts_transport_socket`.

.. _faq_configuration_draining:

Draining
^^^^^^^^

To drain a downstream HTTP/2 connection, Envoy sends a shutdown notice (a ``GOAWAY`` frame with the maximum
stream ID), waits for the
:ref:`drain_timeout <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.drain_timeout>`,
then sends a final ``GOAWAY``.

During the drain timeout, Envoy still accepts new streams, so that streams already on their way are
not refused. After the final ``GOAWAY``, it refuses new streams. The connection closes when it has no
active streams: draining does not end them, except that when the server drains, Envoy resets
upgraded and ``CONNECT`` (tunneling) streams at the end of the drain timeout.

HTTP/1 has no ``GOAWAY``: Envoy closes an HTTP/1 connection at the end of the drain timeout, once it
has no active request.

Envoy drains a connection when it reaches its ``idle_timeout`` or ``max_connection_duration``, and
when the server drains.

The drain timeout defaults to 5 seconds.
:ref:`drain_timeout_jitter <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.drain_timeout_jitter>`
adds a random time of up to ``drain_timeout * jitter / 100``, so that connections draining together
do not all reconnect together.

Stream timeouts
^^^^^^^^^^^^^^^

These apply to a single stream. Envoy handles each HTTP/1 request as a stream, so they apply to
HTTP/1 requests too.

:ref:`request_headers_timeout <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.request_headers_timeout>`
    Ends a stream if the client has not sent all of the request headers in this time. This stops
    clients using memory by opening many streams and sending headers slowly. Off by default.
:ref:`request_timeout <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.request_timeout>`
    Ends a stream if the whole request has not been received, and processed by the decoding
    filters, in this time. So a filter that holds the request, such as one waiting for an external
    service, counts too. It stops when the response starts. Off by default, as it does not work with requests that stream without end.
    Set it if you use the :ref:`buffer filter <config_http_filters_buffer>`.
:ref:`stream_idle_timeout <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.stream_idle_timeout>`
    Ends a stream that has had no activity upstream or downstream for this long. Defaults to 5
    minutes.

    Use it for all streams, not only streaming ones: it also ends streams whose peer does not open
    its flow control window to take the rest of a response that Envoy has buffered.
:ref:`max_stream_duration <envoy_v3_api_field_config.core.v3.HttpProtocolOptions.max_stream_duration>`
    Ends a stream this long after it started, however active it is. Not set by default.

    Use it to end streams periodically. Unlike ``request_timeout``, it does not stop when the
    response starts. It can be set for downstream and upstream streams.

.. _faq_configuration_route_timeouts:

Route timeouts
^^^^^^^^^^^^^^

Routes have their own timeouts, and can override some of the stream timeouts.

:ref:`timeout <envoy_v3_api_field_config.route.v3.RouteAction.timeout>`
    The time that Envoy waits for the whole response. It only starts once Envoy has received the
    whole request.

    Defaults to 15 seconds, which ends streaming responses, and any response that takes longer. For
    these, set it to ``0`` or to a long enough time, and use the route ``idle_timeout``.

    As it starts at the end of the request, it does not apply to streaming requests. For these, set
    it to ``0``, and use the route ``max_stream_duration`` or ``idle_timeout``, which start when the
    request starts.
:ref:`idle_timeout <envoy_v3_api_field_config.route.v3.RouteAction.idle_timeout>`
    Overrides the connection manager's ``stream_idle_timeout`` for the route.
:ref:`per_try_timeout <envoy_v3_api_field_config.route.v3.RetryPolicy.per_try_timeout>`
    The time for each attempt, when retrying, shorter than the route ``timeout``. Without it, an
    attempt can last the whole route ``timeout``, and once that has passed, the request is not
    retried.

    It only applies until the response starts, which is normally when the upstream sends the
    response headers. So with streaming responses, it retries upstreams that do not start
    responding in time.
:ref:`per_try_idle_timeout <envoy_v3_api_field_config.route.v3.RetryPolicy.per_try_idle_timeout>`
    Ends an attempt, including the first, that has had no activity for this long. Unlike
    ``per_try_timeout``, it carries on once the response starts, so it checks that each attempt
    keeps making progress.
:ref:`max_stream_duration <envoy_v3_api_msg_config.route.v3.RouteAction.MaxStreamDuration>`
    Overrides the connection manager's ``max_stream_duration`` for the route. It can also take the
    time from a ``grpc-timeout`` header, with a maximum and an offset.

.. _faq_configuration_scaled_timeouts:

Scaled timeouts
^^^^^^^^^^^^^^^

Under load, the :ref:`overload manager <envoy_v3_api_msg_config.overload.v3.OverloadManager>` can
shorten timeouts, with a :ref:`reduce timeouts <config_overload_manager_reducing_timeouts>` action.

For example, it can watch the :ref:`heap size <envoy_v3_api_msg_extensions.resource_monitors.fixed_heap.v3.FixedHeapConfig>`,
and shorten the downstream connection ``idle_timeout``
(:ref:`HTTP_DOWNSTREAM_CONNECTION_IDLE <envoy_v3_api_enum_value_config.overload.v3.ScaleTimersOverloadActionConfig.TimerType.HTTP_DOWNSTREAM_CONNECTION_IDLE>`):

* below the :ref:`scaling_threshold <envoy_v3_api_field_config.overload.v3.ScaledTrigger.scaling_threshold>`,
  the timeout is not changed
* between the ``scaling_threshold`` and the
  :ref:`saturation_threshold <envoy_v3_api_field_config.overload.v3.ScaledTrigger.saturation_threshold>`,
  it is shortened in proportion
* at the ``saturation_threshold``, it is set to the
  :ref:`min_timeout <envoy_v3_api_field_config.overload.v3.ScaleTimersOverloadActionConfig.ScaleTimer.min_timeout>`
  (or to the percentage of the configured timeout in
  :ref:`min_scale <envoy_v3_api_field_config.overload.v3.ScaleTimersOverloadActionConfig.ScaleTimer.min_scale>`)

See the :ref:`timers that can be scaled <envoy_v3_api_enum_config.overload.v3.ScaleTimersOverloadActionConfig.TimerType>`.

TCP
---

:ref:`connect_timeout <envoy_v3_api_field_config.cluster.v3.Cluster.connect_timeout>` (cluster)
    The time that Envoy waits for an upstream connection to be established. For upstream TLS, this
    includes the handshake. Defaults to 5 seconds.

    For downstream TLS handshakes, see :ref:`faq_configuration_timeouts_transport_socket`.
:ref:`idle_timeout <envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.idle_timeout>` (TCP proxy)
    Closes a proxied connection that has had no traffic in either direction for this long. Defaults
    to 1 hour.
:ref:`idle_timeout <envoy_v3_api_field_extensions.upstreams.tcp.v3.TcpProtocolOptions.idle_timeout>` (:ref:`TcpProtocolOptions <envoy_v3_api_msg_extensions.upstreams.tcp.v3.TcpProtocolOptions>`)
    Closes a pooled upstream TCP connection that has not been used by a downstream connection for
    this long. Defaults to 10 minutes. Set it to ``0`` to turn it off.

.. _faq_configuration_timeouts_transport_socket:

Transport socket
----------------

:ref:`transport_socket_connect_timeout <envoy_v3_api_field_config.listener.v3.FilterChain.transport_socket_connect_timeout>`
    The time that a downstream client has to finish transport socket negotiation, such as the TLS or
    ALTS handshake, after the TCP connection is open. Not set by default.
