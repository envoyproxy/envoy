Fixed a division by zero in the adaptive concurrency filter's gradient controller, which crashes
Envoy on x86-64, when the runtime key
``adaptive_concurrency.gradient_controller.min_rtt_calc_interval_ms`` was set to ``0`` and jitter
was enabled. With jitter disabled, the same value made the controller recalculate the minRTT back to
back. A runtime value of ``0`` is now ignored and the configured
:ref:`interval <envoy_v3_api_field_extensions.filters.http.adaptive_concurrency.v3.GradientControllerConfig.MinimumRTTCalculationParams.interval>`
is used.
