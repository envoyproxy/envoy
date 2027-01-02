Fixed the error code of streaming responses if the upstream sent no ``grpc-status``: the filter read an
uninitialized value, and now it reports ``unknown``.
