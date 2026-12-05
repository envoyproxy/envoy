.. _arch_overview_statistics:

Statistics
==========

One of the primary goals of Envoy is to make the network understandable. Envoy emits a large number
of statistics depending on how it is configured. Generally the statistics fall into three categories:

* **Downstream**: Downstream statistics relate to incoming connections/requests. They are emitted by
  listeners, the HTTP connection manager, the TCP proxy filter, etc.
* **Upstream**: Upstream statistics relate to outgoing connections/requests. They are emitted by
  connection pools, the router filter, the TCP proxy filter, etc.
* **Server**: Server statistics describe how the Envoy server instance is working. Statistics like
  server uptime or amount of allocated memory are categorized here.

A single proxy scenario typically involves both downstream and upstream statistics. The two types
can be used to get a detailed picture of that particular network hop. Statistics from the entire
mesh give a very detailed picture of each hop and overall network health. The statistics emitted are
documented in detail in the operations guide.

As of the v2 API, Envoy has the ability to support custom, pluggable sinks. :ref:`A
few standard sink implementations<envoy_v3_api_msg_config.metrics.v3.StatsSink>` are included in Envoy.
Some sinks also support emitting statistics with tags/dimensions.

Within Envoy and throughout the documentation, statistics are identified by a canonical string
representation. The dynamic portions of these strings are stripped to become tags. Users can
configure this behavior via :ref:`the Tag Specifier configuration <envoy_v3_api_msg_config.metrics.v3.TagSpecifier>`.

.. note::

  When no custom tag extraction rules are configured, that is when
  :ref:`stats_tags <envoy_v3_api_field_config.metrics.v3.StatsConfig.stats_tags>` is empty and
  :ref:`use_all_default_tags
  <envoy_v3_api_field_config.metrics.v3.StatsConfig.use_all_default_tags>` is left at its default
  of ``true`` (stats tags with a ``fixed_value`` are allowed, as they are added at export time),
  Envoy takes the tags of a statistic from the code that creates it instead of
  extracting them from the canonical string. The canonical strings are the same, and so are the
  tags in most cases, with these differences:

  * A tag value that contains dots is kept whole, e.g. the cluster name tag of a cluster named
    ``backend.default.svc`` is ``backend.default.svc`` rather than ``backend``, and the expiry
    gauge of a certificate named ``example.com`` is
    ``listener.ssl.certificate.expiration_unix_time_seconds`` with the tag ``example.com`` rather
    than ``listener.ssl.certificate.com.expiration_unix_time_seconds`` with the tag ``example``.
  * The tags of a statistic are listed with the tags of its scope first, so Prometheus labels may
    come in a different order.
  * The default tag extraction rules are not applied to a statistic that already has tags from its
    scope or its own, so a part of its name such as a trailing ``_rq_503`` is not turned into a
    tag.

  This is controlled by the ``envoy.restart_features.enable_stats_explicit_tags`` runtime guard,
  which is read once at startup, before the runtime is loaded. It can **only** be overridden in a
  :ref:`static layer <envoy_v3_api_field_config.bootstrap.v3.RuntimeLayer.static_layer>` of the
  :ref:`layered runtime <envoy_v3_api_field_config.bootstrap.v3.Bootstrap.layered_runtime>`; values
  set in disk, admin or RTDS layers have no effect, and an error is logged if they differ. After a
  hot restart, the stats passed on by the parent keep the tags of the parent's mode, so a cold
  restart is needed to switch the mode of every stat. For example, to fall back to extracting tags
  from the canonical string:

  .. code-block:: yaml

    layered_runtime:
      layers:
      - name: static_layer
        static_layer:
          envoy.restart_features.enable_stats_explicit_tags: false

Envoy emits three types of values as statistics:

* **Counters**: Unsigned integers that only increase and never decrease. E.g., total requests.
* **Gauges**: Unsigned integers that both increase and decrease. E.g., currently active requests.
* **Histograms**: Unsigned integers that are part of a stream of values that are then aggregated by
  the collector to ultimately yield summarized percentile values. E.g., upstream request time.

Internally, counters and gauges are batched and periodically flushed to improve performance.
Histograms are written as they are received. Note: what were previously referred to as timers have
become histograms as the only difference between the two representations was the units.

* :ref:`v3 API reference <envoy_v3_api_field_config.bootstrap.v3.Bootstrap.stats_sinks>`.
