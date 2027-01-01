Removed the runtime guard ``envoy.reloadable_features.hide_transport_failure_reason_in_response_body``
and the legacy code path it guarded. The upstream transport failure reason is no longer included in
the local reply body sent to downstream clients; it remains available via
``%UPSTREAM_TRANSPORT_FAILURE_REASON%`` and the response code details.
