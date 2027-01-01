A hot restart child now selects the worker of a QUIC packet that its parent forwarded with its own connection ID
routing, instead of reusing the parent's worker index. The two can differ if the number of workers or the connection
ID generator changes across the restart. This behavior can be reverted by setting runtime guard
``envoy.reloadable_features.quic_hot_restart_select_forwarded_packet_worker`` to ``false``.
