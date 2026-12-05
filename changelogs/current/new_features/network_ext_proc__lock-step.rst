Added :ref:`lock_step <envoy_v3_api_field_extensions.filters.network.ext_proc.v3.NetworkExternalProcessor.lock_step>`
to the :ref:`network external processing filter <config_network_filters_ext_proc>`. When enabled, at
most one request is in flight per direction and data received meanwhile is buffered in Envoy. Data the
external processor has not responded to is passed on unmodified, rather than dropped, when the
processor sets ``close_stream_to_ext_proc_server`` or the stream ends with ``failure_mode_allow``
enabled.
