The stats store now uses the explicit-tags logic by default: the tags of a stat are the ones
supplied by the code that creates it, and scope-level tags are propagated onto every stat, instead
of being re-extracted from the flat stat name with the default tag extraction regexes. This applies
only when the stats configuration carries no custom tag extraction rules, that is when
:ref:`stats_tags <envoy_v3_api_field_config.metrics.v3.StatsConfig.stats_tags>` is empty and
:ref:`use_all_default_tags <envoy_v3_api_field_config.metrics.v3.StatsConfig.use_all_default_tags>`
is left at its default of ``true``; any other stats configuration keeps the legacy tag extraction
logic. Stats tags with a ``fixed_value`` do not count as custom rules, since they are added at
export time. The flat stat names are the same in both modes, and in most cases so are the
tag-extracted names and the tags, with these differences:

* A tag value that contains dots is kept whole. For example, for a cluster named
  ``backend.default.svc``, the ``envoy.cluster_name`` tag is now ``backend.default.svc`` and the
  tag-extracted name is ``cluster.upstream_cx_total``, where the default regexes gave ``backend``
  and ``cluster.default.svc.upstream_cx_total``. The same applies to other tag values with dots,
  such as a certificate named ``example.com``: its expiry gauge now has the tag ``example.com``
  under ``listener.ssl.certificate.expiration_unix_time_seconds``, where it had the tag
  ``example`` under ``listener.ssl.certificate.com.expiration_unix_time_seconds``, so alerts on
  the old name need updating.
* The tags of a stat are listed with the tags of its scope first, so the labels of the admin
  ``/stats/prometheus`` endpoint may come in a different order.
* The default tag extraction regexes are not applied to a stat that has tags from its scope or its
  own, so a part of its name that a regex would extract, such as a trailing ``_rq_503``, is no
  longer turned into a tag.

The mode is chosen once at startup and can be reverted by setting the runtime guard
``envoy.restart_features.enable_stats_explicit_tags`` to ``false``. This guard can **only** be
overridden in a
:ref:`static layer <envoy_v3_api_field_config.bootstrap.v3.RuntimeLayer.static_layer>` of the
:ref:`layered runtime <envoy_v3_api_field_config.bootstrap.v3.Bootstrap.layered_runtime>`: the
mode is chosen before the runtime is loaded, so values set in disk, admin or RTDS layers have no
effect, and an error is logged if they set it to a different value. A hot restart across the
switch keeps the tags of the parent's mode on the stats the parent passes on, and later hot
restarts keep them too, so a cold restart is needed to apply the switch to every stat. This guard
replaces ``envoy.reloadable_features.enable_stats_explicit_tags``.
