Fixed the OpenTelemetry stat sink exporting counter and gauge values above ``INT64_MAX`` as negative
integers. The OTLP ``as_int`` field is signed, so a large counter (or a large delta, or the sum of
the values of several stats that are aggregated into one metric) was exported as a negative value
for a monotonic sum, which consumers reject or reset to zero. These values are now exported as
``as_double``, with a loss of precision above 2^53. This change can be reverted by setting the
runtime guard ``envoy.reloadable_features.otlp_stat_sink_large_values_as_double`` to ``false``.
