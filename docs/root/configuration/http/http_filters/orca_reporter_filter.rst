.. _config_http_filters_orca_reporter:

ORCA Reporter
=============

The ORCA reporter filter adds an ORCA load report with the CPU and memory utilization of one or
more Linux cgroups to every response, in the ``endpoint-load-metrics`` header. It is meant to run
in a sidecar or front proxy next to the application, so that a client Envoy or a gRPC client can
balance load with a load aware policy such as :ref:`client side weighted round robin
<envoy_v3_api_msg_extensions.load_balancing_policies.client_side_weighted_round_robin.v3.ClientSideWeightedRoundRobin>`.

* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.filters.http.orca_reporter.v3.OrcaReporter``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.http.orca_reporter.v3.OrcaReporter>`

.. attention::

  The ORCA reporter filter is under active development. Only cgroup v2 is supported.

.. attention::

  The report exposes the CPU and memory utilization and the request rate of the host or pod to
  every downstream client. Only enable the filter on listeners that serve trusted clients.

How it works
------------

The cgroups are sampled on the main thread every :ref:`refresh_interval
<envoy_v3_api_field_extensions.filters.http.orca_reporter.v3.OrcaReporter.refresh_interval>`, and
the encoded report is published to the workers. Responses only copy the latest report, so the
request path never reads files. Filters with the same configuration share one sampler, so a
configuration reload that doesn't change the filter keeps the CPU baseline.

* CPU utilization is the growth of ``usage_usec`` in ``cpu.stat`` divided by the elapsed time and
  the CPU capacity. It needs two samples, so the first refresh runs 100ms after the filter is
  created.
* Memory utilization is the working set (``memory.current`` minus ``inactive_file`` in
  ``memory.stat``) divided by the memory capacity.
* Without a configured capacity, the limits in ``cpu.max`` and ``memory.max`` are used. If a cgroup
  has no limit, the metric is left out of the report.
* A metric that can't be read is left out of the report. If no metric is available, no header is
  added.
* The report also carries ``rps_fractional``, the rate of requests through the filter over the last
  refresh interval. Client side weighted round robin ignores a report without a positive request
  rate. A zero rate is left out, and the rate is only reported along with a utilization metric.
  Requests answered by an earlier filter, for example with a local reply, are not counted.
* The report also carries ``eps``, the rate of failed requests over the last refresh interval. A
  request fails if the response has a 5xx status, including local replies from later filters such
  as the router, or a gRPC status that maps to a 5xx, such as ``UNAVAILABLE`` or ``INTERNAL``.
  Client side weighted round robin adds ``eps`` divided by ``rps_fractional``, scaled by its
  :ref:`error_utilization_penalty
  <envoy_v3_api_field_extensions.load_balancing_policies.client_side_weighted_round_robin.v3.ClientSideWeightedRoundRobin.error_utilization_penalty>`,
  to the utilization, so that an endpoint whose application fails fast at low CPU usage doesn't
  get a high weight. A zero rate is left out.
* The request and error rates are counted per sampler: filters with a different configuration,
  for example a different :ref:`format
  <envoy_v3_api_field_extensions.filters.http.orca_reporter.v3.OrcaReporter.format>`, each count
  only their own requests, even if they report the same cgroups. Use the same configuration on
  all the listeners in front of the same application.

.. note::

  By default, client side weighted round robin uses ``cpu_utilization`` from these reports and
  ignores ``mem_utilization``. To also balance on memory, list both metrics in its :ref:`metric_names_for_computing_utilization
  <envoy_v3_api_field_extensions.load_balancing_policies.client_side_weighted_round_robin.v3.ClientSideWeightedRoundRobin.metric_names_for_computing_utilization>`,
  for example ``[cpu_utilization, mem_utilization]``. The highest of the listed values is used.

The report is written to the response headers, and to the trailers if the response has trailers.
A client Envoy uses the first report it sees, which is the one in the headers, while gRPC clients
read the one in the trailers. gRPC clients only read the ``endpoint-load-metrics-bin`` header, so
set :ref:`format <envoy_v3_api_field_extensions.filters.http.orca_reporter.v3.OrcaReporter.format>`
to ``BINARY`` when the clients are gRPC clients. A client Envoy reads every format.

The headers and the trailers are handled separately. A load report that is already in one of them,
for example one set by the application, is left untouched there unless
:ref:`overwrite_existing_report
<envoy_v3_api_field_extensions.filters.http.orca_reporter.v3.OrcaReporter.overwrite_existing_report>`
is set. A report that the application sends only in the trailers, as gRPC servers that report ORCA
do, is therefore not used by a client Envoy, which reads the filter's report in the headers first.
Don't add this filter in front of an application that already reports ORCA.

Cgroup paths
------------

Each cgroup is selected by a :ref:`path <envoy_v3_api_field_extensions.filters.http.orca_reporter.v3.CgroupSource.path>`
that may refer to environment variables as ``{NAME}``. The path is resolved once, when the
configuration is loaded.

To report the utilization of Envoy's own container:

.. code-block:: yaml

  name: envoy.filters.http.orca_reporter
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.filters.http.orca_reporter.v3.OrcaReporter
    metrics:
    - name: cpu_utilization
      cgroup_cpu:
        cgroups:
        - path: /sys/fs/cgroup
    - name: mem_utilization
      cgroup_memory:
        cgroups:
        - path: /sys/fs/cgroup

To report the utilization of the whole Kubernetes pod, mount the host's ``/sys/fs/cgroup``
read-only into the Envoy container, expose the pod UID through the downward API, and build the
pod's cgroup path from it. The layout depends on the node's cgroup driver and the pod's QoS
class. With the systemd driver, the UID is written with ``_`` instead of ``-``:

.. code-block:: yaml

  # Pod spec
  containers:
  - name: envoy
    env:
    - name: POD_UID
      valueFrom: { fieldRef: { fieldPath: metadata.uid } }
    volumeMounts:
    - { name: host-cgroup, mountPath: /host/cg, readOnly: true }
  volumes:
  - name: host-cgroup
    hostPath: { path: /sys/fs/cgroup, type: Directory }

.. code-block:: yaml

  # Filter
  metrics:
  - name: cpu_utilization
    cgroup_cpu:
      cgroups:
      - path: /host/cg/kubepods.slice/kubepods-burstable.slice/kubepods-burstable-pod{POD_UID}.slice
        value_rewrites:
        - pattern: { regex: "-" }
          substitution: "_"

With the cgroupfs driver the same pod is at ``/host/cg/kubepods/burstable/pod{POD_UID}`` and no
rewrite is needed.
