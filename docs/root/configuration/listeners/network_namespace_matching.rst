.. _config_listeners_network_namespace_matching:

Network Namespace Matching
==========================

Envoy supports routing connections to different filter chains based on the network namespace
of the listener address. This feature is particularly useful in containerized environments
where different services or environments are isolated using Linux network namespaces.

.. attention::

   Network namespace matching is only supported on Linux systems. On other platforms,
   the network namespace input will always return an empty value, causing connections
   to use the default filter chain.

Overview
--------

Network namespace matching allows you to:

* Route traffic from different network namespaces to different filter chains within a single listener.
* Implement multi-tenant architectures where each tenant has its own network namespace.
* Provide environment-specific routing like production, staging, or development based on namespace isolation.
* Maintain separate configurations for different containerized services.

The network namespace is determined by the ``network_namespace_filepath`` field in the
:ref:`SocketAddress <envoy_v3_api_msg_config.core.v3.SocketAddress>` configuration of the listener.

Configuration
-------------

Network namespace matching is configured using the :ref:`filter_chain_matcher
<envoy_v3_api_field_config.listener.v3.Listener.filter_chain_matcher>` field with the
``envoy.matching.inputs.network_namespace`` input.

Basic Configuration
~~~~~~~~~~~~~~~~~~~

.. yamlinclude:: _include/network-namespace-matching.yaml
    :path: static_resources.listeners[name=ns_aware_listener]

Multiple Listeners Approach
~~~~~~~~~~~~~~~~~~~~~~~~~~~

Alternatively, you can create separate listeners for each network namespace:

.. yamlinclude:: _include/network-namespace-matching-listeners.yaml
    :path: static_resources.listeners

Input Behavior
--------------

The ``envoy.matching.inputs.network_namespace`` input:

* Returns the network namespace filepath as a string when available.
* Returns an empty value (no match) when:

  * No network namespace is configured for the listener address.
  * The network namespace filepath is empty.
  * Running on non-Linux platforms where network namespaces are not supported.
  * The address type doesn't support network namespaces (e.g., Unix domain sockets).

* Always returns the namespace of the listener's local address, not the client's namespace.

Matching Strategies
-------------------

Exact Match
~~~~~~~~~~~

Use exact string matching for specific namespaces:

.. yamlinclude:: _include/network-namespace-matching-strategies.yaml
    :path:
       static_resources.listeners[name=exact_match_listener]
       filter_chain_matcher.matcher_tree.exact_match_map

Prefix Match
~~~~~~~~~~~~

Use prefix matching for namespace hierarchies:

.. yamlinclude:: _include/network-namespace-matching-strategies.yaml
    :path:
       static_resources.listeners[name=prefix_match_listener]
       filter_chain_matcher.matcher_tree

Complex Matching
~~~~~~~~~~~~~~~~

Combine with other inputs for sophisticated routing:

.. yamlinclude:: _include/network-namespace-matching-strategies.yaml
    :path:
       static_resources.listeners[name=complex_match_listener]
       filter_chain_matcher.matcher_tree

Use Cases
---------

Multi-Tenant Architecture
~~~~~~~~~~~~~~~~~~~~~~~~~

Route requests from different tenants to isolated backend services:

.. yamlinclude:: _include/network-namespace-matching-strategies.yaml
    :path: static_resources.listeners[name=multi_tenant_listener].filter_chain_matcher

Environment Isolation
~~~~~~~~~~~~~~~~~~~~~

Separate production, staging, and development traffic:

.. yamlinclude:: _include/network-namespace-matching.yaml
    :path: static_resources.listeners[name=ns_aware_listener].filter_chain_matcher

Service Mesh Integration
~~~~~~~~~~~~~~~~~~~~~~~~

Route traffic based on service identity encoded in network namespaces:

.. yamlinclude:: _include/network-namespace-matching-strategies.yaml
    :path: static_resources.listeners[name=service_mesh_listener].filter_chain_matcher

Statistics
----------

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  "listener.<name>.filter_chain_selected.<chain_name>", Counter, "Total number of connections routed to the specified filter chain."
  "listener.<name>.no_filter_chain_match", Counter, "Total number of connections that did not match any filter chain."
  "listener_manager.listener_create_success", Counter, "Total number of successfully created listeners."
  "listener_manager.listener_create_failure", Counter, "Total number of listener creation failures."

Example Configuration
---------------------

See :repo:`network_namespace_matching_example.yaml <docs/root/configuration/listeners/network_namespace_matching_example.yaml>`
for a complete example configuration demonstrating various network namespace matching scenarios.
