Changed the Rust SDK of the dynamic modules cluster to take a shared reference in every hook of the
``Cluster`` trait. Envoy runs ``Cluster::on_worker_event`` and ``Cluster::new_load_balancer`` on
worker threads while a main thread hook of the same cluster can be running, and it can call
``new_load_balancer`` on the main thread from inside a hook that adds or removes hosts, including
``on_server_initialized``. The SDK handed the main thread hooks a ``&mut self``, so a module that
changed a plain field there raced with a worker that read it, or held a mutable reference while the
nested hook read the same cluster, which is undefined behavior. ``Cluster::on_init``,
``on_server_initialized``, ``on_drain_started``, ``on_shutdown`` and ``on_http_callout_done`` now
take ``&self``. This breaks the source of a module that implements the trait. It changes those
signatures and keeps the state that its hooks change in a ``Mutex``, a ``RwLock`` or an atomic, since
the trait requires ``Sync`` and a ``Cell`` or a ``RefCell`` does not compile. It holds no lock that
``Cluster::new_load_balancer`` or ``ClusterLb::on_host_membership_update`` takes across a call that
adds, removes or updates hosts, since Envoy can call either hook on the main thread before such a
call returns.
