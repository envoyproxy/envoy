Fixed byte order of Zipkin protobuf ``id`` and ``parent_id`` fields so they are always encoded
in big-endian order, matching ``trace_id`` and the Zipkin API v2 protobuf specification. This
affects ``collector_endpoint_version: HTTP_PROTO`` on little-endian hosts, so emitted ``id`` and
``parent_id`` values will change across upgrades. This change can be temporarily reverted by
setting runtime guard ``envoy.reloadable_features.zipkin_proto_big_endian_span_id`` to
``false``.
