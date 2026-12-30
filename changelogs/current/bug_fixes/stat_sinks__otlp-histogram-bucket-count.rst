Fixed the OpenTelemetry stats sink reporting histograms whose ``bucket_counts`` summed to more than ``count``.
Samples just above the last bucket bound were counted in both the last bucket and the overflow bucket. Also
fixed the overflow bucket of ``Percent`` histograms with custom buckets counting nearly every sample.
