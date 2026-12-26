``grpc_http1_bridge``: fixed a bug where a Protobuf request with an empty body (for example ``content-length: 0``) was
upgraded to gRPC without the gRPC frame header, so that the upstream received no message.
