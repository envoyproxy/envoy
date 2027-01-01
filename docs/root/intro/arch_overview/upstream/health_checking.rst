.. _arch_overview_health_checking:

Health checking
===============

With active health checking, Envoy sends a check to each host of a cluster on an interval, and
marks each host healthy, degraded or unhealthy from the results. Load balancing then
:ref:`prefers healthy hosts <arch_overview_load_balancing_types>`.

Active health checking is :ref:`configured <config_cluster_manager_cluster_hc>` for each cluster,
in its :ref:`health_checks <envoy_v3_api_field_config.cluster.v3.Cluster.health_checks>`. A cluster
can have up to eight, with :ref:`different names <config_health_checkers_multi>`: a host is then
unhealthy if any of them fails it. Without health checks, hosts are healthy unless
:ref:`service discovery <arch_overview_service_discovery>` or outlier detection says otherwise.

Envoy also has passive health checking, from the traffic itself, with :ref:`outlier detection
<arch_overview_outlier_detection>`.

When a host is healthy
----------------------

New hosts
    Start unhealthy, and become healthy straight away if they pass their first check. If the first
    check fails, they need :ref:`healthy_threshold
    <envoy_v3_api_field_config.core.v3.HealthCheck.healthy_threshold>` passes in a row. A new
    cluster is not used until the hosts it starts with have each had their first check: see
    :ref:`cluster warming <arch_overview_cluster_warming>`.

    With :ref:`ignore_new_hosts_until_first_hc
    <envoy_v3_api_field_config.cluster.v3.Cluster.CommonLbConfig.ignore_new_hosts_until_first_hc>`,
    the new hosts of EDS and strict DNS clusters are :ref:`excluded
    <arch_overview_load_balancing_excluded>` until they have been checked, rather than counted as
    unhealthy: they do not count towards panic mode, priority spillover or locality weighting, but
    can still get traffic in panic mode. This does not apply to the hosts of static clusters.

    The hosts of :ref:`logical DNS <arch_overview_service_discovery_types_logical_dns>`,
    :ref:`original destination <arch_overview_service_discovery_types_original_destination>` and
    :ref:`dynamic forward proxy <arch_overview_http_dynamic_forward_proxy>` clusters are exceptions:
    they start healthy. Original destination and dynamic forward proxy hosts are added when a
    request needs them, and get traffic before they are checked. (Original destination load
    balancing picks the requested host whatever its health.) A logical DNS host is checked while
    its cluster warms, if DNS has resolved by then, but as it starts healthy, a first check that
    times out or cannot connect only counts towards the unhealthy threshold.

    Endpoints with :ref:`disable_active_health_check
    <envoy_v3_api_field_config.endpoint.v3.Endpoint.HealthCheckConfig.disable_active_health_check>`
    also start healthy, and are not checked.
Healthy hosts
    Become unhealthy after :ref:`unhealthy_threshold
    <envoy_v3_api_field_config.core.v3.HealthCheck.unhealthy_threshold>` failures in a row, if the
    failures are network failures (the connection failed or was reset, or the check timed out) or
    HTTP responses with :ref:`retriable statuses
    <envoy_v3_api_field_config.core.v3.HealthCheck.HttpHealthCheck.retriable_statuses>`. Other
    failures make the host unhealthy straight away, such as an HTTP response with another status
    that is not expected or with a body that does not match, or a gRPC response that is not
    ``SERVING``.
Unhealthy hosts
    Become healthy after :ref:`healthy_threshold
    <envoy_v3_api_field_config.core.v3.HealthCheck.healthy_threshold>` passes in a row.

A host can also be :ref:`degraded <arch_overview_health_checking_degraded>`: the HTTP and dynamic
module health checkers can mark it so, and so can EDS and outlier detection.

Envoy combines the results with the health status from :ref:`EDS
<envoy_v3_api_field_config.endpoint.v3.LbEndpoint.health_status>` and outlier detection: a host
is unhealthy if any of them says so.

When :ref:`EDS <arch_overview_service_discovery_types_eds>` or :ref:`strict DNS
<arch_overview_service_discovery_types_strict_dns>` removes a host that is passing its health
checks, Envoy keeps it, so that a host is not lost because of a stale or partial update. (A host
whose configured :ref:`health status
<envoy_v3_api_field_config.endpoint.v3.LbEndpoint.health_status>` is unhealthy is not kept.) An
EDS host is then removed as soon as its health checks make it unhealthy, and a strict DNS host at
the next DNS resolution after that. With
:ref:`ignore_health_on_host_removal
<envoy_v3_api_field_config.cluster.v3.Cluster.ignore_health_on_host_removal>`, Envoy removes the
host straight away.

.. _extension_envoy.health_checkers.grpc:
.. _extension_envoy.health_checkers.http:
.. _extension_envoy.health_checkers.tcp:

Health checkers
---------------

:ref:`HTTP <envoy_v3_api_msg_config.core.v3.HealthCheck.HttpHealthCheck>`
    Sends an HTTP request. Passes on an :ref:`expected status
    <envoy_v3_api_field_config.core.v3.HealthCheck.HttpHealthCheck.expected_statuses>`, ``200`` by
    default, and optionally if the body contains the :ref:`expected bytes
    <envoy_v3_api_field_config.core.v3.HealthCheck.HttpHealthCheck.receive>`. The body is checked
    first: one that does not match fails the host straight away, even with a retriable status. So
    does a status that is neither expected nor retriable, and an expected status from :ref:`another
    service <arch_overview_health_checking_identity>`.
:ref:`gRPC <envoy_v3_api_msg_config.core.v3.HealthCheck.GrpcHealthCheck>`
    Calls the `gRPC health checking service
    <https://github.com/grpc/grpc/blob/master/doc/health-checking.md>`_. Passes if the call
    succeeds, with the status ``SERVING``.
:ref:`TCP <envoy_v3_api_msg_config.core.v3.HealthCheck.TcpHealthCheck>`
    Connects, sends bytes, and passes if the response contains the :ref:`expected bytes
    <config_cluster_manager_cluster_hc_tcp_health_checking>`. With no expected bytes, it passes if
    it connects. A response that does not match is not a failure by itself: Envoy waits for more,
    until the check times out or the host closes the connection.
:ref:`UDP <envoy_v3_api_msg_extensions.health_checkers.udp.v3.UdpHealthCheck>`
    Sends a datagram, and passes if a response datagram is the expected bytes. Other datagrams are
    ignored, until the check times out.
:ref:`Redis <config_health_checkers_redis>`
    Sends ``PING``, and passes on ``PONG``. Alternatively, sends ``EXISTS`` for a key, and passes if
    the key does not exist: setting the key takes a host out of service, for maintenance. ``MOVED``
    and ``ASK`` redirections pass, without following them. ``CLUSTERDOWN`` counts as a network
    failure, towards the unhealthy threshold. Other responses make the host unhealthy straight
    away.
:ref:`Thrift <config_health_checkers_thrift>`
    Calls a method, and passes if it succeeds. An exception or error makes the host unhealthy
    straight away.
:ref:`Dynamic modules <config_health_checkers_dynamic_modules>`
    Checks with your own code.

When checks are sent
--------------------

Each host is checked on its own timer. A check fails if it gets no response within its
:ref:`timeout <envoy_v3_api_field_config.core.v3.HealthCheck.timeout>`. The next check is sent an
interval after the previous one passed or failed, so with a timeout of 5 seconds and an interval
of 10 seconds, checks that time out are 15 seconds apart. The interval depends on the health
checker's own results, not on the host's health from EDS, outlier detection or other health
checkers:

.. list-table::
  :header-rows: 1
  :widths: 2 3

  * - Setting
    - Used
  * - :ref:`interval <envoy_v3_api_field_config.core.v3.HealthCheck.interval>`
    - For healthy hosts, and by default for all of the others.
  * - :ref:`unhealthy_interval <envoy_v3_api_field_config.core.v3.HealthCheck.unhealthy_interval>`
    - For unhealthy hosts.
  * - :ref:`healthy_edge_interval <envoy_v3_api_field_config.core.v3.HealthCheck.healthy_edge_interval>`
    - After a pass, while an unhealthy host is passing but has not yet reached the healthy
      threshold.
  * - :ref:`unhealthy_edge_interval <envoy_v3_api_field_config.core.v3.HealthCheck.unhealthy_edge_interval>`
    - After a failure, while a healthy host is failing but has not yet reached the unhealthy
      threshold. By default, the unhealthy interval.
  * - :ref:`no_traffic_interval <envoy_v3_api_field_config.core.v3.HealthCheck.no_traffic_interval>`,
      :ref:`no_traffic_healthy_interval <envoy_v3_api_field_config.core.v3.HealthCheck.no_traffic_healthy_interval>`
    - Instead of the others, until the cluster has had traffic: the second, if it is set, after a
      pass (including a degraded one) that leaves a host healthy, and the first (60 seconds by
      default) otherwise. A Redis check counts as traffic itself, so these are not used with the
      Redis health checker.

:ref:`initial_jitter <envoy_v3_api_field_config.core.v3.HealthCheck.initial_jitter>` spreads out
the first checks, and :ref:`interval_jitter
<envoy_v3_api_field_config.core.v3.HealthCheck.interval_jitter>` and
:ref:`interval_jitter_percent
<envoy_v3_api_field_config.core.v3.HealthCheck.interval_jitter_percent>` the others. The runtime
keys ``health_check.min_interval`` and ``health_check.max_interval`` (in milliseconds) limit the
interval, after the jitter is added. The interval does not include the time a check takes.

Checks reuse their connection by default (:ref:`reuse_connection
<envoy_v3_api_field_config.core.v3.HealthCheck.reuse_connection>`), except UDP checks, which use a
new socket for each check, and TCP checks with no expected bytes, which close their connection.
Dynamic module checks manage their own connections.

Where checks are sent
---------------------

Checks are sent to the host's address, over the cluster's transport socket: so to a cluster that
uses TLS, they are sent over TLS. (UDP checks are not: they are sent as plain datagrams. Nor are
dynamic module checks, which do their own I/O.) HTTP, gRPC, TCP and Thrift checks can use:

* other :ref:`TLS options <envoy_v3_api_msg_config.core.v3.HealthCheck.TlsOptions>`, such as ALPN
  protocols, for an upstream that uses an ALPN-based :ref:`FilterChainMatch
  <envoy_v3_api_msg_config.listener.v3.FilterChainMatch>` for health checks
* another of the cluster's :ref:`transport sockets
  <envoy_v3_api_field_config.core.v3.HealthCheck.transport_socket_match_criteria>`

When a host has more than one address (via :ref:`additional_addresses
<envoy_v3_api_field_config.endpoint.v3.Endpoint.additional_addresses>` or a ``LOGICAL_DNS``
cluster resolving to multiple addresses), HTTP, gRPC, TCP, and Thrift checks connect using
:ref:`Happy Eyeballs <arch_overview_happy_eyeballs>` over all of the host's addresses unless an
explicit health check :ref:`address
<envoy_v3_api_field_config.endpoint.v3.Endpoint.HealthCheckConfig.address>` is configured (Redis
checks also use Happy Eyeballs over the host's own addresses; UDP and dynamic module checks only
use a single address). Fallback applies only during connection establishment (on connect failure or
after the 300ms attempt stagger timer, so checks whose :ref:`timeout
<envoy_v3_api_field_config.core.v3.HealthCheck.timeout>` is at most 300ms time out before trying a
stalled next address). TLS handshake failures can also trigger fallback, since the connection is not
selected until its transport handshake completes. Failures after that point, such as unhealthy
responses, do not fall back to other addresses, and with :ref:`reuse_connection
<envoy_v3_api_field_config.core.v3.HealthCheck.reuse_connection>` enabled subsequent checks stay on
the winning connection until it closes.

.. _arch_overview_per_cluster_health_check_config:

Each endpoint can also have a :ref:`health_check_config
<envoy_v3_api_field_config.endpoint.v3.Endpoint.health_check_config>`, with:

* another :ref:`address <envoy_v3_api_field_config.endpoint.v3.Endpoint.HealthCheckConfig.address>`
  or :ref:`port <envoy_v3_api_field_config.endpoint.v3.Endpoint.HealthCheckConfig.port_value>`,
  for HTTP, gRPC, TCP, UDP and Thrift checks (Redis and dynamic module checks use the endpoint's
  own address). Setting ``address`` disables Happy Eyeballs fallback for that endpoint; setting
  ``port_value`` replaces the port of the health check address (or every IP address in the list).
* a :ref:`hostname <envoy_v3_api_field_config.endpoint.v3.Endpoint.HealthCheckConfig.hostname>`,
  for the host or authority of HTTP and gRPC checks. It is used instead of the health check's
  :ref:`host <envoy_v3_api_field_config.core.v3.HealthCheck.HttpHealthCheck.host>` or
  :ref:`authority <envoy_v3_api_field_config.core.v3.HealthCheck.GrpcHealthCheck.authority>`.
  With none of them, the checks use the cluster's name.
* :ref:`disable_active_health_check
  <envoy_v3_api_field_config.endpoint.v3.Endpoint.HealthCheckConfig.disable_active_health_check>`,
  to not check it, with any checker

For example, to check an endpoint at ``127.0.0.1:8080``:

.. yamlinclude:: _include/health-checking-endpoint.yaml
    :path: static_resources.clusters[name=service].load_assignment
    :emphasize: endpoints[0].lb_endpoints[0].endpoint.health_check_config

.. _arch_overview_health_checking_fast_failure:

Failing a host straight away
----------------------------

A host can fail itself straight away, by setting the :ref:`x-envoy-immediate-health-check-fail
<config_http_filters_router_x-envoy-immediate-health-check-fail>` header in a response:

* in any response through the :ref:`router <config_http_filters_router>`: Envoy fails the host's
  active health check, and :ref:`excludes <arch_overview_load_balancing_excluded>` it from load
  balancing
* in a response to an HTTP health check that fails because of its status or body: Envoy marks the
  host to be excluded from load balancing

The host is included again when it is healthy again. This only applies to clusters with active
health checking.

This lets hosts be drained quickly, even with a long health check interval (for example when using
outlier detection too). The :ref:`health checking filter <config_http_filters_health_check>` sets
the header in each response, after the :ref:`/healthcheck/fail
<operations_admin_interface_healthcheck_fail>` admin endpoint is called.

.. _arch_overview_health_checking_identity:

Health check identity
---------------------

A host can pass a health check, but not be the host it was: for example, when a host goes away,
and another, of another service, comes back on the same IP address.

The HTTP health checker can check this, with :ref:`service_name_matcher
<envoy_v3_api_field_config.core.v3.HealthCheck.HttpHealthCheck.service_name_matcher>`. It then
fails hosts whose responses do not have a matching ``x-envoy-upstream-healthchecked-cluster``
header.
The :ref:`health checking filter <config_http_filters_health_check>` sets this header in its
responses to health checks, to the :option:`--service-cluster` of its Envoy.

.. _arch_overview_health_checking_degraded:

Degraded health
---------------

A host can tell the HTTP health checker that it is degraded, by setting the ``x-envoy-degraded``
header in its responses to health checks. A dynamic module health checker can also find a host
degraded. So can EDS, with the health status ``DEGRADED``, and outlier detection, with
:ref:`detect_degraded_hosts
<envoy_v3_api_field_config.cluster.v3.OutlierDetection.detect_degraded_hosts>`. See
:ref:`degraded hosts <arch_overview_load_balancing_degraded>` for how this affects load balancing.

.. _arch_overview_health_checking_filter:

HTTP health checking filter
---------------------------

When Envoys health check each other, there can be a lot of health checks. The :ref:`health checking
filter <config_http_filters_health_check>` answers them, in an HTTP listener, in one of these modes:

No pass through
    Envoy responds itself: ``200``, or ``503`` if Envoy is failing health checks, such as after
    :ref:`/healthcheck/fail <operations_admin_interface_healthcheck_fail>`.
No pass through, from upstream cluster health
    As above, but also ``503`` unless at least a :ref:`percentage
    <envoy_v3_api_field_extensions.filters.http.health_check.v3.HealthCheck.cluster_min_healthy_percentages>`
    of the hosts in each given cluster are healthy or degraded.
Pass through
    Envoy passes each health check to the local service, which responds ``200`` or ``503``.
Pass through with caching
    Envoy passes a health check to the local service, and responds to the others with its result
    until the cache time has passed. This is the recommended mode for a large mesh: checks are
    cheap for Envoy, which uses persistent connections for them, and the local service is not
    overwhelmed.

In every mode, while Envoy is failing health checks, such as after ``/healthcheck/fail``, the
filter responds ``503`` itself, without passing the check on or using a cached result. The
:ref:`/healthcheck/ok
<operations_admin_interface_healthcheck_ok>` admin endpoint reverses ``/healthcheck/fail``.

.. _arch_overview_health_check_logging:

Health check event logging
--------------------------

Envoy can log health check events, as :ref:`HealthCheckEvent
<envoy_v3_api_msg_data.core.v3.HealthCheckEvent>` messages, to the :ref:`event sinks
<api_v3_health_check_event_sinks>` in :ref:`event_logger
<envoy_v3_api_field_config.core.v3.HealthCheck.event_logger>`, such as the :ref:`file sink
<envoy_v3_api_msg_extensions.health_check.event_sinks.file.v3.HealthCheckEventFileSink>`, which
writes them as JSON. (:ref:`event_log_path
<envoy_v3_api_field_config.core.v3.HealthCheck.event_log_path>` is deprecated.)

Each health checker logs when it finds a host unhealthy or healthy, or degraded or no longer
degraded, and when a host fails its first check. These are its own results: another health checker,
EDS or outlier detection can still keep the host unhealthy, and their changes are not logged here.
To log every failure, or every pass, set
:ref:`always_log_health_check_failures
<envoy_v3_api_field_config.core.v3.HealthCheck.always_log_health_check_failures>` or
:ref:`always_log_health_check_success
<envoy_v3_api_field_config.core.v3.HealthCheck.always_log_health_check_success>`.

See also
--------

* :ref:`Connection pools and health checking <arch_overview_conn_pool_health_checking>`
* Health checking :ref:`statistics <config_cluster_manager_cluster_stats>`
