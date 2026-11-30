Fixed tags, from the :option:`--stats-tag` command line option and from
:ref:`stats_tags <envoy_v3_api_field_config.metrics.v3.StatsConfig.stats_tags>` with a
:ref:`fixed_value <envoy_v3_api_field_config.metrics.v3.TagSpecifier.fixed_value>`, are now global
tags of the stats store instead of being extracted into every stat. The stats sinks and the admin
``/stats/prometheus`` endpoint add them to every metric they export, which saves the memory and CPU
of storing them in each stat. This changes the exported tags as follows:

* Stats created with explicit tags now get the fixed tags. This includes the stats of the stats
  access logger, labeled dynamic module metrics, and all stats when
  ``envoy.reloadable_features.enable_stats_explicit_tags`` is enabled.
* The fixed tags are listed before each metric's own tags. Previously some extracted tags, such as
  ``envoy.response_code``, came before them. The OpenTelemetry stats sink still sorts its
  attributes.
* A metric's own tag takes precedence over a fixed tag with the same name. Previously the per
  endpoint metrics could report both.
* For a repeated tag name, the first fixed tag wins, so a command line tag takes precedence over a
  ``fixed_value`` tag with the same name, as before.
* Fixed tags no longer appear in the tags read from a stat object. Dynamic module stats sinks and
  Wasm stats filter plugins still see them in each metric's tags. The TCP statsd, hystrix and Wasm
  stats sinks, which do not export tags, ignore them.
* During a hot restart from an older Envoy version, a stat with explicit tags that the child
  inherits from the parent keeps any fixed tags the parent stored in it, and those take precedence
  over the global tags with the same name until the stat is recreated.

For C++ extensions, ``Stats::Sink::flush()`` and ``Stats::Sink::onHistogramComplete()`` now take
the global tags as an extra argument, ``Stats::Store::fixedTags()`` is replaced by
``Stats::Store::globalTags()``, ``Stats::TagProducer::produceTags()`` no longer returns the fixed
tags, and ``Stats::TagExtractorFixedImpl`` is removed. Out-of-tree stats sinks must be updated.
