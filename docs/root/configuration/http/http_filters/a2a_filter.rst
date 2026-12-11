.. _config_http_filters_a2a:

A2A
===

The A2A filter provides Agent-to-Agent protocol support for Envoy.

Configuration
-------------

Example configuration:

.. yamlinclude:: _include/a2a-filter.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.a2a]
