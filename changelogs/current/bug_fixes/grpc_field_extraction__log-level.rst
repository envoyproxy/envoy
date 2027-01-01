Changed the log level from ``info`` to ``debug`` for the per-request and per-message logs emitted by the
:ref:`gRPC field extraction filter <config_http_filters_grpc_field_extraction>` and its shared gRPC
message converter. These messages are logged on every request and message, so logging them at
``info`` level could cause excessive logging.
