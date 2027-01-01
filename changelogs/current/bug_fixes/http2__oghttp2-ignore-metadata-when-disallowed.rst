Fixed ``oghttp2`` to ignore inbound HTTP/2 ``METADATA`` (``0x4D``) frames when
:ref:`allow_metadata <envoy_v3_api_field_config.core.v3.Http2ProtocolOptions.allow_metadata>`
is ``false`` (default), matching ``nghttp2`` and RFC 9113 section 4.1.
