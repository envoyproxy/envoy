.. _well_known_filter_state:

Well Known Filter State Objects
===============================

The following lists the filter state object keys used by the Envoy extensions to programmatically modify their behavior:

``envoy.network.upstream_server_name``
  Sets the transport socket option to override the `SNI <https://en.wikipedia.org/wiki/Server_Name_Indication>`_ in
  the upstream connections. Accepts a host name as a constructor, e.g. "lyft.com".

``envoy.network.application_protocols``
  Sets the transport socket option to override the `ALPN <https://en.wikipedia.org/wiki/Application-Layer Protocol
  Negotiation>`_ list in the upstream connections. This setting takes precedence over the upstream cluster configuration.
  Accepts a comma-separated list of protocols as a constructor, e.g. "h2,http/1.1".

``envoy.network.upstream_subject_alt_names``
  Enables additional verification of the upstream peer certificate SAN names. Both the
  :ref:`default certificate validator <envoy_v3_api_msg_extensions.transport_sockets.tls.v3.CertificateValidationContext>`
  and the :ref:`SPIFFE certificate validator <envoy_v3_api_msg_extensions.transport_sockets.tls.v3.SPIFFECertValidatorConfig>`
  support this. Accepts a comma-separated list of SAN names as a constructor.

``envoy.tcp_proxy.cluster``
  :ref:`TCP proxy <config_network_filters_tcp_proxy>` dynamic cluster name selection on a per-connection basis. Accepts
  a cluster name as a constructor.

``envoy.udp_proxy.cluster``
  :ref:`UDP proxy <config_udp_listener_filters_udp_proxy>` dynamic cluster name selection on a per-session basis. Accepts
  a cluster name as a constructor.

``envoy.network.transport_socket.original_dst_address``
  :ref:`Original destination cluster <arch_overview_load_balancing_types_original_destination>` dynamic address
  selection. Accepts an `IP:PORT` string as a constructor. Fields:

  * ``ip``: IP address value as a string;
  * ``port``: port value as a number.

``envoy.filters.listener.original_dst.local_ip``
  :ref:`Original destination listener filter <config_listener_filters_original_dst>` destination address selection for
  the internal listeners. Accepts an `IP:PORT` string as a constructor. Fields:

  * ``ip``: IP address value as a string;
  * ``port``: port value as a number.

``envoy.filters.listener.original_dst.remote_ip``
  :ref:`Original destination listener filter <config_listener_filters_original_dst>` source address selection for the
  internal listeners. Accepts an `IP:PORT` string as a constructor. Fields:

  * ``ip``: IP address value as a string;
  * ``port``: port value as a number.

``envoy.filters.listener.original_dst.local_port``
  :ref:`Original destination listener filter <config_listener_filters_original_dst>` destination port
  override for sockets with an IP address. Accepts a port number string as a constructor.

``envoy.upstream.dynamic_host``
  :ref:`Dynamic forward proxy <envoy_v3_api_msg_extensions.clusters.dynamic_forward_proxy.v3.ClusterConfig>` upstream
  host override on a per-connection basis. Accepts a host string as a constructor.

``envoy.upstream.dynamic_port``
  :ref:`Dynamic forward proxy <envoy_v3_api_msg_extensions.clusters.dynamic_forward_proxy.v3.ClusterConfig>` upstream
  port override on a per-connection basis. Accepts a port number string as a constructor.

``envoy.tcp_proxy.disable_tunneling``
  :ref:`TCP proxy tunneling override
  <envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.tunneling_config>` to disable tunneling on a
  per-connection bases. Accepts values "true" and "false".

``envoy.filters.network.http_connection_manager.local_reply_owner``
  Shared filter status for logging which filter config name in the HTTP filter chain sent the local reply.

``envoy.network.transport_socket.http_11_proxy.info``
  Sets per-request HTTP/1.1 proxy information for upstream connections. This is used to inform the http_11_proxy
  transport socket of the proxy information for the upstream connection.
  Accepts a constructor string of the form ``"<target_host:port>,<proxy_ip:port>"``. If ``proxy_ip`` is an IPv6
  address, it must use bracket notation (for example, ``[::1]:15002``). For example:
  ``"example.com:443,127.0.0.1:15002"`` or ``"example.com:443,[::1]:15002"``.

``envoy.tcp_proxy.per_connection_idle_timeout_ms``
  :ref:`TCP proxy idle timeout duration
  <envoy_v3_api_field_extensions.filters.network.tcp_proxy.v3.TcpProxy.idle_timeout>` override on a per-connection
  basis. Accepts a count of milliseconds number string as a constructor. A value of ``0`` disables
  the idle timeout for the connection.

``envoy.ratelimit.hits_addend``
  :ref:`Rate Limit Hits Addend
  <envoy_v3_api_field_service.ratelimit.v3.RateLimitRequest.hits_addend>` override on a per-route basis.
  Accepts a number string as a constructor.

``envoy.geoip``
  :ref:`Network GeoIP filter <config_network_filters_geoip>` stores geolocation lookup results
  in this filter state object. The object contains fields for geographic data such as country,
  city, region, and ASN. Supports serialization for access logging and field-level access. Fields:

  * ``country``: ISO country code;
  * ``city``: city name;
  * ``region``: ISO region code;
  * ``asn``: autonomous system number;
  * ``anon``: anonymization network check result (``true`` or ``false``);
  * ``anon_vpn``: VPN check result (``true`` or ``false``);
  * ``anon_hosting``: hosting provider check result (``true`` or ``false``);
  * ``anon_tor``: TOR exit node check result (``true`` or ``false``);
  * ``anon_proxy``: public proxy check result (``true`` or ``false``);
  * ``isp``: ISP name;
  * ``apple_private_relay``: iCloud Private Relay check result (``true`` or ``false``);
  * ``city_geoname_id``: GeoNames ID of the city;
  * ``latitude``: approximate WGS84 latitude (4 decimal places);
  * ``longitude``: approximate WGS84 longitude (4 decimal places);
  * ``time_zone``: IANA time zone (e.g. ``Europe/London``);
  * ``postal_code``: postal code;
  * ``region_name``: English name of the region;
  * ``region_geoname_id``: GeoNames ID of the region;
  * ``subregion_geoname_id``: GeoNames ID of the subregion;
  * ``country_geoname_id``: GeoNames ID of the country;
  * ``continent_geoname_id``: GeoNames ID of the continent;
  * ``metro_code``: metro/DMA code (US only);
  * ``country_name``: English name of the country.

``envoy.filters.http.mcp.request``
  :ref:`MCP filter <config_http_filters_mcp>` stores parsed MCP (Model Context Protocol) JSON-RPC
  request attributes when ``request_storage_mode`` is set to ``FILTER_STATE`` or
  ``DYNAMIC_METADATA_AND_FILTER_STATE``. The object stores extracted fields from the parsed request.

``envoy.ai.llm_protocol.request``
  Names the request's wire API to the :ref:`AI Protocol Manager <config_http_filters_ai_protocol_manager>`,
  ahead of the route's declaration. Accepts an :ref:`LLMProtocol <envoy_v3_api_enum_type.ai.v3.LLMProtocol>`
  enum-value name as a constructor, e.g. "ANTHROPIC_MESSAGES". Supports field access with
  ``llm_protocol``.

``envoy.ai.model.request``
  The model the request names, as the :ref:`request info AI filter
  <envoy_v3_api_msg_extensions.http.ai_filters.request_info.v3.RequestInfo>` read it from the
  payload or, when the request's binding carries it there, the request path. Accepts a non-empty
  model name as a constructor, e.g. "gpt-4o".

``envoy.ai.llm_protocol.response``
  Names the backend's wire API to the :ref:`transcoder AI filter
  <config_http_ai_filters_transcoder_instructions>` and to response token-usage
  extraction, ahead of the route's ``response`` declaration. Accepts an :ref:`LLMProtocol
  <envoy_v3_api_enum_type.ai.v3.LLMProtocol>` enum-value name as a constructor, e.g.
  "GEMINI_GENERATE_CONTENT". Supports field access with ``llm_protocol``.

``envoy.ai.binding.request``
  The :ref:`binding <config_http_ai_filters_transcoder_instructions>` the
  client's request arrived in, resolved once by the :ref:`AI Protocol Manager
  <config_http_filters_ai_protocol_manager>` and shared with every AI filter (including
  ``schema_validation``, ``request_info``, and the transcoder's ``TO_IR`` leg). Accepts a URI
  pattern (``/...``) or an :ref:`LLMBinding <envoy_v3_api_msg_type.ai.v3.LLMBinding>` in JSON
  (``{...}``) as a constructor.

``envoy.ai.binding.response``
  The :ref:`binding <config_http_ai_filters_transcoder_instructions>` the
  backend expects, which the transcoder's ``FROM_IR`` leg renders into the request's ``:path``
  and applies to its body. Accepts a URI pattern or an :ref:`LLMBinding
  <envoy_v3_api_msg_type.ai.v3.LLMBinding>` in JSON as a constructor.

``envoy.ai.binding.read``
  What the transcoder's ``TO_IR`` leg read from the client's path, set once per stream. Supports
  field access with ``model`` and the names of the path's other variables, e.g. ``location``.

``envoy.ai.model.resolved``
  The model the transcoder sends upstream in place of the one the request names, in the body and
  in the rendered path alike. Accepts a non-empty model name as a constructor, e.g.
  "gemini-2.5-flash".

``envoy.network.network_namespace``
  Contains the value of the downstream connection's Linux network namespace if it differs from the default.

``envoy.network.upstream_bind_override.network_namespace``
  Allows overriding the network namespace on the upstream connections using the :ref:`Linux network
  namespace local address selector
  <envoy_v3_api_msg_extensions.local_address_selectors.filter_state_override.v3.Config>`
  extension. The object should serialize to the network namespace filepath, and the empty string
  value clears the network namespace. This object is expected to be shared from the downstream
  filters with the upstream connections.

``envoy.tls.certificate_mappers.on_demand_secret``
  Allows overriding the certificate to use per-connection using the :ref:`filter state certificate mapper
  <envoy_v3_api_msg_extensions.transport_sockets.tls.cert_mappers.filter_state_override.v3.Config>`.

``envoy.tls.certificate_selectors.on_demand_secret.tenant_id``
  Specifies the trusted value for the tenant ID for the cache control mechanism in the :ref:`on-demand certificate
  selector <envoy_v3_api_msg_extensions.transport_sockets.tls.cert_selectors.on_demand_secret.v3.Config>`. This
  value must be a string, e.g. constructed with the ``envoy.string`` or ``envoy.hashable_string``
  factory.

``envoy.tls.cert_validator.spiffe.workload_trust_domain``
  Specifies per-connection workload trust domain to be used in the :ref:`SPIFFE certificate validator
  <envoy_v3_api_msg_extensions.transport_sockets.tls.v3.SPIFFECertValidatorConfig>`.

Filter state object factories
-----------------------------

The following generic filter state factories can be used to create filter state objects via
configuration with a :ref:`factory lookup key
<envoy_v3_api_field_extensions.filters.common.set_filter_state.v3.FilterStateValue.factory_key>`.

``envoy.string``
  A generic string object factory for creating filter state entries with custom key names.
  Use this as the :ref:`factory_key
  <envoy_v3_api_field_extensions.filters.common.set_filter_state.v3.FilterStateValue.factory_key>`
  when your ``object_key`` is a custom name not listed in this document.

  Example configuration:

  .. yamlinclude:: _include/well-known-filter-state-factories.yaml
      :path:
         static_resources.listeners[name=listener_0]
         filter_chains[0]
         filters[name=envoy.filters.network.http_connection_manager]
         typed_config.http_filters[name=envoy.filters.http.set_filter_state]
         typed_config.on_request_headers[object_key=my.custom.key]

  This creates a filter state entry named ``my.custom.key`` containing the string ``my-value``.
  The value can be accessed in access logs using ``%FILTER_STATE(my.custom.key)%``.

``envoy.hashable_string``
  Same as ``envoy.string`` but supports connection pool hashing when :ref:`shared with the upstream
  <arch_overview_advanced_filter_state_sharing>`. Please use with care as it can lead to significant
  increase in the number of upstream connections when used with HTTP upstreams.

``envoy.uuid``
  A factory for objects holding a random version 4 UUID generated by Envoy using a cryptographically
  secure random number generator. The input value is ignored, so the UUID cannot be influenced by
  the request data. When :ref:`shared with the upstream <arch_overview_advanced_filter_state_sharing>`,
  the full 128-bit UUID is added to the upstream connection pool key, which guarantees that the
  stream uses a dedicated upstream connection, for example, a dedicated tunnel connection to an
  internal listener for each terminated ``CONNECT`` request. The canonical string form of the UUID
  can be accessed in access logs using ``%FILTER_STATE(<object_key>:PLAIN)%``.

  Example configuration:

  .. code-block:: yaml

    object_key: my.tunnel.id
    factory_key: envoy.uuid
    format_string:
      text_format_source:
        inline_string: ""
    shared_with_upstream: ONCE

``envoy.bool``
  A generic boolean object factory for creating filter state entries with boolean values.
  Accepts the following case-insensitive values: ``true``, ``t``, ``yes``, ``y``, ``1`` for true;
  ``false``, ``f``, ``no``, ``n``, ``0`` for false. Invalid values are rejected and do not create
  a filter state object.

  Example configuration:

  .. yamlinclude:: _include/well-known-filter-state-factories.yaml
      :path:
         static_resources.listeners[name=listener_0]
         filter_chains[0]
         filters[name=envoy.filters.network.http_connection_manager]
         typed_config.http_filters[name=envoy.filters.http.set_filter_state]
         typed_config.on_request_headers[object_key=my.custom.gate]

``envoy.network.ip``
  A factory to create IP addresses from ``IPv4`` and ``IPv6`` address strings.


Filter state object fields
--------------------------

The filter state object fields can be used in the format strings. For example,
the following format string references the port number in the original
destination cluster filter state object:

.. code-block:: none

  %FILTER_STATE(envoy.network.transport_socket.original_dst_address:FIELD:port)%
