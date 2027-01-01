Fixed a bug where EDS updates that changed only an endpoint's :ref:`additional_addresses
<envoy_v3_api_field_config.endpoint.v3.Endpoint.additional_addresses>` kept the existing host in
place with its stale Happy Eyeballs address list. The host is now replaced immediately while
preserving active health status when the health check address is unchanged.
