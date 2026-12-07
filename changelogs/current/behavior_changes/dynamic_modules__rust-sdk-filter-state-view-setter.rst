Changed the Rust SDK of the dynamic modules cert validator and cluster so that a filter state value
cannot be read after the module's own setter replaced it. The cert validator getter and the cluster
bytes getter return a view of a value that a setter frees when it sets the same key, and the setters
took ``&self``, so a module could hold the view across the setter and read freed memory.
``EnvoyCertValidator::set_filter_state``, ``ClusterLbContext::set_filter_state_bytes`` and
``ClusterLbContext::set_filter_state_typed`` now take ``&mut self``,
``CertValidatorConfig::do_verify_cert_chain`` takes ``&mut EnvoyCertValidator`` and
``ClusterLb::choose_host`` takes ``Option<&mut dyn ClusterLbContext>``, so a module that implements
one of these traits changes those signatures. A module that held a view from either context across a
set, or another borrow of the context such as a header it then stores in filter state, copies the
value first. The cluster ABI documentation promised that the value
``envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_bytes`` returns stays valid for
the whole host selection callback, which Envoy never kept across a set of the same key, so it now
says the value is valid until the module sets the same key again. The cert validator getter's
documentation now says the same, and its setter's no longer names a read-only key, which filter
state does not have. Envoy's behavior does not change.
