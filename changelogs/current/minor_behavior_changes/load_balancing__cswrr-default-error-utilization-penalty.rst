Fixed :ref:`ClientSideWeightedRoundRobin
<envoy_v3_api_msg_extensions.load_balancing_policies.client_side_weighted_round_robin.v3.ClientSideWeightedRoundRobin>`
to default :ref:`error_utilization_penalty
<envoy_v3_api_field_extensions.load_balancing_policies.client_side_weighted_round_robin.v3.ClientSideWeightedRoundRobin.error_utilization_penalty>`
to ``1.0`` when unset, matching the API documentation, instead of ``0.0``, and checked that
resolved utilization is positive before applying the error penalty (so reports with zero
utilization and positive ``eps`` are ignored). Only endpoints whose ORCA reports set a positive
``eps`` are affected. To keep the previous behavior permanently, explicitly set
``error_utilization_penalty: 0`` in the policy configuration. The default change can also be
temporarily reverted by setting runtime guard
``envoy.reloadable_features.cswrr_default_error_utilization_penalty`` to ``false``.
