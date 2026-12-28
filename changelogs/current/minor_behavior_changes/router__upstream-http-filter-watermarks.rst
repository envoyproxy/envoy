Upstream HTTP filters subscribed to ``UpstreamWatermarkCallbacks`` or
``DownstreamWatermarkCallbacks`` now receive request- and response-direction backpressure
notifications, and ``upstream_flow_control_paused_reading_total`` /
``upstream_flow_control_resumed_reading_total`` are no longer charged for deferred downstream
high watermarks on discarded attempts (such as retried, redirected, or losing hedged responses)
or header-only responses. This upstream propagation and counter behavior can be temporarily
reverted by setting runtime guard
``envoy.reloadable_features.upstream_filter_manager_watermark_propagation`` to ``false``.
Separately, nested watermark callbacks and catch-up callbacks from reentrant subscriptions
triggered inside a watermark callback in ``Http::FilterManager`` (including downstream HTTP
streams) are now delivered after the active callback returns rather than inline; this delivery
ordering change is not controlled by the runtime guard.
