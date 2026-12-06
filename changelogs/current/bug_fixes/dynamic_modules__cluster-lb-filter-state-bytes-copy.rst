Fixed the dynamic module cluster ``envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_bytes`` callback, which returned a
pointer into the filter state value, so a module that set the same key again freed the buffer that it still held. The callback now
returns a copy that stays valid until the host selection callback returns, as the typed getter does, and the buffer behaves as the
ABI documentation always said.
