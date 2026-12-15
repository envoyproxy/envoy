RDS updates now reuse the deterministic serialized ``RouteConfiguration`` bytes computed during
change detection instead of re-serializing, and skip deep-copying ``RouteConfiguration`` unless
VHDS virtual hosts must be merged. This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.rds_reuse_serialized_route_config`` to ``false``.
