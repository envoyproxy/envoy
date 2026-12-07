.. _start_quick_start_dynamic_filesystem:

Configuration: Dynamic from filesystem
======================================

You can start Envoy with dynamic configuration by using files that implement the :ref:`xDS <xds_protocol>`
protocol.

When the files are changed on the filesystem, Envoy will automatically update its configuration.

.. note::

   Envoy only updates when the configuration file is replaced by a file move, and not when the file is edited in place.

   It is implemented this way to ensure configuration consistency.

At a minimum, you will need to start Envoy configured with the following sections:

- :ref:`node <start_quick_start_dynamic_fs_node>` to uniquely identify the proxy node.
- :ref:`dynamic_resources <start_quick_start_dynamic_fs_dynamic_resources>` to tell Envoy where to find its
  dynamic configuration.

For the given example you will also need two dynamic configuration files:

- :ref:`lds.yaml <start_quick_start_dynamic_fs_dynamic_lds>` for listeners.
- :ref:`cds.yaml <start_quick_start_dynamic_fs_dynamic_cds>` for clusters.

You can also add an :ref:`admin <start_quick_start_admin>` section if you wish to monitor Envoy or
retrieve stats or configuration information.

The following sections walk through the dynamic configuration provided in the
:download:`demo dynamic filesystem configuration file <_include/envoy-dynamic-filesystem-demo.yaml>`.

.. _start_quick_start_dynamic_fs_node:

``node``
--------

The :ref:`node <envoy_v3_api_field_config.bootstrap.v3.Bootstrap.node>` should specify ``cluster`` and ``id``.

.. yamlinclude:: _include/envoy-dynamic-filesystem-demo.yaml
    :path: node

.. _start_quick_start_dynamic_fs_dynamic_resources:

``dynamic_resources``
---------------------

The :ref:`dynamic_resources <envoy_v3_api_field_config.bootstrap.v3.Bootstrap.dynamic_resources>` specify
where to load dynamic configuration from.

In this example, the configuration is provided by the ``yaml`` files set below.

.. yamlinclude:: _include/envoy-dynamic-filesystem-demo.yaml
    :path: dynamic_resources

.. _start_quick_start_dynamic_fs_dynamic_lds:

``resources`` - listeners
~~~~~~~~~~~~~~~~~~~~~~~~~

The linked ``lds_config`` should be an implementation of a :ref:`Listener discovery service (LDS) <config_listeners_lds>`.

The following example of a :download:`dynamic LDS file <_include/envoy-dynamic-lds-demo.yaml>`,
configures an ``HTTP`` :ref:`listener <envoy_v3_api_msg_config.listener.v3.Listener>`
on port ``10000``.

All domains and paths are matched and routed to the ``service_envoyproxy_io`` cluster.

The ``host`` headers are rewritten to ``www.envoyproxy.io``

.. yamlinclude:: _include/envoy-dynamic-lds-demo.yaml
    :emphasize:
       resources[0].address.socket_address
       resources[0]
          filter_chains[0]
          filters[0]
          typed_config.route_config.virtual_hosts[0]
          domains
       resources[0]
          filter_chains[0]
          filters[0]
          typed_config.route_config.virtual_hosts[0]
          routes[0]
          match.prefix
       resources[0]
          filter_chains[0]
          filters[0]
          typed_config.route_config.virtual_hosts[0]
          routes[0]
          route

.. _start_quick_start_dynamic_fs_dynamic_cds:

``resources`` - clusters
~~~~~~~~~~~~~~~~~~~~~~~~

The linked ``cds_config`` should be an implementation of a :ref:`Cluster discovery service (CDS) <config_cluster_manager_cds>`.

In the following example of a :download:`dynamic CDS file <_include/envoy-dynamic-cds-demo.yaml>`,
the ``example_proxy_cluster`` :ref:`cluster <envoy_v3_api_msg_config.cluster.v3.Cluster>`
proxies over ``TLS`` to https://www.envoyproxy.io.

.. yamlinclude:: _include/envoy-dynamic-cds-demo.yaml
    :emphasize:
       resources[0].load_assignment.cluster_name
       resources[0]
          load_assignment.endpoints[0]
          lb_endpoints[0]
          endpoint.address.socket_address
       resources[0].transport_socket.typed_config

.. seealso::

   :ref:`atomic swaps <config_runtime_symbolic_link_swap>`
      Details about how runtime configuration is updated.
