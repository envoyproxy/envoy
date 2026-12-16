Added experimental :ref:`on_demand_config.initial_resources
<envoy_v3_api_field_config.route.v3.Vhds.OnDemandConfig.initial_resources>` to
:ref:`Vhds <envoy_v3_api_msg_config.route.v3.Vhds>`, which lists the initial virtual host resource
names or ``<prefix>/*`` collections (prefixed with ``<route_config_name>/`` by Envoy) that the VHDS
Delta xDS subscription subscribes to in its initial request. When ``on_demand_config`` is set
explicitly, ``initial_resources`` must be non-empty and its elements must be unique, and a resource
name must not overlap with a configured ``<prefix>/*`` collection. If ``*`` is configured, it must
be the only element and the subscription uses wildcard semantics. When ``on_demand_config`` is
unset, VHDS keeps starting with an empty resource list.
