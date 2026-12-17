Fixed the :ref:`load_aware_locality <envoy_v3_api_msg_extensions.load_balancing_policies.load_aware_locality.v3.LoadAwareLocality>`
load balancing policy loading its ``endpoint_picking_policy`` without the cluster's upstream
context, so a child policy that holds cluster warming, such as a dynamic module, now does.
