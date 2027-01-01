Added :ref:`stream_tunneled_body
<envoy_v3_api_field_extensions.filters.http.ext_proc.v3.ExternalProcessor.stream_tunneled_body>` to the
external processing filter. The body of an upgraded or ``CONNECT`` stream never ends, so a ``BUFFERED``
or ``BUFFERED_PARTIAL`` body mode held such a stream until the stream idle timeout. With the field set,
the filter processes that body as ``STREAMED``, and the external processor must answer each chunk within
the message timeout. It is off by default.
