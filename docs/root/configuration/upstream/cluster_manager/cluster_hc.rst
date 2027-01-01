.. _config_cluster_manager_cluster_hc:

Health checking
===============

* Health checking :ref:`architecture overview <arch_overview_health_checking>`.
* If health checking is configured for a cluster, additional statistics are emitted. They are
  documented :ref:`here <config_cluster_manager_cluster_stats>`.
* :ref:`v3 API documentation <envoy_v3_api_msg_config.core.v3.HealthCheck>`.

.. _config_cluster_manager_cluster_hc_tcp_health_checking:

TCP health checking
-------------------

In the ``text`` field of a ``send`` or ``receive`` payload, use two hexadecimal digits per byte
with no spaces. For example, ``0101`` sends two bytes, each with the value ``0x01``.

.. yamlinclude:: _include/cluster-hc-tcp.yaml
    :path: static_resources.clusters[name=service].health_checks[0].tcp_health_check

During each health check cycle, all of the "send" bytes are sent to the target server.

When checking the response, "fuzzy" matching is performed such that each block must be found,
and in the order specified, but not necessarily contiguous. Thus, in the example above,
"04" could be inserted in the response between "02" and "03" and the check
would still pass. This is done to support protocols that insert non-deterministic data, such as
time, into the response.

Health checks that require a more complex pattern such as send/receive/send/receive are not
currently possible.

If "receive" is an empty array, Envoy will perform "connect only" TCP health checking. During each
cycle, Envoy will attempt to connect to the upstream host, and consider it a success if the
connection succeeds. A new connection is created for each health check cycle.
