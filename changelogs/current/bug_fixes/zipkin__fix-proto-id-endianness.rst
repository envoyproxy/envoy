Fixed byte order of Zipkin protobuf ``id`` and ``parent_id`` fields so they are always encoded
in big-endian order, matching ``trace_id`` and the Zipkin API v2 protobuf specification.
