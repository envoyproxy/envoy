Local replies from upstream HTTP filters via ``sendLocalReply`` now traverse upstream encoder
filters and reach the router. The router applies route ``response_headers_to_add``, routing
cookies, and matching retry policies without penalizing host health, outlier detection, or upstream
stats. Deterministic replies that fail on every attempt now consume configured retries. Downstream
``local_reply_config`` rules and downstream ``onLocalReply()`` callbacks no longer run for them, so
an upstream filter ``400`` no longer closes an HTTP/1 downstream connection. During ``tcp_proxy``
HTTP tunneling, a local reply from an upstream filter now fails the tunnel instead of doing
nothing. Users can set the runtime guard
``envoy.reloadable_features.upstream_filter_local_reply_via_upstream_filter_chain`` to ``false`` to
restore the legacy behavior.
