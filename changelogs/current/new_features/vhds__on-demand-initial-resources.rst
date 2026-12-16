Added experimental :ref:`on_demand_config.initial_resources
<envoy_v3_api_field_config.route.v3.Vhds.OnDemandConfig.initial_resources>` to
:ref:`Vhds <envoy_v3_api_msg_config.route.v3.Vhds>`, which lists the resource names (for example
``<route_config_name>/<domain>``) that the VHDS Delta xDS subscription subscribes to in its initial
request. When empty or unset, VHDS keeps starting with an empty resource list.
