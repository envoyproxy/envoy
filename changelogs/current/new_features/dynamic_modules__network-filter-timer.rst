dynamic modules: added a per-filter timer to the network filter ABI
(``envoy_dynamic_module_callback_network_filter_timer_new``, ``..._timer_enable``, ``..._timer_disable``,
``..._timer_enabled`` and ``..._timer_delete``) together with ``envoy_dynamic_module_on_network_filter_timer_fired``.
A module creates timers on the connection's worker thread. The Rust SDK exposes them as
``EnvoyNetworkFilter::new_timer`` and ``NetworkFilter::on_timer_fired``.
