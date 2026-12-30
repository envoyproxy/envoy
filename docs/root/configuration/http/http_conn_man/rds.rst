.. _config_http_conn_man_rds:

Route discovery service (RDS)
=============================

The route discovery service (RDS) API is an optional API that Envoy will call to dynamically fetch
:ref:`route configurations <envoy_v3_api_msg_config.route.v3.RouteConfiguration>`. A route configuration includes both
HTTP header modifications, virtual hosts, and the individual route entries contained within each
virtual host. Each :ref:`HTTP connection manager filter <config_http_conn_man>` can independently
fetch its own route configuration via the API. Optionally, the
:ref:`virtual host discovery service <config_http_conn_man_vhds>`
can be used to fetch virtual hosts separately from the route configuration.

* :ref:`v3 API reference <v3_grpc_streaming_endpoints>`

Statistics
----------

RDS has a :ref:`statistics <subscription_statistics>` tree rooted at *http.<stat_prefix>.rds.<route_config_name>.*.
Any ``:`` character in the ``route_config_name`` name gets replaced with ``_`` in the
stats tree.

The worker completion statistic below also applies to Thrift, Dubbo, and generic proxy RDS,
under their respective ``thrift.<stat_prefix>.trds.<route_config_name>.``,
``dubbo.<stat_prefix>.drds.<route_config_name>.``, and
``<stat_prefix>genericrds.<route_config_name>.`` roots. Generic proxy uses its configured
``stat_prefix`` verbatim as the parent prefix.

In addition to the subscription statistics, RDS has the following statistics in the same tree:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  config_reload_worker_complete, Counter, "Total config reloads that have been installed on every worker thread, after which new streams on any worker are routed using them. ``config_reload`` minus this value is the number of config reloads that are still being propagated to the workers. Config reloads during server initialization are only counted once the workers have started."
