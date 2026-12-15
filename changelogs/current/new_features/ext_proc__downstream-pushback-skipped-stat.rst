Added ``downstream_flow_control_pushback_skipped`` counter stat to the ``ext_proc`` HTTP filter to
track how many streams inject ``FULL_DUPLEX_STREAMED`` response body data while downstream is or
becomes above high watermark and Envoy gRPC sidestream backpressure is disabled because
request-path external processing or client ``end_stream`` is not yet complete (when
``envoy.reloadable_features.grpc_side_stream_flow_control_3`` is enabled).
