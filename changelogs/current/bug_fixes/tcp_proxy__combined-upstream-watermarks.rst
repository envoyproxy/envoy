Fixed downstream-to-upstream backpressure in TCP tunneling when
``envoy.restart_features.upstream_http_filters_with_tcp_proxy`` is enabled so high watermarks
raised after a valid tunnel response header are forwarded to the upstream stream instead of being
deferred indefinitely.
