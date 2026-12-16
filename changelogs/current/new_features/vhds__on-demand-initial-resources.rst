Added experimental :ref:`on_demand_config <envoy_v3_api_field_config.route.v3.Vhds.on_demand_config>`
(:ref:`OnDemandConfig <envoy_v3_api_msg_config.core.v3.OnDemandConfig>`) to
:ref:`Vhds <envoy_v3_api_msg_config.route.v3.Vhds>`, allowing operators to specify unique
:ref:`initial_resources <envoy_v3_api_field_config.core.v3.OnDemandConfig.initial_resources>`
(every entry, including ``*``, is prefixed with ``<route_config_name>/``) for the initial VHDS
Delta xDS request. When ``on_demand_config`` is set explicitly, ``initial_resources`` must be
non-empty and ``*`` must be the only element if present. When ``on_demand_config`` is unset, VHDS
keeps starting with an empty resource list.
