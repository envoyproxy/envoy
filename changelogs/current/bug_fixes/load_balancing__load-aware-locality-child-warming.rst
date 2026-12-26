Fixed the :ref:`load_aware_locality <envoy_v3_api_msg_extensions.load_balancing_policies.load_aware_locality.v3.LoadAwareLocality>`
load balancing policy loading its ``endpoint_picking_policy`` without the cluster's upstream
context. An endpoint-picking child that registers an init target, such as a dynamic module, now
holds cluster warming.
