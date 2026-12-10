Fixed a bug in :ref:`tcp_proxy <config_network_filters_tcp_proxy>` HTTP CONNECT tunneling where an
HTTP/2 or HTTP/3 CONNECT stream was reset immediately when the downstream connection closed, even
if the downstream side had already finished writing its request and the upstream response was
still pending (e.g. because the request was still flow-control blocked). This discarded any
already-buffered request data and the in-flight response. Envoy now leaves such a stream open and
drains it the same way it already drains a plain TCP upstream connection, subject to the same
``idle_timeout``. A downstream RST (``AbortReset``) is still propagated upstream as a stream
reset and does not enter the drain path when
``envoy.reloadable_features.propagate_downstream_rst_to_upstream`` is enabled (the default);
disabling that runtime flag allows the drain path to run for RST closes as well.
