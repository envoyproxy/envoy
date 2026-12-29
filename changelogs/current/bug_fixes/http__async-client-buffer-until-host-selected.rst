Fixed the HTTP async client resetting a request or stream as soon as it was sent request data while
its cluster's load balancer selected a host asynchronously, as a dynamic forward proxy cluster does
for a host it has not resolved yet. Request data and trailers sent before the host is selected are
now held, up to the stream's buffer limit, and sent once the host is selected. This lets a request
with a body, an Envoy gRPC stream, a request mirror with a body, a Lua ``httpCall()`` with a body and
a dynamic module HTTP callout with a body reach such a cluster. This change can be reverted by
setting the runtime guard ``envoy.reloadable_features.async_client_buffer_until_host_selected`` to
``false``.
