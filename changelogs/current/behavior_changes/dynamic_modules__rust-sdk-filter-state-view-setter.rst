Changed the Rust SDK of the dynamic modules cert validator and cluster so that a filter state value
cannot be read after the module's own setter replaced it. The getters return a view of a value that
the setter frees when it sets the same key, and the setters took ``&self``, so a module could hold
the view across the setter and read freed memory. ``EnvoyCertValidator::set_filter_state`` and
``ClusterLbContext::set_filter_state_bytes`` and ``set_filter_state_typed`` now take ``&mut self``,
``CertValidatorConfig::do_verify_cert_chain`` takes ``&mut EnvoyCertValidator`` and
``ClusterLb::choose_host`` takes ``Option<&mut dyn ClusterLbContext>``, so a module that implements
either trait changes that signature. The cluster ABI documentation now says that the value
``envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_bytes`` returns is valid until
the module sets the same key again, as the HTTP filter's documentation says.
