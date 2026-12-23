Fixed the :ref:`on-demand secret certificate selector
<envoy_v3_api_msg_extensions.transport_sockets.tls.cert_selectors.on_demand_secret.v3.Config>`
stopping at the first secret that failed to build when an update to the parent TLS context, such as
a new validation context from SDS, refreshed the loaded secrets. The remaining secrets kept serving
with the previous parent configuration. Every loaded secret is now refreshed, a secret that fails to
build keeps its previous context, and the update is still reported as failed.
