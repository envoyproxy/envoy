Added ``downstream_flow_control_pushback_skipped`` counter stat to the ``ext_proc`` HTTP filter to
track how often downstream high-watermark backpressure on the Envoy gRPC sidestream is skipped in
``FULL_DUPLEX_STREAMED`` response body mode because request-path external processing or client
``end_stream`` is not yet complete (when both
``envoy.reloadable_features.grpc_side_stream_flow_control_3`` and
``envoy.reloadable_features.async_client_downstream_flow_control2`` are enabled).
