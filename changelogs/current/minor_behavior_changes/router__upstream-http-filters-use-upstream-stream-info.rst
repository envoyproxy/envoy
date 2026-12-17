Upstream HTTP filters now receive the per-attempt upstream ``StreamInfo`` (backed by
``Router::UpstreamFilterState``) instead of the downstream ``StreamInfo``, isolating
``LifeSpan::FilterChain`` filter state and stream flags across retry and hedged attempts while
committing the winning attempt's state back to downstream. This behavior can be temporarily
reverted by setting the runtime flag
``envoy.reloadable_features.upstream_http_filters_use_upstream_stream_info`` to ``false``.
