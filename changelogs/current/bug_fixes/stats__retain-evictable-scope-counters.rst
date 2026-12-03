Fixed counters of evictable stats scopes (for example, the ones created lazily by the
``envoy.access_loggers.stats`` access logger without a ``sharing_name``) being deleted, with their
values, when the scope was destroyed after a listener update and the replacement scope had not
looked them up yet. The counters of a destroyed evictable scope are now kept until an eviction sweep
finds them unused, so a replacement scope continues from their values. This requires eviction to be
configured in the bootstrap, with
:ref:`stats_eviction_interval <envoy_v3_api_field_config.bootstrap.v3.Bootstrap.stats_eviction_interval>`
or a non-zero
:ref:`runtime_stats_eviction_interval <envoy_v3_api_field_config.bootstrap.v3.Bootstrap.runtime_stats_eviction_interval>`.
This change can be reverted by setting the runtime guard
``envoy.reloadable_features.retain_evictable_scope_stats_until_eviction`` to ``false``.
