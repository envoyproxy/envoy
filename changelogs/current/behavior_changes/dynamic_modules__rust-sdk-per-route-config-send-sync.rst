Changed the Rust SDK of the dynamic modules HTTP filter to require ``Send + Sync`` of a per-route
configuration. Envoy shares one per-route configuration across every worker thread, but the SDK
accepted a ``Box<dyn Any>`` and shared it as an ``Arc<dyn Any>``, so safe module code could keep a
``Cell`` or an ``Rc`` in it and race on it. ``NewHttpFilterPerRouteConfigFunction`` now returns
``Option<Box<dyn Any + Send + Sync>>`` and ``EnvoyHttpFilter::get_most_specific_route_config``
returns ``Option<Arc<dyn Any + Send + Sync>>``. This breaks the source of a module whose per-route
configuration is not ``Send + Sync``, which has to move that state behind a lock or an atomic.
