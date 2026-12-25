Added :ref:`discard_draining_tunnels
<envoy_v3_api_field_extensions.filters.network.istio_hbone.v3alpha.ConnectionPoolConfig.discard_draining_tunnels>`
to the contrib Istio HBONE CONNECT wait pool adapter. When an HBONE peer marks its CONNECT
response with ``x-istio-draining`` and the route can still retry a connection failure, the
accepted tunnel is discarded before any request bytes are written and the request is retried
on another host. See :ref:`Istio HBONE CONNECT wait <config_istio_hbone>`.
