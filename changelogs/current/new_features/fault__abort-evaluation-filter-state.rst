Recorded abort evaluation state (``mode``: ``enforced`` or ``dry_run``; ``outcome``: ``matched``
or ``not_matched``) on ``StreamInfo::FilterState`` in both the
:ref:`HTTP fault injection filter <config_http_filters_fault_injection_filter_state>` (keyed by
the filter's configured name) and the
:ref:`network fault injection filter <config_network_filters_fault_injection_filter_state>` (keyed
by ``envoy.filters.network.fault``) whenever an abort rule is configured and evaluated.
