Fixed the dynamic module cluster freeing the buffer that
``envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_bytes`` returned when the module
set the same key again during host selection. The filter state setters now keep the replaced value
alive until the host selection callback returns, so the buffer stays valid for that callback as the
ABI documentation says, and the getter still returns the stored value without copying it.
