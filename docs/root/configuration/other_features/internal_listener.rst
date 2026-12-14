.. _config_internal_listener:

Internal Listener
=================

Envoy supports user-space sockets that enable establishing TCP streams from an upstream cluster to a listener without
using the system network API. A listener that accepts user space connections is called an *internal listener*. The
internal listener :ref:`name <envoy_v3_api_field_config.listener.v3.Listener.name>` identifies the server for a client
:ref:`internal address <envoy_v3_api_msg_config.core.v3.EnvoyInternalAddress>`.

To utilize internal listeners, several components need to be configured in conjunction. First, :ref:`the bootstrap
extension <envoy_v3_api_msg_extensions.bootstrap.internal_listener.v3.InternalListener>` must be enabled. This extension
registers a client connection factory that allows internal listeners to accept connections from within Envoy. Second, an
internal listener must be defined:

.. validated-code-block:: yaml
  :type-name: envoy.config.listener.v3.Listener

  name: internal_listener
  internal_listener: {}
  filter_chains:
  - filters: []

Third, an upstream cluster must include an endpoint with an internal address referencing the internal listener by name:

.. validated-code-block:: yaml
  :type-name: envoy.config.cluster.v3.Cluster

  name: cluster_0
  load_assignment:
    cluster_name: cluster_0
    endpoints:
    - lb_endpoints:
      - endpoint:
          address:
            envoy_internal_address:
              server_listener_name: internal_listener

.. _config_internal_upstream_transport:

Internal upstream transport
---------------------------

:ref:`Internal upstream transport
<envoy_v3_api_msg_extensions.transport_sockets.internal_upstream.v3.InternalUpstreamTransport>`
extension enables exchange of the filter state from the downstream listener to
the internal listener through a user space socket. This additional state can be
in the form of the resource metadata obtained from the upstream host or
:ref:`the filter state objects <arch_overview_data_sharing_between_filters>`. This is an optional
extension that may be added to the upstream clusters with internal addresses.

This extension emits the following statistics:

.. csv-table::
   :header: Name, Type, Description
   :widths: 1, 1, 2

   no_metadata, Counter, Metadata key is absent from the import location.


.. _config_internal_listener_close_details:

Close details
-------------

When an internal listener closes a connection, the client side reports the local close reason and upstream transport
failure reason set by the internal listener's network filters as its transport failure reason:
``internal_listener_close:<local close reason>|internal_listener_upstream_failure:<upstream transport failure reason>``,
omitting empty fields. Nothing is reported for closes initiated by the client side, or if the client side connection has
a failure reason of its own, e.g. from its transport socket.

An HTTP router using the internal listener as its upstream reports this reason in ``%UPSTREAM_TRANSPORT_FAILURE_REASON%``
and its response code details, e.g. ``upstream_reset_before_response_started{connection_termination|<reason>}`` (it is
omitted from the 503 response body by default while ``hide_transport_failure_reason_in_response_body`` is enabled).

For :ref:`tcp_proxy <config_network_filters_tcp_proxy>`, a failure before the upstream connection is established has two
shapes depending on when ``tcp_proxy`` closes the internal connection:

* **Synchronous close during accept** (no route, no healthy upstream, or resource limit exceeded): the client side fails
  to connect before sending the request, and the router reports a connection pool failure, e.g.
  ``upstream_reset_before_response_started{remote_connection_failure|...}``.
* **Asynchronous connect or tunnel failure** (e.g. the upstream rejects the CONNECT request, refuses the connection, or
  times out): ``tcp_proxy`` closes the connection with ``tcp_initializion_failure:0`` (where ``0`` is
  ``UpstreamFailureReason::ConnectFailed``), so the router reports e.g.
  ``upstream_reset_before_response_started{connection_termination|internal_listener_close:tcp_initializion_failure:0|internal_listener_upstream_failure:tunnel_response:<status>}``.

``tcp_proxy`` uses ``tcp_initializion_failure:`` only if it never established its upstream connection (so no client data
reached the upstream), and clears any earlier connect failure reason once an upstream connection is established.


Endpoint disambiguation
-----------------------

In case there are multiple endpoints referencing the same internal listener in a single upstream cluster, use
:ref:`endpoint ID field <envoy_v3_api_field_config.core.v3.EnvoyInternalAddress.endpoint_id>` to improve change tracking
in the cluster pool. This field in combination with the internal listener name uniquely identify an endpoint in the
pool. For example, if multiple endpoints use distinct upstream host metadata, the value of the field should be a hash or
a distinct value from the host metadata. For tunneling internal listeners, the value should be the actual destination
address propagated to the internal listener.

.. _config_internal_listener_tunnel_response_headers:

Tunnel response headers
-----------------------

When an internal listener's TCP proxy tunnels over HTTP CONNECT, the CONNECT response is consumed by
that TCP proxy. It is separate from the application HTTP responses seen by the HTTP connection
manager that sends requests through the internal listener. To make the tunnel response headers
available to those requests, enable
:ref:`propagate_response_headers
<envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.TunnelingConfig.propagate_response_headers>`
in the internal TCP proxy's tunneling config. On an internal listener, this saves the headers both
in the TCP proxy's own connection filter state, as on any listener, and in the tunnel state of the
internal connection described below.

For example, if the tunnel proxy reports its destination in ``x-destination-ip``, an access log of
the outer HTTP connection manager can use::

  %UPSTREAM_FILTER_STATE(envoy.internal_listener.tunnel_state:FIELD:x-destination-ip)%

Each internal connection has one tunnel state object. Requests using the connection find it in their
upstream connection's filter state under the key ``envoy.internal_listener.tunnel_state``. The
internal TCP proxy sets the headers on it once, when a response establishes an open tunnel, so every
request on that connection reads the same headers. This also works when an access log retains the
connection state after the connection closes. A different upstream connection has independent state,
and a retried request reads the state of whichever connection it lands on. The listener side holds
the same object under a key only the TCP proxy reads, so access logs on the internal listener do not
find an empty copy of it.

Before the tunnel is established, or if the header is missing or repeated, the field is absent.
Rejected responses and responses that immediately end the tunnel are not saved in the tunnel state,
although the ``envoy.tcp_proxy.propagate_response_headers`` object still records them as before. No
application HTTP headers are added or changed.

Each internal connection created through the internal listener installs this object whether or not a
TCP proxy enables ``propagate_response_headers``. It is part of an allocation the connection already
makes, and adds one filter state entry on each side of the connection.

Examples
--------

Simple chaining
~~~~~~~~~~~~~~~

A minimal example that chains two TCP proxies to forward connections from port 9999 to port 10000 via an internal
listener can be found :repo:`here <configs/internal_listener_proxy.yaml>`

Encapsulate HTTP GET requests in a HTTP CONNECT request
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Currently Envoy :ref:`HTTP connection manager <config_http_conn_man>`
cannot proxy a GET request in an upstream HTTP CONNECT request. This requirement
can be accomplished by setting up the upstream endpoint of HTTP connection manager to the internal listener address.
Meanwhile, another internal listener binding to the above listener address includes a TCP proxy with :ref:`tunneling config <envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.tunneling_config>`.

A sample config can be found :repo:`here <configs/encapsulate_http_in_http2_connect.yaml>`

Decapsulate the CONNECT requests
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

There are some complicated GET-in-CONNECT requests across services or edges.
In order to proxy the GET request within Envoy, two layer of :ref:`HTTP connection manager <config_http_conn_man>`
is demanded. The first HTTP connection manager layer extract the TCP stream from a CONNECT request and redirect the TCP stream to the second
HTTP connection manager layer to parse the common GET requests.

A sample config can be found :repo:`here <configs/terminate_http_in_http2_connect.yaml>`

The above two examples can be tested together as follows:

* ``bazel-bin/source/exe/envoy-static --config-path configs/encapsulate_http_in_http2_connect.yaml --disable-hot-restart``
* ``bazel-bin/source/exe/envoy-static --config-path configs/terminate_http_in_http2_connect.yaml --disable-hot-restart``.
* ``curl 127.0.0.1:10000``
