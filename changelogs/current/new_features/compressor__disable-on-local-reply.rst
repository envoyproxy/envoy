Added :ref:`disable_on_local_reply
<envoy_v3_api_field_extensions.filters.http.compressor.v3.Compressor.ResponseDirectionConfig.disable_on_local_reply>`
to the HTTP compressor filter to skip compression, ``Vary`` header insertion, and compression status
header stamping on Envoy-generated local replies.
