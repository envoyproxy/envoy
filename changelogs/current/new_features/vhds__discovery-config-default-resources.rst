Added experimental :ref:`discovery_config <envoy_v3_api_field_config.route.v3.Vhds.discovery_config>`
(:ref:`DiscoveryConfig <envoy_v3_api_msg_config.core.v3.DiscoveryConfig>`) to
:ref:`Vhds <envoy_v3_api_msg_config.route.v3.Vhds>`, allowing operators to specify unique
:ref:`default_resources <envoy_v3_api_field_config.core.v3.DiscoveryConfig.default_resources>`
(every entry, including ``*``, is prefixed with ``<route_config_name>/``) that the VHDS Delta xDS
subscription subscribes to by default. When ``discovery_config`` is set explicitly,
``default_resources`` must be non-empty and ``*`` must be the only element if present. When
``discovery_config`` is unset, VHDS keeps starting with an empty resource list.
