.. _config_cluster_manager_cluster_circuit_breakers:

Circuit breaking
================

* Circuit Breaking :ref:`architecture overview <arch_overview_circuit_break>`.
* :ref:`v3 API documentation <envoy_v3_api_msg_config.cluster.v3.CircuitBreakers>`.

The following is an example circuit breaker configuration:

.. yamlinclude:: _include/cluster-circuit-breakers.yaml
    :path: static_resources.clusters[name=service].circuit_breakers

Runtime
-------

All circuit breaking settings are runtime configurable for all defined priorities based on cluster
name. They follow the following naming scheme ``circuit_breakers.<cluster_name>.<priority>.<setting>``.
``cluster_name`` is the name field in each cluster's configuration, which is set in the Envoy
:ref:`config file <envoy_v3_api_field_config.cluster.v3.Cluster.name>`. Available runtime settings will override
settings set in the Envoy config file.
