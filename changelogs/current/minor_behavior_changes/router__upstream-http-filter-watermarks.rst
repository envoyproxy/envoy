Upstream HTTP filters subscribed to ``UpstreamWatermarkCallbacks`` or
``DownstreamWatermarkCallbacks`` now receive request- and response-direction backpressure
notifications, and ``upstream_flow_control_paused_reading_total`` /
``upstream_flow_control_resumed_reading_total`` are no longer charged for deferred downstream
high watermarks on discarded attempts (such as retried, redirected, or losing hedged responses)
or header-only responses. This behavioral change can be temporarily reverted by setting runtime
guard ``envoy.reloadable_features.upstream_filter_manager_watermark_propagation`` to ``false``.
