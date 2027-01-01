Added the optional ``envoy_dynamic_module_on_network_filter_drain_started`` network filter event
and the ``envoy_dynamic_module_callback_network_filter_should_drain_close`` and
``envoy_dynamic_module_callback_network_filter_get_proactive_drain_delay_ms`` ABI callbacks, so a
dynamic-module network filter learns when its connection starts draining and can close it at the
end of an exchange, or after a spread delay while it is idle. The event is delivered once per
connection from the worker's dispatcher, after the module has seen the new connection, and only
while ``envoy.reloadable_features.use_connection_event_drain`` is on. ``should_drain_close``
returns the HTTP connection manager's drain decision, which ramps over the first half of the drain
time rounded up to whole seconds, without its keep-alive disabling under overload. The delay is the
one the HTTP connection manager uses to drain idle connections proactively. The Rust SDK exposes
them as ``NetworkFilter::on_drain_started``, ``EnvoyNetworkFilter::should_drain_close`` and
``EnvoyNetworkFilter::get_proactive_drain_delay``.
