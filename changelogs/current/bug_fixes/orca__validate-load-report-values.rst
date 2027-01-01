Fixed ORCA load reports with NaN, infinite or negative values being accepted in the JSON and binary
header formats and from the out-of-band reporting stream. Only the ``TEXT`` header format rejected
them. Such a report could give a host the maximum or an undefined weight in the
:ref:`client side weighted round robin <envoy_v3_api_msg_extensions.load_balancing_policies.client_side_weighted_round_robin.v3.ClientSideWeightedRoundRobin>`
load balancing policy. The whole report is now ignored. Negative named metrics and request costs are
still accepted in these formats. This change can be temporarily reverted by setting the runtime guard
``envoy.reloadable_features.orca_validate_load_report`` to ``false``.
