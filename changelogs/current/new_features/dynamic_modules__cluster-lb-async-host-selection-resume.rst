Added ``envoy_dynamic_module_callback_cluster_lb_async_host_selection_resume`` and the optional
``envoy_dynamic_module_on_cluster_lb_resume_host_selection`` hook for dynamic module clusters. A
module whose host selection is pending asks for the hook from any thread, and Envoy calls it on the
load balancer's thread while the selection is still in flight, with the request's context valid
during the call, so the module can read the request and set its filter state or dynamic metadata
before it completes the selection. The Rust SDK exposes them as
``EnvoyAsyncHostSelectionComplete::resume`` and ``ClusterLb::on_resume_host_selection``, and a
module's own implementation of ``EnvoyAsyncHostSelectionComplete``, such as a test double, adds
``resume``.
