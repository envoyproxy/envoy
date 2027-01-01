Fixed the adaptive concurrency filter's gradient controller setting its concurrency limit to ``0``
until Envoy restarts or the filter is reconfigured, when the runtime key
``adaptive_concurrency.gradient_controller.min_concurrency`` was set to ``0`` while the minRTT was
measured. A runtime value of ``0`` for ``min_concurrency``, ``min_concurrency_limit``,
``max_concurrency_limit``, ``min_rtt_aggregate_request_count`` or ``sample_rtt_calc_interval_ms``
is now ignored and the configured value is used. For the first four, so is a value too large for 32
bits, which was truncated (``4294967296`` became ``0``).
