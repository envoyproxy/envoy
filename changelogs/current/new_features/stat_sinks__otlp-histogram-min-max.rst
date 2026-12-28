The :ref:`OpenTelemetry stat sink <envoy_v3_api_msg_extensions.stat_sinks.open_telemetry.v3.SinkConfig>`
now reports the ``min`` and the ``max`` of the histogram data points that have values. They are
derived from the bounds of the lowest and the highest non-empty bins of Envoy's log-linear
histograms, so they never exclude a recorded value, they are exact for values below 100 and they
otherwise differ from the actual min and max by at most one bin width (about 10% of the value).
