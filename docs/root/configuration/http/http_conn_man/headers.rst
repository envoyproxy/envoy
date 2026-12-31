.. _config_http_conn_man_headers:

HTTP header manipulation
========================

The HTTP connection manager adds, removes and rewrites headers on requests (while decoding) and on
responses (while encoding).

Much of this depends on where a request came from, and on how far Envoy can trust what earlier
proxies put in its headers. This is set out first, in :ref:`config_http_conn_man_headers_trust`.

The headers are then grouped by what they are for:

Client address and protocol
    The address of the client, whether the request is internal, and the protocol, port and host
    that the client used: ``x-forwarded-for``, ``x-envoy-external-address``, ``x-envoy-internal``,
    ``x-forwarded-proto``, ``:scheme``, ``x-forwarded-port`` and ``x-forwarded-host``.
Calling service
    Which service, node or certificate a request came from: ``user-agent``,
    ``x-envoy-downstream-service-cluster``, ``x-envoy-downstream-service-node`` and
    ``x-forwarded-client-cert``.
Request IDs and tracing
    ``x-request-id``, the headers that force tracing, and the headers of each tracer.
Other headers
    Pseudo-headers, and headers that Envoy sets or cleans for a single purpose.
Custom headers
    Headers added to requests and responses by the route configuration.

See also :ref:`config_http_conn_man_header_sanitizing` for the headers that Envoy removes from
requests that it does not trust.

.. contents::
  :local:
  :depth: 2

.. _config_http_conn_man_headers_trust:

Trust: the client address and internal requests
-----------------------------------------------

For each request, Envoy decides:

The trusted client address
    The earliest address in the request's path that Envoy knows to be accurate.
Whether the request is internal
    Whether it came from inside the network that Envoy trusts.
Whether the request is an edge request
    Whether Envoy is the first proxy that the request reaches from outside that network.

These decide how Envoy treats ``x-forwarded-for`` and ``x-forwarded-proto``, whether it sets
``x-envoy-internal`` and ``x-envoy-external-address``, whether it replaces ``x-request-id``, and
which headers it :ref:`sanitizes <config_http_conn_man_header_sanitizing>`.

Settings
^^^^^^^^

All of these are options of the
:ref:`HTTP connection manager <envoy_v3_api_msg_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager>`.

:ref:`use_remote_address <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.use_remote_address>`
    Trust the address of the downstream connection. Set this to ``true`` on edge proxies (front
    proxies), where the downstream is a client. Leave it ``false`` (the default) on proxies inside the
    network, where the downstream is another proxy that has already set ``x-forwarded-for``.
:ref:`xff_num_trusted_hops <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.xff_num_trusted_hops>`
    The number of proxies in front of Envoy whose entries in ``x-forwarded-for`` can be trusted,
    for example a cloud load balancer in front of an edge Envoy. Defaults to ``0``.
:ref:`original_ip_detection_extensions <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.original_ip_detection_extensions>`
    Replace the rules below with extensions, for example the
    :ref:`XFF extension <envoy_v3_api_msg_extensions.http.original_ip_detection.xff.v3.XffConfig>`
    with ``xff_trusted_cidrs``, to trust proxies by address rather than by count. These cannot be
    used with ``use_remote_address`` or the connection manager's ``xff_num_trusted_hops``.
:ref:`internal_address_config <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.internal_address_config>`
    The addresses that are internal.

.. attention::

  Since Envoy 1.33.0, no address is internal unless ``internal_address_config`` is set. With it set
  and no ``cidr_ranges``, the internal addresses are the RFC1918 ranges (``10.0.0.0/8``,
  ``172.16.0.0/12`` and ``192.168.0.0/16``), ``fd00::/8``, and the loopback addresses ``127.0.0.1``
  and ``::1``.

.. _config_http_conn_man_headers_x-forwarded-for_trusted_client_address:

The trusted client address
^^^^^^^^^^^^^^^^^^^^^^^^^^

The downstream connection's address can always be trusted. ``x-forwarded-for`` (XFF) can be forged
by clients, but an entry in it can be trusted if a trusted proxy added it. Envoy reads XFF before it
appends to it.

``use_remote_address: true``
    The downstream connection's address. With ``xff_num_trusted_hops`` set to *N*, the *N*\ th
    address from the right of XFF.
``use_remote_address: false``
    The last (rightmost) address in XFF. With ``xff_num_trusted_hops`` set to *N*, the (*N* + 1)th
    address from the right of XFF.
``xff_trusted_cidrs`` (XFF extension)
    If the downstream connection's address is in the trusted CIDRs, the rightmost address in XFF
    that is not, or the leftmost address if all of them are. Otherwise, the downstream connection's
    address.

If XFF does not have enough addresses, Envoy uses the downstream connection's address.

.. _config_http_conn_man_headers_x-forwarded-for_internal_origin:

Internal and external requests
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

A request is internal if its trusted client address is internal, and:

``use_remote_address: true``
    The request has no XFF.
``use_remote_address: false``
    XFF has exactly one address, and ``xff_num_trusted_hops`` is ``0``. A request without XFF is
    external, even if the downstream connection's address is internal.

Every other request is external.

A request is an *edge request* if it is external, and ``use_remote_address`` is ``true``.

For an internal request, Envoy sets :ref:`config_http_conn_man_headers_x-envoy-internal`.

For an edge request, Envoy:

* sets :ref:`config_http_conn_man_headers_x-envoy-external-address`
* replaces :ref:`config_http_conn_man_headers_x-request-id`
* removes the headers that only Envoy, or the proxies inside the network, should set (see
  :ref:`config_http_conn_man_header_sanitizing`)

Because internal status is decided from XFF, forwarding XFF changes it:

* If an internal service forwards an external request to another internal service with its XFF,
  the request stays external. This is usually what is wanted.
* If an internal service forwards an internal request with its XFF, through a proxy that appends to
  XFF (with ``use_remote_address: true``), the request becomes external, as XFF then has two
  addresses. To keep it internal, do not forward XFF: the proxy then sets a new one, with only the
  service's address.

Examples
^^^^^^^^

In these examples, 10.0.0.0/8 is internal (set with ``internal_address_config``).

Example 1: Edge proxy, with no proxy in front of it
    Settings:
      | use_remote_address = true
      | xff_num_trusted_hops = 0

    Request:
      | Downstream address = 192.0.2.5
      | XFF = "203.0.113.128, 203.0.113.10, 203.0.113.1"

    Result:
      | Trusted client address = 192.0.2.5 (XFF is not trusted)
      | The request is external, and an edge request
      | x-envoy-external-address is set to 192.0.2.5
      | XFF is changed to "203.0.113.128, 203.0.113.10, 203.0.113.1, 192.0.2.5"
      | x-envoy-internal is removed

Example 2: Internal proxy, behind the edge proxy of Example 1
    Settings:
      | use_remote_address = false
      | xff_num_trusted_hops = 0

    Request:
      | Downstream address = 10.11.12.13 (the edge proxy)
      | XFF = "203.0.113.128, 203.0.113.10, 203.0.113.1, 192.0.2.5"

    Result:
      | Trusted client address = 192.0.2.5 (the last address in XFF)
      | The request is external
      | x-envoy-external-address is not changed
      | XFF is not changed
      | x-envoy-internal is removed

Example 3: Edge proxy, behind two trusted proxies
    Settings:
      | use_remote_address = true
      | xff_num_trusted_hops = 2

    Request:
      | Downstream address = 192.0.2.5
      | XFF = "203.0.113.128, 203.0.113.10, 203.0.113.1"

    Result:
      | Trusted client address = 203.0.113.10 (the second address from the right of XFF)
      | The request is external, and an edge request
      | x-envoy-external-address is set to 203.0.113.10
      | XFF is changed to "203.0.113.128, 203.0.113.10, 203.0.113.1, 192.0.2.5"
      | x-envoy-internal is removed

Example 4: Internal proxy, behind the edge proxy of Example 3
    Settings:
      | use_remote_address = false
      | xff_num_trusted_hops = 2

    Request:
      | Downstream address = 10.11.12.13 (the edge proxy)
      | XFF = "203.0.113.128, 203.0.113.10, 203.0.113.1, 192.0.2.5"

    Result:
      | Trusted client address = 203.0.113.10 (the third address from the right of XFF)
      | The request is external
      | x-envoy-external-address is not changed
      | x-envoy-internal is removed

Example 5: Internal proxy, with a request straight from an internal client
    Settings:
      | use_remote_address = false
      | xff_num_trusted_hops = 0

    Request:
      | Downstream address = 10.20.30.40 (the client)
      | XFF is not present

    Result:
      | Trusted client address = 10.20.30.40
      | The request is external, as it has no XFF
      | x-envoy-internal is removed

Example 6: The internal proxy of Example 5, with a request from another Envoy
    Settings:
      | use_remote_address = false
      | xff_num_trusted_hops = 0

    Request:
      | Downstream address = 10.20.30.50 (the Envoy in front of this one)
      | XFF = "10.20.30.40"

    Result:
      | Trusted client address = 10.20.30.40
      | The request is internal
      | x-envoy-internal is set to "true"

Example 7: Edge proxy, behind proxies trusted by address
    Settings:
      | XFF extension, with xff_trusted_cidrs = 192.0.2.0/24, 198.51.100.0/24

    Request:
      | Downstream address = 192.0.2.5
      | XFF = "203.0.113.128, 203.0.113.10, 198.51.100.1"

    Result:
      | Trusted client address = 203.0.113.10 (the rightmost address in XFF that is not trusted)
      | The request is external
      | XFF is not changed (unless the extension's ``skip_xff_append`` is false)
      | x-envoy-internal is removed

Client address and protocol
---------------------------

.. _config_http_conn_man_headers_x-forwarded-for:

x-forwarded-for
^^^^^^^^^^^^^^^

``x-forwarded-for`` (XFF) is the standard proxy header with the addresses that a request has passed
through on its way from the client. Each proxy appends the address of the client that it received
the request from:

1. ``x-forwarded-for: 50.0.0.1`` (single client)
2. ``x-forwarded-for: 50.0.0.1, 40.0.0.1`` (external proxy hop)
3. ``x-forwarded-for: 50.0.0.1, 10.0.0.1`` (internal proxy hop)

Envoy appends the downstream connection's address to XFF only if ``use_remote_address`` is ``true``,
and :ref:`skip_xff_append <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.skip_xff_append>`
is ``false``. With ``use_remote_address: false``, Envoy does not change XFF, unless an
:ref:`XFF extension <envoy_v3_api_msg_extensions.http.original_ip_detection.xff.v3.XffConfig>` sets
its own ``skip_xff_append`` to ``false``.

The XFF extension with ``xff_trusted_cidrs`` always appends when the downstream address is not in
the trusted CIDRs, whatever its ``skip_xff_append``.

Envoy reads XFF to find the trusted client address, and to decide whether a request is internal:
see :ref:`config_http_conn_man_headers_trust`.

.. _config_http_conn_man_headers_x-envoy-external-address:

x-envoy-external-address
^^^^^^^^^^^^^^^^^^^^^^^^

Services often need the address of the client, for example for analytics. Envoy sets
``x-envoy-external-address`` to the
:ref:`trusted client address <config_http_conn_man_headers_x-forwarded-for_trusted_client_address>`
of edge requests, so that services do not have to parse XFF.

Envoy does not set or change it on other requests, so it can be forwarded between internal
services.

.. _config_http_conn_man_headers_x-envoy-internal:

x-envoy-internal
^^^^^^^^^^^^^^^^

Envoy sets ``x-envoy-internal: true`` on
:ref:`internal requests <config_http_conn_man_headers_x-forwarded-for_internal_origin>`, and removes
the header from all other requests, so that services do not have to parse XFF.

.. _config_http_conn_man_headers_x-forwarded-proto:

x-forwarded-proto
^^^^^^^^^^^^^^^^^

``x-forwarded-proto`` is the protocol, ``http`` or ``https``, of the client's connection to the edge
proxy.

Envoy sets it from its downstream connection: ``https`` if the connection uses TLS, otherwise
``http``. It keeps a value from downstream:

* with ``use_remote_address: true``, only if ``xff_num_trusted_hops`` is greater than ``0``
* with ``use_remote_address: false``, always

If :ref:`scheme_header_transformation <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.scheme_header_transformation>`
overwrites the scheme (``scheme_to_overwrite``), ``x-forwarded-proto`` is changed to match. With
``match_upstream``, only the ``:scheme`` sent upstream changes, not ``x-forwarded-proto``.

Envoy uses ``x-forwarded-proto`` rather than ``:scheme`` where the encryption of the connection
matters, for example to clear default ports. See :ref:`why_is_envoy_using_xfp_or_scheme`.

Behind a load balancer that terminates TLS
""""""""""""""""""""""""""""""""""""""""""

Behind a layer 4 load balancer (such as AWS NLB) that terminates TLS and forwards the connection
with the PROXY protocol, Envoy's connection is not encrypted, so it would set
``x-forwarded-proto: http``:

.. code-block:: text

  Client (HTTPS:443) → L4 Load Balancer (TLS termination) → PROXY protocol → Envoy (HTTP)

:ref:`forward_proto_config <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.forward_proto_config>`
sets it from the original destination port instead:

.. yamlinclude:: _include/headers-forward-proto.yaml
    :path: static_resources.listeners[name=listener_0]
    :emphasize:
       listener_filters
       filter_chains[0].filters[name=envoy.filters.network.http_connection_manager]
          typed_config.use_remote_address
       filter_chains[0].filters[name=envoy.filters.network.http_connection_manager]
          typed_config.forward_proto_config

If the local address was restored by the :ref:`proxy_protocol <config_listener_filters_proxy_protocol>`
listener filter, and its port is in ``https_destination_ports``, Envoy sets ``https``. If it is in
``http_destination_ports``, Envoy sets ``http``. Otherwise, Envoy uses its own connection.

.. _config_http_conn_man_headers_scheme:

:scheme
^^^^^^^

Envoy always sets ``:scheme``, so it is available to filters. It is sent upstream for HTTP/2 and
HTTP/3. For HTTP/1.1, ``x-forwarded-proto`` is sent instead.

For HTTP/2 and HTTP/3, Envoy trusts and keeps ``:scheme`` from downstream.

For HTTP/1, Envoy sets ``:scheme``:

1. from the absolute URL of the request, if it has one. Envoy rejects a request with a scheme other
   than ``http`` or ``https``. If ``use_remote_address`` is ``true`` and ``xff_num_trusted_hops`` is
   ``0``, it also rejects ``https`` on a connection without TLS [1]_ [2]_.
2. otherwise, from :ref:`config_http_conn_man_headers_x-forwarded-proto`, after Envoy has set it,
   if it is ``http`` or ``https``. If it is not (Envoy may keep another value from downstream),
   from whether the downstream connection uses TLS.

:ref:`scheme_header_transformation <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.scheme_header_transformation>`
overrides this.

Envoy uses ``:scheme`` rather than ``x-forwarded-proto`` where the scheme of the URL matters, for
example as a cache key, or for the scheme of redirects. See :ref:`why_is_envoy_using_xfp_or_scheme`.

.. [1] This is the only check that Envoy makes of the scheme. Edge proxies often have plaintext
   HTTP/1.1 listeners, and if Envoy trusted the scheme of absolute URLs, a man in the middle could
   change relative URLs to ``https`` absolute URLs, and so cause Envoy's upstream to send sensitive
   data over what it then believes is a secure connection.
.. [2] HTTP/2 at the edge is in practice always served over TLS, using ALPN. In a mesh that uses
   HTTP/2 without TLS, if the downstream is not trusted to set the scheme, use
   ``scheme_header_transformation``.

.. _config_http_conn_man_headers_x-forwarded-port:

x-forwarded-port
^^^^^^^^^^^^^^^^

``x-forwarded-port`` is the port that the client connected to, which is the port of Envoy's
listener. It usually comes with ``x-forwarded-proto``.

If :ref:`append_x_forwarded_port <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.append_x_forwarded_port>`
is ``true``, Envoy sets it, keeping a value from downstream as for ``x-forwarded-proto``.

.. _config_http_conn_man_headers_x-forwarded-host:

x-forwarded-host
^^^^^^^^^^^^^^^^

``x-forwarded-host`` is the host that the client requested, in the ``:authority`` header (``host``
in HTTP/1). A proxy appends the original ``:authority`` to it when it changes ``:authority``.

Envoy changes ``:authority`` when a route rewrites the host (with
:ref:`host_rewrite_literal <envoy_v3_api_field_config.route.v3.RouteAction.host_rewrite_literal>`,
:ref:`auto_host_rewrite <envoy_v3_api_field_config.route.v3.RouteAction.auto_host_rewrite>`,
:ref:`host_rewrite_header <envoy_v3_api_field_config.route.v3.RouteAction.host_rewrite_header>` or
:ref:`host_rewrite_path_regex <envoy_v3_api_field_config.route.v3.RouteAction.host_rewrite_path_regex>`).
It appends the original to ``x-forwarded-host`` if the route sets
:ref:`append_x_forwarded_host <envoy_v3_api_field_config.route.v3.RouteAction.append_x_forwarded_host>`.

Calling service
---------------

.. _config_http_conn_man_headers_user-agent:

user-agent
^^^^^^^^^^

If :ref:`add_user_agent <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.add_user_agent>`
is ``true``, and a request has no ``user-agent``, Envoy sets it to the :option:`--service-cluster`
of the Envoy.

.. _config_http_conn_man_headers_downstream-service-cluster:

x-envoy-downstream-service-cluster
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Internal services often need to know which service is calling them.

If :ref:`add_user_agent <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.add_user_agent>`
is ``true``, Envoy sets this header to its :option:`--service-cluster`, replacing any value.
Without it, Envoy removes the header from edge requests, and keeps it on others.

This is a hint only: any internal service can set it. To know the calling service for certain, use
mutual TLS, and have Envoy set :ref:`config_http_conn_man_headers_x-forwarded-client-cert` from the
client certificate (with ``SANITIZE_SET``), rather than trusting a value from downstream.

.. _config_http_conn_man_headers_downstream-service-node:

x-envoy-downstream-service-node
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

As :ref:`config_http_conn_man_headers_downstream-service-cluster`, with the
:option:`--service-node` of the Envoy. If ``--service-node`` is not set, Envoy does not set the
header, and keeps any value on requests that are not edge requests.

.. _config_http_conn_man_headers_x-forwarded-client-cert:

x-forwarded-client-cert
^^^^^^^^^^^^^^^^^^^^^^^

``x-forwarded-client-cert`` (XFCC) has details of the client certificates of some or all of the
clients and proxies that a request has passed through. Each proxy may sanitize, append to or
forward it.

What Envoy does with it is set by
:ref:`forward_client_cert_details <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.forward_client_cert_details>`
(by default, Envoy removes it), and which details it adds by
:ref:`set_current_client_cert_details <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.set_current_client_cert_details>`.

The value is text by default, or JSON, set by
:ref:`format <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.SetCurrentClientCertDetails.format>`.

When ``forward_client_cert_details`` is ``APPEND_FORWARD`` and the request already has XFCC, Envoy
appends in the format of the value that is there, rather than the configured one: JSON if it starts
with ``[`` and ends with ``]``, otherwise text. The configured format is used when Envoy sets a new
value.

.. _config_http_conn_man_headers_x-forwarded-client-cert_text:

Text format
"""""""""""

The value is a list of elements separated by ``,``, one for each proxy that added one.

Each element is a list of ``key=value`` pairs separated by ``;``. Keys are case-insensitive, and
values are case-sensitive. A value with ``,``, ``;`` or ``=`` is double-quoted, and a ``"`` in a
value is escaped as ``\"``.

The keys are:

``By``
    The URI Subject Alternative Name (SAN) of the current proxy's certificate. A certificate may
    have several, each in its own pair.
``Hash``
    The SHA 256 digest of the client certificate.
``Cert``
    The client certificate, URL-encoded PEM.
``Chain``
    The client certificate chain, including the client certificate, URL-encoded PEM. This is the
    chain that the client sent, not the chain that was validated, which may have fewer certificates.
``Subject``
    The Subject of the client certificate, as an `RFC 2253`_ distinguished name, for example
    ``CN=Test Client,OU=Lyft,L=San Francisco,ST=CA,C=US``. Always double-quoted.
``URI``
    The URI SANs of the client certificate, each in its own pair.
``DNS``
    The DNS SANs of the client certificate, each in its own pair.
``Issuer``
    The Issuer of the client certificate, as an `RFC 2253`_ distinguished name. Always
    double-quoted.

For the types of SAN, see `RFC 5280`_.

.. _RFC 5280: https://tools.ietf.org/html/rfc5280#section-4.2.1.6
.. _RFC 2253: https://tools.ietf.org/html/rfc2253

For example:

* One client certificate with a URI SAN:
  ``x-forwarded-client-cert: By=http://frontend.lyft.com;Hash=468ed33be74eee6556d90c0149c1309e9ba61d6425303443c0748a02dd8de688;Subject="CN=Test Client,OU=Lyft,L=San Francisco,ST=CA,C=US";URI=http://testclient.lyft.com``
* Two client certificates with URI SANs:
  ``x-forwarded-client-cert: By=http://frontend.lyft.com;Hash=468ed33be74eee6556d90c0149c1309e9ba61d6425303443c0748a02dd8de688;URI=http://testclient.lyft.com,By=http://backend.lyft.com;Hash=9ba61d6425303443c0748a02dd8de688468ed33be74eee6556d90c0149c1309e;URI=http://frontend.lyft.com``
* One client certificate with URI and DNS SANs:
  ``x-forwarded-client-cert: By=http://frontend.lyft.com;Hash=468ed33be74eee6556d90c0149c1309e9ba61d6425303443c0748a02dd8de688;Subject="CN=Test Client,OU=Lyft,L=San Francisco,ST=CA,C=US";URI=http://testclient.lyft.com;DNS=lyft.com;DNS=www.lyft.com``

.. _config_http_conn_man_headers_x-forwarded-client-cert_json:

JSON format
"""""""""""

The value is a JSON array, with an object for each proxy that added one. The objects have the keys
of the text format, in lower case:

* ``by``, ``uri``, ``dns`` and ``chain`` are arrays of strings. Each string of ``chain`` is a
  certificate, PEM-encoded.
* ``hash``, ``cert``, ``subject`` and ``issuer`` are strings.
* ``cert`` and ``chain`` are not URL-encoded. Like all values, they are escaped by the rules of JSON.
* Empty values are left out.

For example:

.. code-block:: json

  [{"by":["http://frontend.lyft.com"],"hash":"468ed33be74eee6556d90c0149c1309e9ba61d6425303443c0748a02dd8de688","subject":"CN=Test Client,OU=Lyft,L=San Francisco,ST=CA,C=US","uri":["http://testclient.lyft.com"],"dns":["lyft.com","www.lyft.com"]}]

With two proxies:

.. code-block:: json

  [{"by":["http://frontend.lyft.com"],"hash":"468ed33be74eee6556d90c0149c1309e","uri":["http://testclient.lyft.com"]},{"by":["http://backend.lyft.com"],"hash":"9ba61d6425303443c0748a02dd8de688","uri":["http://frontend.lyft.com"]}]

Request IDs and tracing
-----------------------

.. _config_http_conn_man_headers_x-request-id:

x-request-id
^^^^^^^^^^^^

Envoy uses ``x-request-id`` to identify a request, and to make access logging and tracing stable
across services.

Envoy generates it for requests that do not have one, and replaces it on
:ref:`edge requests <config_http_conn_man_headers_x-forwarded-for_internal_origin>`:

:ref:`generate_request_id <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.generate_request_id>`
    Set to ``false`` to turn this off, and save the cost of generating IDs where they are not used.
:ref:`preserve_external_request_id <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.preserve_external_request_id>`
    Set to ``true`` to keep the ID of edge requests.

Envoy cannot pass the ID from a request that a service receives to the requests that the service
makes. The service, usually with a thin client library, has to forward ``x-request-id`` itself.
When it does, the same ID is used across all services, which gives:

* stable :ref:`access logging <config_access_log>`, with the
  :ref:`runtime filter <envoy_v3_api_field_config.accesslog.v3.AccessLogFilter.runtime_filter>`
* stable tracing, with random sampling
  (:ref:`tracing.random_sampling <config_http_conn_man_runtime_random_sampling>`), or forced
  tracing (:ref:`config_http_conn_man_headers_x-envoy-force-trace` and
  :ref:`config_http_conn_man_headers_x-client-trace-id`)

See :ref:`context propagation <arch_overview_tracing_context_propagation>`.

.. _config_http_conn_man_headers_x-client-trace-id:

x-client-trace-id
^^^^^^^^^^^^^^^^^

A client can set ``x-client-trace-id`` to have the request traced, as with
:ref:`config_http_conn_man_headers_x-envoy-force-trace`. Envoy joins it with the
:ref:`config_http_conn_man_headers_x-request-id` that it generates.

It must be globally unique: a UUID4 is recommended. See the
:ref:`tracing.client_enabled <config_http_conn_man_runtime_client_enabled>` runtime setting.

.. _config_http_conn_man_headers_x-envoy-force-trace:

x-envoy-force-trace
^^^^^^^^^^^^^^^^^^^

An internal request can set ``x-envoy-force-trace`` to have the request traced. Envoy marks the
:ref:`config_http_conn_man_headers_x-request-id` so that the trace is collected, and returns it in
the response. If the ID is forwarded to other services, they collect traces too, giving a trace of
the whole request.

Envoy removes the header from external requests. See the
:ref:`tracing.global_enabled <config_http_conn_man_runtime_global_enabled>` and
:ref:`tracing.random_sampling <config_http_conn_man_runtime_random_sampling>` runtime settings.

Tracer headers
^^^^^^^^^^^^^^

Each tracer has its own headers to carry the trace context between services. Envoy sets them on
requests that it sends upstream, and the services have to forward them on the requests that they
make. See :ref:`arch_overview_tracing`.

.. _config_http_conn_man_headers_x-ot-span-context:

x-ot-span-context
"""""""""""""""""

LightStep. The context of the span, so that the spans of a service's outbound requests are children
of the span of its inbound request.

.. _config_http_conn_man_headers_x-b3-traceid:

x-b3-traceid
""""""""""""

Zipkin (`B3 <https://github.com/openzipkin/b3-propagation>`__). The ID of the trace, shared by all
of its spans: 64 bits, or 128 bits (Envoy generates these with ``trace_id_128bit``).

.. _config_http_conn_man_headers_x-b3-spanid:

x-b3-spanid
"""""""""""

Zipkin (B3). The 64-bit ID of the span. Do not interpret it: it may or may not be derived from the
trace ID.

.. _config_http_conn_man_headers_x-b3-parentspanid:

x-b3-parentspanid
"""""""""""""""""

Zipkin (B3). The 64-bit ID of the parent span. Absent for the root span.

.. _config_http_conn_man_headers_x-b3-sampled:

x-b3-sampled
""""""""""""

Zipkin (B3). Whether the trace is sampled: ``1`` to report the span, ``0`` not to. If absent, the
decision is deferred, and Envoy makes its own. Once set, the same value should be sent on.

.. _config_http_conn_man_headers_x-b3-flags:

x-b3-flags
""""""""""

Zipkin (B3). Options, for example ``x-b3-flags: 1`` for debug.

.. _config_http_conn_man_headers_b3:

b3
""

Zipkin (B3). All of the above, in a
`single header <https://github.com/openzipkin/b3-propagation#single-header>`__.

.. _config_http_conn_man_headers_traceparent:

traceparent
"""""""""""

W3C `Trace Context <https://www.w3.org/TR/trace-context/#traceparent-header>`__. The version, trace
ID, parent ID and flags.

The Zipkin tracer uses it when ``trace_context_option`` is ``USE_B3_WITH_W3C_PROPAGATION``: it reads
the W3C headers when there are no B3 headers, and sends both.

.. _config_http_conn_man_headers_tracestate:

tracestate
""""""""""

W3C `Trace Context <https://www.w3.org/TR/trace-context/#tracestate-header>`__. Vendor-specific
trace data, as name/value pairs. The Zipkin tracer does not set it: a value from downstream is
passed on.

.. _config_http_conn_man_headers_x-datadog-trace-id:

x-datadog-trace-id
""""""""""""""""""

Datadog. The 64-bit ID of the trace.

.. _config_http_conn_man_headers_x-datadog-parent-id:

x-datadog-parent-id
"""""""""""""""""""

Datadog. The 64-bit ID of the span, which the next span is a child of.

.. _config_http_conn_man_headers_x-datadog-sampling-priority:

x-datadog-sampling-priority
"""""""""""""""""""""""""""

Datadog. Whether the trace is sampled: ``0`` to not collect it, ``1`` to collect it.

.. _config_http_conn_man_headers_sw8:

sw8
"""

SkyWalking. The tracing context, which relates the spans of the downstream to Envoy's. See the
`SkyWalking propagation protocol <https://github.com/apache/skywalking/blob/v8.1.0/docs/en/protocols/Skywalking-Cross-Process-Propagation-Headers-Protocol-v3.md>`__.

.. _config_http_conn_man_headers_x-amzn-trace-id:

x-amzn-trace-id
"""""""""""""""

AWS X-Ray. The trace ID, parent ID and sampling decision. See the
`X-Ray tracing header <https://docs.aws.amazon.com/xray/latest/devguide/xray-concepts.html#xray-concepts-tracingheader>`__.

Other headers
-------------

:path
^^^^^

The path of the request, with its query, for example ``/docs/thing`` for
``GET /docs/thing HTTP/1.1``.

:method
^^^^^^^

The method of the request, in upper case, for example ``GET`` for ``GET /docs/thing HTTP/1.1``.
See `HTTP Methods <https://developer.mozilla.org/en-US/docs/Web/HTTP/Methods>`__.

.. _config_http_conn_man_headers_referer:

referer
^^^^^^^

Envoy removes ``referer`` from a request if it has more than one URL, a relative URL with a
fragment, or an absolute URL with userinfo or a fragment.

.. _config_http_conn_man_headers_server:

server
^^^^^^

Envoy sets ``server`` on responses to
:ref:`server_name <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.server_name>`.
To keep the upstream's value instead, set
:ref:`server_header_transformation <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.server_header_transformation>`.

.. _config_http_conn_man_headers_x-envoy-original-dst-host:

x-envoy-original-dst-host
^^^^^^^^^^^^^^^^^^^^^^^^^

The address to send the request to, for a cluster with the
:ref:`Original Destination <arch_overview_load_balancing_types_original_destination>` load balancing
policy and :ref:`use_http_header <envoy_v3_api_field_config.cluster.v3.Cluster.OriginalDstLbConfig.use_http_header>`
set. Otherwise, Envoy ignores it.

.. _config_http_conn_man_headers_x-envoy-local-overloaded:

x-envoy-local-overloaded
^^^^^^^^^^^^^^^^^^^^^^^^

Envoy sets ``x-envoy-local-overloaded`` on responses to requests that the
:ref:`overload manager <arch_overview_overload_manager>` dropped, if
:ref:`append_local_overload <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.append_local_overload>`
is ``true``.

.. _config_http_conn_man_headers_custom_request_headers:

Custom request/response headers
-------------------------------

The route configuration can add headers to requests and responses, for a weighted cluster, a route,
a virtual host, or the whole route configuration. See
:ref:`RouteConfiguration <envoy_v3_api_msg_config.route.v3.RouteConfiguration>`.

By default they are added in that order: weighted cluster, route, virtual host, then route
configuration. :ref:`most_specific_header_mutations_wins <envoy_v3_api_field_config.route.v3.RouteConfiguration.most_specific_header_mutations_wins>`
reverses the order of the route, virtual host and route configuration, so that the most specific
value wins where several set the same header.

Pseudo-headers (``:``-prefixed) and ``host`` cannot be changed this way. Change ``:path`` and
``:authority`` with :ref:`prefix_rewrite <envoy_v3_api_field_config.route.v3.RouteAction.prefix_rewrite>`,
:ref:`regex_rewrite <envoy_v3_api_field_config.route.v3.RouteAction.regex_rewrite>` or
:ref:`host_rewrite_literal <envoy_v3_api_field_config.route.v3.RouteAction.host_rewrite_literal>`.

Values can use the :ref:`command operators <config_access_log_command_operators>` of access logging,
between ``%`` signs. Write a literal ``%`` as ``%%``, for example ``100%%`` for ``100%``.

An operator gives an empty or default value if what it needs is not available yet. For example,
``%RESPONSE_CODE%`` in a request header gives ``0``, as request headers are added before the request
is sent upstream:

.. yamlinclude:: _include/header_formatters.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[name=http]
       filters[name=http_connection_manager]
       typed_config.route_config.request_headers_to_add

.. attention::

  These legacy operators are deprecated, and will be removed:

  ``%DYNAMIC_METADATA(["namespace", "key", ...])%``
    Use :ref:`%DYNAMIC_METADATA(namespace:key:…):Z% <config_access_log_format_dynamic_metadata>`.

  ``%UPSTREAM_METADATA(["namespace", "key", ...])%``
    Use :ref:`%UPSTREAM_METADATA(namespace:key:…):Z% <config_access_log_format_upstream_host_metadata>`.

  ``%PER_REQUEST_STATE(reverse.dns.data.name)%``
    Use :ref:`%FILTER_STATE(reverse.dns.data.name:PLAIN):Z% <config_access_log_format_filter_state>`.
