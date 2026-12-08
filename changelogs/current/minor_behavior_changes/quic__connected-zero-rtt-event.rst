QUIC server connections now raise the ``ConnectedZeroRtt`` connection event to network filters before the
first early-data request stream. This behavior can be reverted by setting
``envoy.reloadable_features.network_rbac_enforce_on_quic`` to ``false``.
