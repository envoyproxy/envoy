Added matching of override hosts by the ``endpoint_id`` of :ref:`internal addresses
<envoy_v3_api_msg_config.core.v3.EnvoyInternalAddress>` to the override host load balancing policy. An override host
given as ``IP:Port`` that is not found as an address now also matches an endpoint such as
``envoy://connect_originate/IP:Port``. For such an endpoint the value written to ``selected_host_key`` is its
``endpoint_id`` instead of the ``envoy://`` address.
