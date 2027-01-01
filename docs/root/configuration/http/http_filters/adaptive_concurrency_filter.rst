.. _config_http_filters_adaptive_concurrency:

Adaptive Concurrency
====================

* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.filters.http.adaptive_concurrency.v3.AdaptiveConcurrency``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.http.adaptive_concurrency.v3.AdaptiveConcurrency>` for details on each configuration parameter.

Overview
--------
The adaptive concurrency filter dynamically adjusts the allowed number of requests that can be
outstanding (concurrency) to all hosts in a given cluster at any time. Concurrency values are
calculated using latency sampling of completed requests and comparing the measured samples in a time
window against the expected latency for hosts in the cluster.

Concurrency Controllers
-----------------------
Concurrency controllers implement the algorithm responsible for making forwarding decisions for each
request and recording latency samples to use in the calculation of the concurrency limit.

Gradient Controller
~~~~~~~~~~~~~~~~~~~
The gradient controller makes forwarding decisions based on a periodically measured ideal round-trip
time (minRTT) for an upstream.

:ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.http.adaptive_concurrency.v3.GradientControllerConfig>`

Calculating the minRTT
^^^^^^^^^^^^^^^^^^^^^^

The minRTT is periodically measured by pinning the concurrency limit to the configured
``min_concurrency`` and measuring the latency under these ideal conditions. The calculation is also
triggered in scenarios where the concurrency limit is determined to be the minimum configured value
for 5 consecutive sampling windows. The length of this minRTT calculation window is variable
depending on the number of requests the filter is configured to aggregate to represent the expected
latency of an upstream.

The window ends once ``request_count`` requests have completed, so ``request_count`` should be several
times ``min_concurrency``. If the two values are close, the window can end while the slower requests are
still outstanding. The measured percentile is then too low, and the filter may block requests to an
upstream that is not overloaded. The effect grows with the variance of the upstream's latency. A larger
``request_count`` makes the measurement window longer. If the upstream has rare, very slow requests, a
larger ``request_count`` may not be enough on its own; raising ``min_concurrency_limit`` towards the
upstream's normal concurrency also helps.

A configurable *jitter* value is used to randomly delay the start of the minRTT calculation window
by some amount of time. This is not necessary and can be disabled; however, it is recommended to
prevent all hosts in a cluster from being in a minRTT calculation window (and having a concurrency
limit of 3 by default) at the same time. The jitter helps negate the effect of the minRTT
calculation on the downstream success rate if retries are enabled.

It is possible that there is a noticeable increase in request 503s during the minRTT measurement
window because of the potentially significant drop in the concurrency limit. This is expected and it
is recommended to enable retries for resets/503s. To reduce the impact of minRTT measurements while
still allowing the controller to clamp more aggressively during overload, configure
``min_concurrency_limit`` separately from ``min_concurrency``.

.. note::

    It is recommended to use :ref:`the previous_hosts retry predicate
    <arch_overview_http_retry_plugins>`. Due to the minRTT recalculation jitter, it's unlikely that
    all hosts in the cluster will be in a minRTT calculation window, so retrying on a different host
    in the cluster will have a higher likelihood of success in this scenario.

Once calculated, the minRTT is then used in the calculation of a value referred to as the
*gradient*.

Minimum Concurrency Limit
^^^^^^^^^^^^^^^^^^^^^^^^^
The calculated concurrency limit will not be reduced below the configured minimum concurrency limit.
If ``min_concurrency_limit`` is not configured, this lower bound defaults to the minRTT calculation
concurrency to preserve the historical behavior where ``min_concurrency`` controlled both values.

When configured separately, ``min_concurrency`` controls the concurrency used while measuring
minRTT, and ``min_concurrency_limit`` controls how far the controller can clamp the calculated
concurrency limit during normal operation. If the current concurrency limit is already lower than
the minRTT calculation concurrency when a minRTT measurement starts, the controller will keep the
lower current limit rather than raising it for the measurement window.

The Gradient
^^^^^^^^^^^^
The gradient is calculated using summarized sampled request latencies (sampleRTT):

.. math::

    gradient = \frac{minRTT + B}{sampleRTT}

This gradient value has a useful property, such that it decreases as the sampled latencies increase.
Notice that *B*, the buffer value added to the minRTT, allows for normal variance in the sampled
latencies by requiring the sampled latencies the exceed the minRTT by some configurable threshold
before decreasing the gradient value.

The buffer will be a percentage of the measured minRTT value whose value is modified via the buffer field in the :ref:`minRTT calculation parameters <envoy_v3_api_msg_extensions.filters.http.adaptive_concurrency.v3.GradientControllerConfig.MinimumRTTCalculationParams>`. The buffer is calculated as follows:

.. math::

    B = minRTT * buffer_{pct}

The gradient value is then used to update the concurrency limit via:

.. math::

    limit_{new} = gradient * limit_{old} + headroom

Concurrency Limit Headroom
^^^^^^^^^^^^^^^^^^^^^^^^^^
The headroom value is necessary as a driving factor to increase the concurrency limit when the
sampleRTT is in the same ballpark as the minRTT. This value must be present in the limit
calculation, since it forces the concurrency limit to increase until there is a deviation from the
minRTT latency. In the absence of a headroom value, the concurrency limit could potentially stagnate
at an unnecessary small value if the sampleRTT and minRTT are close to each other.

Because the headroom value is so necessary to the proper function for the gradient controller, the
headroom value is unconfigurable and pinned to the square-root of the concurrency limit.

EWMA Controller
~~~~~~~~~~~~~~~
The :ref:`EWMA controller
<envoy_v3_api_msg_extensions.filters.http.adaptive_concurrency.v3.EwmaControllerConfig>` is a
separate, opt-in alternative to the gradient controller. It learns a baseline from completed
requests without temporarily reducing concurrency to measure minRTT. This avoids rejecting
healthy traffic during a probe or replacing the baseline with the result of a single unlucky probe.

.. note::

    During sustained overload, the controller can learn a baseline that includes time spent
    waiting in a queue. As the baseline rises, the controller may raise the concurrency limit
    to ``max_concurrency_limit`` while the upstream is still overloaded. If the upstream is
    already at capacity, admitting more requests can increase latency without improving throughput.

The controller uses the same RTT percentile (p50 by default) for the baseline and the concurrency
limit. If fewer than ten requests complete in a window, the controller pools samples across
windows until it has at least ten completions. This lets the limit grow even when a slow upstream
cannot complete ten requests per window. Once a partial batch is 30s old, the controller discards
it in the first window whose peak in-flight count falls below half the estimated limit. This
keeps samples while long requests occupy the available slots, even above the minimum limit.
A window with ten or more completions always replaces a partial batch.

The baseline starts as the mean of the first ``warmup_windows`` qualifying percentiles (default
10). Subsequent observations move it towards the sample with weight :math:`1 - 2^{-\Delta t / H}`,
where :math:`H` is the configured half-life (default 300s) and :math:`\Delta t` is the total
duration of the nonempty windows contributing to the observation. Cancelled requests contribute
to the in-flight count while active. Only completed requests contribute RTT samples.

The limit update adapts the stabilizing mechanisms from
`Netflix Gradient2Limit
<https://github.com/Netflix/concurrency-limits/blob/main/concurrency-limits-core/src/main/java/com/netflix/concurrency/limits/limit/Gradient2Limit.java>`_:

* After warmup, use one-thirtieth of the configured half-life (10s by default) while the baseline
  exceeds twice the sample RTT. This lets the baseline fall quickly after a prolonged slowdown.
  If it reaches twice the sample RTT during an observation, the ordinary half-life applies to the
  remaining time covered by that observation.
* Add the relative buffer to the baseline and divide by the sample
  RTT. Clamp this gradient to [0.5, 1.0].
* For each qualifying RTT observation, update the limit only if the peak in-flight count in the
  current window reaches half the estimated limit. Even when RTT samples span multiple windows,
  only the latest window's peak counts. Each window starts with the requests still in flight.
* The target is the current estimate times the gradient plus headroom. Headroom is
  25% of the current estimate, up to four requests. For example, at a limit of 4 and a gradient
  of 0.5, the target is 3 rather than 6, so the controller can reduce a small limit under load.
  Move 20% of the way towards the target and clamp to the configured concurrency bounds. Keep the
  fractional estimate across windows; use its integer part for admission.

Limitations
-----------
The adaptive concurrency filter's control loop relies on latency measurements
and adjustments to the concurrency limit based on those measurements. Because of
this, the filter must operate in conditions where it has full control over
request concurrency. This means that:

    1. The filter works as intended in the filter chain for a local cluster.

    2. The filter must be able to limit the concurrency for a cluster. This means
       there must not be requests destined for a cluster that are not decoded by
       the adaptive concurrency filter.

Example Configuration
---------------------
An example filter configuration can be found below. Not all fields are required and many of the
fields can be overridden via runtime settings.

.. yamlinclude:: _include/adaptive-concurrency-filter.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.adaptive_concurrency]

The above configuration can be understood as follows:

* Gather latency samples for a time window of 100ms. When entering a new window, summarize the
  requests (sampleRTT) and update the concurrency limit using this sampleRTT.
* When calculating the sampleRTT, use the p90 of all sampled latencies for that window.
* The calculated concurrency limit will not be reduced below 25.
* Recalculate the minRTT every 60s and add a jitter (random delay) of 0s-6s to the start of the
  minRTT recalculation. The delay is dictated by the jitter value.
* Pin concurrency to 50 while calculating minRTT, collect 500 request samples, and use the p90 to
  summarize them.
* The filter is enabled by default.

To use the EWMA controller instead, replace the ``gradient_controller_config`` block with:

.. code-block:: yaml

  ewma_controller_config:
    half_life: 300s
    concurrency_update_interval: 3s
    min_concurrency_limit: 4
    initial_concurrency: 200
    max_concurrency_limit: 200
    buffer: {value: 50}

An empty ``ewma_controller_config: {}`` also selects this controller with all defaults. Existing
gradient configurations do not opt in. The gradient controller's probe settings and runtime keys
do not apply to the EWMA controller.

.. note::

    It is recommended that the adaptive concurrency filter come after the healthcheck filter in the
    filter chain to prevent latency sampling of health checks. If health check traffic is sampled,
    it could potentially affect the accuracy of the minRTT measurements.

Runtime
-------

The adaptive concurrency filter supports the following runtime settings:

adaptive_concurrency.enabled
    Overrides whether the adaptive concurrency filter will use the concurrency controller for
    forwarding decisions. If set to ``false``, the filter will be a no-op. Defaults to what is
    specified for ``enabled`` in the filter configuration.

adaptive_concurrency.gradient_controller.min_rtt_calc_interval_ms
    Overrides the interval in which the ideal round-trip time (minRTT) will be recalculated.

adaptive_concurrency.gradient_controller.min_rtt_aggregate_request_count
    Overrides the number of requests sampled for calculation of the minRTT.

adaptive_concurrency.gradient_controller.jitter
    Overrides the random delay introduced to the minRTT calculation start time. A value of ``10``
    indicates a random delay of 10% of the configured interval. The runtime value specified is
    clamped to the range [0,100].

adaptive_concurrency.gradient_controller.sample_rtt_calc_interval_ms
    Overrides the interval in which the concurrency limit is recalculated based on sampled latencies.

adaptive_concurrency.gradient_controller.max_concurrency_limit
    Overrides the maximum allowed concurrency limit.

adaptive_concurrency.gradient_controller.min_rtt_buffer
    Overrides the padding added to the minRTT when calculating the concurrency limit.

adaptive_concurrency.gradient_controller.sample_aggregate_percentile
    Overrides the percentile value used to represent the collection of latency samples in
    calculations. A value of ``95`` indicates the 95th percentile. The runtime value specified is
    clamped to the range [0,100].

adaptive_concurrency.gradient_controller.min_concurrency
    Overrides the concurrency that is pinned while measuring the minRTT. If
    ``min_concurrency_limit`` is not configured, this value is also used as the minimum calculated
    concurrency limit.

adaptive_concurrency.gradient_controller.min_concurrency_limit
    Overrides the minimum calculated concurrency limit. This does not affect the concurrency that is
    pinned while measuring the minRTT.

Statistics
----------
The adaptive concurrency filter outputs statistics in the
*http.<stat_prefix>.adaptive_concurrency.* namespace. The :ref:`stat prefix
<envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.stat_prefix>`
comes from the owning HTTP connection manager. Statistics are specific to the concurrency
controllers.

Gradient Controller Statistics
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
The gradient controller uses the namespace
*http.<stat_prefix>.adaptive_concurrency.gradient_controller*.

.. csv-table::
  :header: Name, Type, Description
  :widths: auto

  rq_blocked, Counter, Total requests that were blocked by the filter.
  min_rtt_calculation_active, Gauge, Set to 1 if the controller is in the process of a minRTT calculation. 0 otherwise.
  concurrency_limit, Gauge, The current concurrency limit.
  gradient, Gauge, The current gradient value multiplied by 1000 (values will range between 500 and 2000).
  burst_queue_size, Gauge, The current headroom value in the concurrency limit calculation.
  min_rtt_msecs, Gauge, The current measured minRTT value.
  sample_rtt_msecs, Gauge, The current measured sampleRTT aggregate.

EWMA Controller Statistics
~~~~~~~~~~~~~~~~~~~~~~~~~~
The EWMA controller uses the namespace *http.<stat_prefix>.adaptive_concurrency.ewma_controller*.

.. csv-table::
  :header: Name, Type, Description
  :widths: auto

  rq_blocked, Counter, Total requests rejected by this controller.
  concurrency_limit, Gauge, The current integer admission limit.
  gradient, Gauge, The latest buffered baseline to sample ratio bounded between 0.5 and 1.0 and multiplied by 1000.
  baseline_rtt_msecs, Gauge, The learned long-term RTT baseline in milliseconds.
  sample_rtt_msecs, Gauge, The configured percentile of the latest qualifying RTT observation in milliseconds.
