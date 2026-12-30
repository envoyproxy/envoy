.. _extension_envoy.load_balancing_policies.peak_ewma:

Peak EWMA Load Balancer
========================

* This load balancer should be configured with the type URL ``type.googleapis.com/envoy.extensions.load_balancing_policies.peak_ewma.v3alpha.PeakEwma``.

.. note::

  Peak EWMA is a contrib extension that must be explicitly enabled at Envoy build time.
  See :ref:`install_contrib` for details.

The Peak EWMA (Exponentially Weighted Moving Average) load balancer implements a latency-
and active-requests-aware variant of the Power of Two Choices (P2C) algorithm. It automatically
routes traffic to the best-performing hosts based on real-time latency measurements and
outstanding active requests.

Peak EWMA considers more input data than Envoy's other load balancing algorithms, which enables
it to make superior routing decisions. In the case of a slowdown, it seamlessly moves traffic
away from the affected host.

Peak EWMA is also well-suited for cross-data-center routing: it naturally prefers upstream
hosts in the closest data center, but seamlessly fails over to other data centers during
slowdowns (and fails back when performance recovers).

In scenarios where all upstream hosts have similar request latency, Peak EWMA behaves
equivalently to equal-weighted least request load balancing (using P2C selection).

Envoy records a round-trip time (RTT) sample for each attempt of an upstream HTTP request that the
router sends to a host, and that a TCP proxy tunnel sends when the
``envoy.restart_features.upstream_http_filters_with_tcp_proxy`` runtime flag is on, once the host's
final response headers arrive. The sample runs from when the whole request was sent, or from the
request headers when the response arrives first, until those headers arrive. For a CONNECT or
upgrade request whose body Envoy holds until the host answers, the request headers count as the
whole request. Retried attempts count too. An attempt that ends without final response headers, such
as on a timeout, a reset or a client cancel, records no sample, and neither does traffic that Envoy
does not send as HTTP requests, such as plain TCP proxy connections.

.. important::

  Peak EWMA considers latency and load when making routing decisions. It does **not** handle
  unhealthy hosts or error responses directly. This is especially critical because upstream hosts
  that fast-fail (return errors quickly) may appear to have low latency, causing Peak EWMA to send
  them a greater proportion of traffic — exactly the opposite of what you want. Retried attempts
  count too, so each fast error on a retry also lowers the host's latency.

  Always configure Envoy's :ref:`health checking <arch_overview_health_checking>` and
  :ref:`outlier detection <arch_overview_outlier_detection>` to automatically remove failing
  hosts from the load balancing pool before Peak EWMA makes routing decisions.

Algorithm Overview
------------------

Peak EWMA uses the cost function: ``Cost = RTT_peak_ewma * (active_requests + 1)``

Key characteristics:

* **Latency-sensitive**: Automatically de-prioritizes slow hosts
* **Load-aware**: Considers both latency and current request count
* **O(1) complexity**: Efficient P2C selection scales to large clusters
* **Adaptive**: No manual tuning required, responds to performance changes
* **Health-agnostic**: Operates only on healthy hosts as determined by health checking and outlier detection

Integration with Health Management
----------------------------------

Peak EWMA works in conjunction with Envoy's health management systems:

* **Health Checking**: Only hosts that pass active health checks are considered for load balancing
* **Outlier Detection**: Hosts ejected by outlier detection are automatically excluded from selection
* **Error Handling**: An HTTP error response (4xx/5xx) feeds its latency into the EWMA like any
  other response, since Peak EWMA ignores its status. Outlier detection can eject a host for 5xx
  responses but counts a 4xx as a success

For comprehensive host health management, configure Peak EWMA alongside:

.. yamlinclude:: _include/peak-ewma.yaml
    :path: static_resources.clusters[name=service]
    :emphasize:
       health_checks
       outlier_detection
       load_balancing_policy

Configuration Parameters
------------------------

Peak EWMA supports the following configuration parameters:

**decay_time** (``google.protobuf.Duration``, default: 10s)
  The time window over which latency observations decay to half their original weight.
  Shorter values adapt faster to performance changes, longer values provide more stability.

**aggregation_interval** (``google.protobuf.Duration``, default: 100ms)
  How often each worker folds the recorded RTT samples into the EWMA. Lower values provide
  fresher data but increase CPU overhead.

**max_samples_per_host** (``google.protobuf.UInt32Value``, default: 1,000)
  Ring buffer size per host for RTT samples, shared by every thread. Larger values handle
  traffic bursts better but consume more memory. It must be greater than 0.

  Buffer capacity = max_samples_per_host / aggregation_interval = attempts per second per host.

**default_rtt** (``google.protobuf.Duration``, default: 10ms)
  Baseline RTT for cost calculations when no measurements are available yet. Should
  reflect expected latency in your environment.

**penalty_value** (``google.protobuf.DoubleValue``, default: 1,000,000.0)
  Cost penalty for hosts without RTT data. You probably should not change this value.

Example configuration
---------------------

**Minimal configuration** with defaults suitable for most deployments:

.. yamlinclude:: _include/peak-ewma.yaml
    :path: static_resources.clusters[name=service_minimal].load_balancing_policy

**Complete configuration** showing all available parameters:

.. yamlinclude:: _include/peak-ewma.yaml
    :path: static_resources.clusters[name=service_complete].load_balancing_policy

Statistics
----------

The Peak EWMA load balancer outputs per-host gauges in the
``cluster.<cluster_name>.peak_ewma.<host_address>.`` namespace. A worker sets them when it folds the
recorded RTT samples while selecting a host, and each holds a whole number.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  ewma_rtt_ms, Gauge, The host's RTT EWMA in milliseconds
  active_requests, Gauge, The host's active requests
  cost, Gauge, The cost the host is selected by

Performance Characteristics
---------------------------

Peak EWMA provides the following performance characteristics:

* **Selection complexity**: O(1) per request using Power of Two Choices algorithm
* **Memory usage**: Configurable via ``max_samples_per_host`` parameter
* **CPU overhead**: Minimal during request processing, with each worker folding the recorded
  samples while selecting a host once ``aggregation_interval`` has elapsed

The load balancer maintains constant selection time regardless of cluster size.

API Reference
-------------

The Peak EWMA load balancing policy is configured using the
``envoy.extensions.load_balancing_policies.peak_ewma.v3alpha.PeakEwma`` proto message.
