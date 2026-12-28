Fixed an HTTP dynamic module filter configuration being destroyed on a worker thread when a stream
outlived an ECDS update and released the last reference to it. The worker then ran the module's
``envoy_dynamic_module_on_http_filter_config_destroy`` hook and cancelled the configuration's HTTP
callouts and streams, which belong to the main thread. The configuration is now always destroyed on
the main thread. Also fixed the ``envoy_dynamic_module_on_http_filter_per_route_config_destroy`` hook
being skipped when a worker released a per-route configuration while the server shut down.
