Fixed clean upstream resets truncating responses held by encoder filters, including bandwidth-limited
HTTP/2 CONNECT tunnels. The reset now waits until the response filter chain delivers the complete response.
Upstream encoder filters can drain after a clean reset without retaining a reference to the closed
upstream codec stream.
Per-try and upstream stream-duration timers are stopped while the completed response drains.
This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.filter_manager_defer_no_error_reset`` to false.
