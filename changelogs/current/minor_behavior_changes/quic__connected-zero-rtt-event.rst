QUIC server connections now raise the ``ConnectedZeroRtt`` connection event to network filters before the
first early-data request stream, and a close requested from a ``Connected`` callback runs later in the
same event loop iteration, after quiche finishes the handshake. This behavior can be reverted by setting
``envoy.reloadable_features.quic_network_filter_handshake_events`` to ``false``.
