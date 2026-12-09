Removed ``EnvoyAsyncHostSelectionComplete::request_context`` from the Rust SDK. It let safe code read the
request's load balancing context through a completion that a module can hold on another thread, after
Envoy had freed the context with the request, since Envoy reports the end of a request only through
``AsyncHostSelectionHandle::cancel``. A module that needs request data to finish an async host selection
copies it from the context passed to ``ClusterLb::choose_host`` before it returns
``HostSelectionResult::AsyncPending``.
