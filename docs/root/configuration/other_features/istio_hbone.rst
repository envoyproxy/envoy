.. _config_istio_hbone:

Istio HBONE CONNECT wait
========================

The contrib Istio HBONE CONNECT adapter delays an internal upstream
connection's readiness until its HTTP/2 CONNECT stream is accepted. A transient
failure reaches the HTTP router as a connection failure before the router starts
sending the application request. Routes can retry it using ``connect-failure``,
including for POST requests.

This experimental extension pairs the ``envoy.transport_sockets.istio_hbone`` upstream
transport with the ``envoy.upstreams.istio_hbone`` connection pool adapter on both the
application and HBONE clusters. The receiving :ref:`internal listener <config_internal_listener>`
uses the standard TCP proxy filter. The pool adapter signals transport readiness when
TCP proxy's tunneling pool accepts CONNECT, retaining its HTTP/2 pooling, flow control
and half-close handling. CONNECT streams continue to share outer HTTP/2 connections
according to the existing pool keys.

Configuration
-------------

Retain the internal listener bootstrap extension and the existing HBONE upstream
cluster. That cluster must use HTTP/2 and the appropriate upstream mutual TLS settings,
including peer identity validation and the ``h2`` ALPN protocol. Configure the
application service cluster's transport socket and pool adapter as follows:

.. yamlinclude:: _include/istio-hbone.yaml
    :path: static_resources.clusters[name=service]
    :emphasize:
       transport_socket
       upstream_config

Configure the same ``upstream_config`` pool adapter on the HBONE cluster selected by
TCP proxy. The adapter on that cluster observes CONNECT acceptance and rejection;
the application cluster's adapter handles the resulting application connection attempt.
For example, the ``connect_originate`` cluster used by the listener below includes
these settings, in addition to its existing endpoint discovery and mutual TLS configuration:

.. yamlinclude:: _include/istio-hbone.yaml
    :path: static_resources.clusters[name=connect_originate]
    :emphasize:
       typed_extension_protocol_options
       upstream_config


Tunneling callers without the adapter transport's readiness state retain the stock
pool behavior, allowing the HBONE cluster to serve both kinds of callers.

Point the service cluster's internal endpoints at ``connect_originate_hbone_adapter``,
preserving endpoint identifiers and metadata. Keep the standard TCP proxy on that listener:

.. yamlinclude:: _include/istio-hbone.yaml
    :path: static_resources.listeners[name=connect_originate_hbone_adapter]

Istio's upstream peer-metadata filter recognizes ``connect_originate_hbone_adapter``
and ``inner_connect_originate_hbone_adapter``. It consumes their metadata preamble
before forwarding the application response.

Keep any existing original destination listener filter and address restoration needed
to produce the CONNECT authority. A fixed ``hostname: "app:8080"`` can be used when
testing one destination. CONNECT establishment must use ``upstream_connect_mode: IMMEDIATE``
(the default). ``ON_DOWNSTREAM_DATA`` cannot work while the transport is holding application data.
The pool adapter rejects POST tunneling and the filter-state override that disables
tunneling before creating an upstream stream.

Retry behavior
--------------

On the application HTTP route, a minimal retry policy is:

.. yamlinclude:: _include/istio-hbone.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.route_config.virtual_hosts[name=app]
       routes[0].route.retry_policy

The service cluster's ``connect_timeout`` now includes CONNECT establishment. Set it
to accommodate the outer connection and destination connection attempt, while bounding
how long a router request waits. Normal request replay buffer limits and retry budgets
still apply. TCP proxy's own connection attempts occur before the router sees a final
failure; selecting another application endpoint requires a router retry.

When CONNECT fails:

* CONNECT 500--599 remains eligible for connection-failure retries, within the
  configured attempt and time budgets.
* CONNECT 4xx, including 400, 401, 403 and 429, is permanent. An HTTP caller receives
  a local 403 for CONNECT 401 and the original status for other 4xx. The tunnel's
  authorization denial does not challenge the application's credentials.
  A raw TCP caller is closed without forwarding data.
* Other rejected non-5xx statuses are permanent and produce a local 502 for HTTP
  callers. A CONNECT 200 that prematurely ends the stream is an establishment
  failure and retains the existing transient-failure behavior.

Permanent rejections bypass both the terminal TCP proxy's retry path and the
application router's retry path, including explicit retriable-status-code policies.
They do not report an outlier failure for either the selected service endpoint or
the HBONE peer. Application-generated responses inside accepted CONNECT streams
retain normal HTTP retry and outlier semantics.

Access logs identify a rejection with ``UF`` and
``istio_hbone_connect_rejected:<status>`` in the response code details and upstream
transport failure reason. The selected service endpoint remains in upstream info.
For CONNECT 401, the application response is 403 with ``UF``, while both diagnostic
fields retain ``istio_hbone_connect_rejected:401``. Application-generated 401
responses inside accepted tunnels are unchanged.
Connection-attempt failure counters can still increase; this does not imply an
outlier health failure. The local response is not charged as an application response
in the service cluster's upstream HTTP status counters.

The service cluster's ``upstream_cx_connect_ms`` histogram measures time until the
application connection becomes ready, including HBONE CONNECT establishment.
Connection-latency dashboards can therefore show larger values after enabling
CONNECT wait.

Draining peers
--------------

An HBONE peer that is going away, such as a ztunnel serving a terminating pod, can keep
accepting CONNECT while marking its CONNECT responses with ``x-istio-draining: true``.
With ``discard_draining_tunnels`` set on the application cluster's pool adapter, an HTTP
caller does not use such a tunnel when it can go elsewhere:

* If the route can still retry a connection failure, the accepted tunnel is closed before
  any request bytes are written to it. The attempt is reported as a connection failure,
  so the router retries and its host predicates can select another endpoint. This consumes
  one of the route's retries and reports an outlier connection failure for the endpoint.
* If no retry is available, including when the route has no ``connect-failure`` retry
  policy, the draining tunnel is used. A draining peer still serves accepted streams.

The header is tunnel metadata. It is read only from the CONNECT response, on the HBONE
origination listener, and is never added to or read from application requests or
responses. Reading it requires ``propagate_response_headers`` in that listener's TCP proxy
``tunneling_config``. Without it, the header is not seen at all. Without
``discard_draining_tunnels``, the header does not change which tunnel a request uses; only
the failure diagnostic described below still applies.

Whether a retry is available is an estimate, because the router does not expose its retry
state to the adapter. The tunnel is discarded only when all of these hold:

* The route's retry policy includes ``connect-failure`` and the attempt count is within its
  ``num_retries``.
* The route does not set ``retriable_request_headers``. The adapter does not repeat that
  match, so such routes always use the tunnel.
* The cluster's retry circuit breaker and retry budget admit another retry.
* Retries have not been limited at runtime: the ``upstream.use_retry`` runtime key, which
  defaults to 100, is not set to a lower value.
* No downstream response has started, and the request body is within the router's retry
  buffer limit.
* If a filter has disabled the router's request body buffering for the stream, the whole
  request has arrived.

The estimate has known gaps. It does not see a request's ``x-envoy-max-retries`` override,
which the router removes before the adapter runs, and it does not account for hedging. A
request that lowers its retries below the route's count, for example to 0, can therefore have
a draining tunnel discarded and fail with a connection failure that the tunnel would have
avoided.

The draining mark belongs to the tunnel, so it applies to every request that reaches that
application connection. With HTTP/2 application traffic, discarding a request resets only
its own stream; the connection stays in the pool and other streams on it continue. Each
later request that selects the draining endpoint is discarded and retried in the same way,
or uses the tunnel on its last attempt. The connection is deliberately not retired: a new
connection to the same peer would receive the same draining response after an extra CONNECT.
The mark is never cleared, because draining is assumed to be one-way: a peer that has
announced it does not return to service on that connection. In Kubernetes, for example, a
pod's deletion cannot be undone once it has started.

Keeping the connection is correct, but a draining endpoint can still be selected, which is a
known limitation: Envoy has no way to steer a request's first attempt away from an endpoint
whose peer is known to be draining.
Each request sent to it costs one of the route's retries, until the endpoint leaves the
cluster's endpoints or is ejected by outlier detection.

Access logs identify a discarded tunnel with ``istio_hbone_peer_draining`` in the upstream
transport failure reason. When a draining peer rejects CONNECT with 500--599, that detail
is appended to the tunnel's failure reason, for example
``tunnel_response:503,istio_hbone_peer_draining``. This diagnostic is recorded by the HBONE
cluster's adapter whenever the CONNECT response headers are propagated, and does not depend
on ``discard_draining_tunnels``, which is set on the application cluster. The retry behavior
above is unchanged: 5xx stays transient and 4xx stays permanent.

Raw TCP callers always use the accepted tunnel.

Double HBONE
------------

Gate application readiness at the inner CONNECT by pointing the application transport
at ``inner_connect_originate_hbone_adapter``. Use TCP proxy on both origination
listeners and configure the pool adapter on both selected HBONE clusters. Pair the
``outer_connect_originate_hbone_adapter`` listener with an adapter transport on the
``inner_connect_originate`` HTTP/2 cluster. Set that transport's ``transport_socket``
field to the existing inner TLS transport, retaining all identity validation,
certificate, SNI and ALPN settings.
Inner TLS starts only after outer CONNECT acceptance. Its own handshake must still
complete before the inner HTTP/2 pool becomes ready.

Each internal socket pair owns separate readiness state; no request-specific state
is added to the shared outer HTTP/2 pool key.

Failure boundaries
------------------

The transport blocks application reads and writes until acceptance. Readiness is
released on a later dispatcher iteration so a failure observed before that callback
cancels acceptance. This does not guarantee detection of a reset that arrives later.
After readiness is released, the normal established-connection behavior applies;
``connect-failure`` does not authorize a retry after application data may have reached
the destination.

A graceful outer HTTP/2 GOAWAY stops new streams on that connection while accepted
CONNECT streams can continue. It does not invalidate those streams or prevent an
existing application connection from carrying another request. A CONNECT rejection
before readiness follows the retry behavior above, including when caused by peer draining.
A GOAWAY is not itself treated as a draining signal for the endpoint; only the CONNECT
response header is.

The scope is HBONE origination. This extension does not add termination, PROXY
protocol, or application TLS wrapping of the service transport. Existing metadata
filters and HBONE mutual TLS configuration remain necessary where applicable.

* :ref:`Transport API <envoy_v3_api_msg_extensions.filters.network.istio_hbone.v3alpha.UpstreamConfig>`
* :ref:`Pool API <envoy_v3_api_msg_extensions.filters.network.istio_hbone.v3alpha.ConnectionPoolConfig>`
