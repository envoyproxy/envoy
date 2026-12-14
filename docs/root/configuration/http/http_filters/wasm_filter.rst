.. _config_http_filters_wasm:

Wasm
====

* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.http.wasm.v3.Wasm>`

.. attention::

  The Wasm filter is experimental and is currently under active development. Capabilities will
  be expanded over time and the configuration structures are likely to change.

The HTTP Wasm filter is used to implement an HTTP filter with a Wasm plugin.

.. note::

 This filter is not supported on Windows.

Example configuration
---------------------

Example filter configuration:

.. yamlinclude:: ../../../start/sandboxes/_include/wasm-cc/envoy.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.wasm]

Example upstream filter configuration:

.. yamlinclude:: ../../../start/sandboxes/_include/wasm-cc/envoy.yaml
    :path: static_resources.clusters[name=web_service_with_wasm_filter]
    :emphasize:
       typed_extension_protocol_options."envoy.extensions.upstreams.http.v3.HttpProtocolOptions".http_filters[name=envoy.filters.http.wasm]

The preceding snippets configures a filter from a Wasm binary on local disk.
