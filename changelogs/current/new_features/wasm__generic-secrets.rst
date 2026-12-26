Added :ref:`generic_secrets <envoy_v3_api_field_extensions.wasm.v3.PluginConfig.generic_secrets>`
to the Wasm plugin configuration. A plugin can declare generic secrets, either static bootstrap
secrets or secrets fetched over SDS, and read their current value at runtime through the
``get_generic_secret`` foreign function. SDS secrets are updated in place as the SDS server pushes
new versions, without updating the plugin configuration or draining listeners.
