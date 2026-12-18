Envoy's async gRPC clients now assume values of binary headers are Base64-encoded.  Only 
``envoy_grpc`` and ``google_grpc`` are affected, and this only changes their behavior for headers
whose names end with ``-bin``.  The goal of this change is to prevent double Base64-encoding of
tracer-injected headers such as ``grpc-trace-bin``. For additional context, see
<https://github.com/envoyproxy/envoy/issues/49627>.

More concretely, configurations that set ``GrpcService.initial_metadata`` must ensure values under
``-bin`` keys are Base64-encoded.  Implementors of the virtual methods
``RawAsyncStreamCallbacks::onCreateInitialMetadata`` and
``RawAsyncRequestCallbacks::onCreateInitialMetadata`` must do the same.

The behavior change can be disabled by setting the runtime guard
``envoy.reloadable_features.grpc_async_client_base64_bin_headers_in_header_map`` to ``false``.