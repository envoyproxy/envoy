Fix a crash when a gRPC side stream receives a remote close after being locally half-closed by
ensuring that its tracing span is finished only once.
