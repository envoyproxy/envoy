use crate::buffer::EnvoyBuffer;
use crate::{
  abi,
  bytes_to_module_buffer,
  drop_wrapped_c_void_ptr,
  ffi_export,
  str_to_module_buffer,
  strs_to_module_buffers,
  wrap_into_c_void_ptr,
  CompletionCallback,
  EnvoyCounterId,
  EnvoyCounterVecId,
  EnvoyGaugeId,
  EnvoyGaugeVecId,
  EnvoyHistogramId,
  EnvoyHistogramVecId,
  NEW_CLUSTER_CONFIG_FUNCTION,
};
#[cfg(any(test, feature = "mock"))]
use mockall::*;
use std::any::Any;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::Arc;

// Storage type for typed worker-slot payloads: a `Box<dyn Any + Send + Sync>` boxed once more
// so the outer pointer is thin and survives the C ABI round-trip.
type WorkerSlotPayload = Box<dyn Any + Send + Sync>;

/// The module-side cluster configuration.
///
/// This trait must be implemented by the module to handle cluster configuration.
/// The object is created when the corresponding Envoy cluster configuration is loaded, and
/// it is dropped when the corresponding Envoy cluster configuration is destroyed. Envoy drops it
/// on the main thread, once nothing that uses the configuration remains, which can be after the
/// [`Cluster`] when a worker slot payload or a pending async host selection outlives it.
///
/// Implementations must be `Send + Sync` since they may be accessed from multiple threads.
pub trait ClusterConfig: Send + Sync {
  /// Create a new cluster instance.
  ///
  /// This is called when a new cluster is created from this configuration.
  /// The `envoy_cluster` provides access to Envoy's cluster operations such as
  /// adding/removing hosts.
  fn new_cluster(&self, envoy_cluster: &dyn EnvoyCluster) -> Box<dyn Cluster>;
}

/// The module-side cluster instance.
///
/// This trait must be implemented by the module to handle cluster lifecycle events.
/// The object is created per cluster and is responsible for host discovery.
///
/// Every hook takes `&self`, and implementations must be `Send + Sync`, so a module keeps the state
/// that its hooks change behind a lock or in an atomic. Envoy calls [`Cluster::on_worker_event`] on
/// every worker thread and [`Cluster::new_load_balancer`] on the main thread and every worker
/// thread. It calls the other hooks on the main thread, and a worker can be inside one of those two
/// hooks at the same time.
///
/// A call that adds, removes or updates hosts can run other hooks on the main thread before it
/// returns. It runs [`ClusterLb::on_host_membership_update`] once the cluster has a load balancer
/// there. A call that removes hosts that still wait for their first active health check, or adds a
/// host whose first check fails at once, can finish warming the cluster, which runs
/// [`Cluster::new_load_balancer`]. A module therefore does not hold a lock that either of those
/// hooks takes across such a call, since the nested hook would deadlock.
pub trait Cluster: Send + Sync {
  /// Called when cluster initialization begins.
  ///
  /// The module should perform initial host discovery (e.g., add hosts via
  /// [`EnvoyCluster::add_hosts`]) and then call [`EnvoyCluster::pre_init_complete`]
  /// to signal that the initial set of hosts is ready.
  fn on_init(&self, envoy_cluster: &dyn EnvoyCluster);

  /// Create a new load balancer instance for a worker thread.
  ///
  /// Each worker thread gets its own load balancer instance. The `envoy_lb`
  /// provides thread-local access to the cluster's host set.
  ///
  /// Return `Some(lb)` if this cluster implements host selection, or `None` if the cluster
  /// only provides host discovery and Envoy should use its native load balancer.
  /// When returning `None`, Envoy will use the standard load balancer factory based on
  /// `lb_policy` + `common_lb_config` (e.g., zone-aware or locality-weighted routing).
  /// The module's `choose_host` hook will never be called if this returns `None`.
  fn new_load_balancer(
    &self,
    envoy_lb: &dyn EnvoyClusterLoadBalancer,
  ) -> Option<Box<dyn ClusterLb>>;

  /// Called on the main thread when a new event is scheduled via
  /// [`EnvoyClusterScheduler::commit`] for this [`Cluster`].
  ///
  /// * `envoy_cluster` can be used to interact with the underlying Envoy cluster object.
  /// * `event_id` is the ID of the event that was scheduled with [`EnvoyClusterScheduler::commit`]
  ///   to distinguish multiple scheduled events.
  fn on_scheduled(&self, _envoy_cluster: &dyn EnvoyCluster, _event_id: u64) {}

  /// Called on every worker thread once per main-thread fan-out posted by the module. The
  /// default implementation is a no-op.
  ///
  /// * `envoy_cluster` provides access to the underlying Envoy cluster object.
  /// * `event_id` is the module-defined identifier supplied at the main-thread fan-out call site.
  fn on_worker_event(&self, _envoy_cluster: &dyn EnvoyCluster, _event_id: u64) {}

  /// Called when the server initialization is complete (PostInit lifecycle stage).
  ///
  /// This is called on the main thread once the clusters and listeners that Envoy waits for at
  /// startup have initialized, and before workers are started. A cluster that was added while Envoy
  /// still waited for its listeners can be warming at this point, and a cluster that is created
  /// after this stage never gets this call. This is the appropriate place to start background
  /// discovery tasks or establish connections that depend on the server being fully operational.
  fn on_server_initialized(&self, _envoy_cluster: &dyn EnvoyCluster) {}

  /// Called when Envoy begins draining.
  ///
  /// This is called on the main thread before workers are stopped. The module can still use
  /// cluster operations during drain. This is the appropriate place to stop accepting new hosts,
  /// close persistent connections, or de-register from service discovery.
  fn on_drain_started(&self, _envoy_cluster: &dyn EnvoyCluster) {}

  /// Called when Envoy is about to exit (ShutdownExit lifecycle stage).
  ///
  /// The module must invoke [`CompletionCallback::done`] exactly once when it has finished
  /// cleanup. Envoy will wait for the callback before terminating. This is the appropriate
  /// place to flush batched data, close gRPC connections, or signal external systems.
  fn on_shutdown(&self, _envoy_cluster: &dyn EnvoyCluster, completion: CompletionCallback) {
    completion.done();
  }

  /// Called on the main thread when an HTTP callout initiated by
  /// [`EnvoyCluster::send_http_callout`] receives a response or fails. Envoy reports a failure from
  /// a later callback, and does not call this for the callouts in flight when the cluster is
  /// destroyed.
  ///
  /// * `envoy_cluster` can be used to interact with the underlying Envoy cluster object.
  /// * `callout_id` is the ID of the callout returned by [`EnvoyCluster::send_http_callout`].
  /// * `result` is the result of the callout.
  /// * `response_headers` is a list of key-value pairs of the response headers. This is optional.
  /// * `response_body` is the response body chunks. This is optional.
  fn on_http_callout_done(
    &self,
    _envoy_cluster: &dyn EnvoyCluster,
    _callout_id: u64,
    _result: abi::envoy_dynamic_module_type_http_callout_result,
    _response_headers: Option<&[(EnvoyBuffer, EnvoyBuffer)]>,
    _response_body: Option<&[EnvoyBuffer]>,
  ) {
  }
}

/// The result of a host selection operation.
///
/// This enum represents the three possible outcomes of [`ClusterLb::choose_host`]:
/// synchronous success, synchronous failure, or async pending.
pub enum HostSelectionResult {
  /// A host was selected synchronously.
  Selected(abi::envoy_dynamic_module_type_cluster_host_envoy_ptr),
  /// No host is available and no async resolution will occur.
  NoHost,
  /// The module needs to perform async work (e.g., DNS resolution) before selecting a host.
  /// The module must eventually call
  /// [`EnvoyAsyncHostSelectionComplete::complete`] to deliver the result,
  /// unless [`AsyncHostSelectionHandle::cancel`] is called first.
  AsyncPending(Box<dyn AsyncHostSelectionHandle>),
}

/// A host's IP address and port as packed integers.
///
/// This is the decoded form of the packed address returned by
/// [`EnvoyClusterLoadBalancer::get_member_update_host_packed_address`]. The address bytes are in
/// network byte order and the port is in host byte order, letting a module key its own host map by
/// an integer rather than a formatted string.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum PackedAddress {
  /// An IPv4 address (4 bytes, network byte order) and port (host byte order).
  V4([u8; 4], u16),
  /// An IPv6 address (16 bytes, network byte order) and port (host byte order).
  V6([u8; 16], u16),
}

/// A handle that Envoy releases once it is done with an asynchronous host selection.
///
/// Envoy calls [`AsyncHostSelectionHandle::cancel`] once it is done with the selection. That
/// happens when the request gives the selection up first, such as on a stream timeout, and also
/// after Envoy delivered the result the module passed to
/// [`EnvoyAsyncHostSelectionComplete::complete`]. The handle is dropped right after the call. A
/// module that must know whether it already completed the selection records whether it called
/// `complete`, and after a cancellation it must not call the async completion callback for this
/// operation.
///
/// Envoy calls `cancel` on the thread that called [`ClusterLb::choose_host`], and a module thread
/// can be inside `complete` for the same selection at that moment. A request can hold the
/// selection after its cluster was removed or replaced, so `cancel` and the drop can run after the
/// [`ClusterLb`] and the [`Cluster`] are dropped, though always before the [`ClusterConfig`] is.
/// The handle therefore must not reach load balancer or cluster state it does not own.
pub trait AsyncHostSelectionHandle: Send {
  /// Called once when Envoy is done with the selection, after a delivered result as well as on a
  /// cancellation. After this call, the module must not deliver a result for this operation. The
  /// selection's request context may already be gone, so this must not read it.
  fn cancel(&mut self);
}

/// Envoy-side async host selection completion callback.
///
/// This is passed to [`ClusterLb::choose_host`] and must be stored by the module when returning
/// [`HostSelectionResult::AsyncPending`]. The module calls
/// [`EnvoyAsyncHostSelectionComplete::complete`] to deliver the async result.
///
/// The completion gives no access to the request's context. Envoy owns that context and frees it
/// when the request ends, and it reports that end to the module only through
/// [`AsyncHostSelectionHandle::cancel`], which can run while Envoy is already tearing the request
/// down, so a module cannot order a read of the context against that teardown. A module that
/// needs request data to finish the selection, such as a header or the hash key, copies it from
/// the `context` passed to [`ClusterLb::choose_host`] before it returns
/// [`HostSelectionResult::AsyncPending`], or hands the completion back with
/// [`EnvoyAsyncHostSelectionComplete::resume`] and finishes the selection in
/// [`ClusterLb::on_resume_host_selection`], where Envoy passes the live context.
///
/// Envoy implements this trait. A module's tests use the `mock` feature's
/// `MockEnvoyAsyncHostSelectionComplete`.
///
/// ```compile_fail,E0599
/// use envoy_proxy_dynamic_modules_rust_sdk::EnvoyAsyncHostSelectionComplete;
///
/// fn read_request_context(completion: Box<dyn EnvoyAsyncHostSelectionComplete>) {
///   let _ = completion.request_context();
/// }
/// ```
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyAsyncHostSelectionComplete: Send {
  /// Passes the async host selection result to Envoy and consumes the completion. `host` is the
  /// selected host, or `None` on failure; `details` describes the outcome.
  ///
  /// The module may call this from any thread, inside [`ClusterLb::choose_host`] included. Envoy
  /// delivers the result later on the thread that called `choose_host`, never inside this call.
  /// Envoy drops the result when `choose_host` answered synchronously and when the selection was
  /// cancelled first. When the load balancer is destroyed, Envoy fails every selection still in
  /// flight with no host and drops any result that arrives after that. Envoy tells selections
  /// apart by their request context, which every attempt of the same request shares and which a
  /// later request can reuse once the earlier one is gone, so a result that arrives after another
  /// selection with the same context has started on this load balancer counts as the result of
  /// that selection. A module that holds one lock across `complete` and
  /// [`AsyncHostSelectionHandle::cancel`] for a selection, and skips `complete` once `cancel` has
  /// run, never hands Envoy such a result.
  fn complete(
    self: Box<Self>,
    host: Option<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>,
    details: &str,
  );

  /// Hands the completion back to Envoy and asks it to call [`ClusterLb::on_resume_host_selection`]
  /// with `token` and the request's context, so the module can read the request and set its filter
  /// state or dynamic metadata before it picks the host. That call passes a new completion, which
  /// the module completes or resumes again.
  ///
  /// The module may call this from any thread, inside [`ClusterLb::choose_host`] included. Envoy
  /// matches the resume to the selection in flight for the request's context when it is called,
  /// as it does a completion, and calls the hook later on the thread that called `choose_host`,
  /// never inside this call. It skips the hook when that selection is cancelled or completed first,
  /// when another selection starts on the same context first, or when the load balancer is
  /// destroyed, which fails the selection with no host. Every attempt of a request shares its
  /// context, and a later request can reuse it once the earlier one is gone, so a resume called
  /// after its selection ended and another started on the same context runs for that other
  /// selection, which [`ClusterLb::on_resume_host_selection`] says how to ignore.
  fn resume(self: Box<Self>, token: u64);
}

/// The module-side load balancer instance.
///
/// This trait must be implemented by the module to select hosts for requests.
/// One instance is created per worker thread.
pub trait ClusterLb: Send {
  /// Select a host for a request.
  ///
  /// The `context` provides access to per-request information such as downstream headers,
  /// hash keys, override host, and retry state, and (via
  /// [`ClusterLbContext::worker_timer_new`]) lets the module arm a per-worker timer from the
  /// request path. It may be `None` if no context is available (e.g., health check requests).
  ///
  /// The `async_completion` callback must be used when returning
  /// [`HostSelectionResult::AsyncPending`]. The module stores it and later calls
  /// [`EnvoyAsyncHostSelectionComplete::complete`] to deliver the result.
  /// For synchronous results, `async_completion` can be ignored.
  ///
  /// The `context` is valid only during this call. A module that returns
  /// [`HostSelectionResult::AsyncPending`] copies what it needs from it before returning. It is a
  /// mutable borrow because its filter state setters free a value that a getter returned.
  fn choose_host(
    &mut self,
    context: Option<&mut dyn ClusterLbContext>,
    async_completion: Box<dyn EnvoyAsyncHostSelectionComplete>,
  ) -> HostSelectionResult;

  /// Called when the set of hosts in the cluster changes.
  ///
  /// The `envoy_lb` provides access to the updated host set and to the hosts that were added or
  /// removed via [`EnvoyClusterLoadBalancer::get_member_update_host`], or their addresses via
  /// [`EnvoyClusterLoadBalancer::get_member_update_host_address`].
  ///
  /// After this callback returns, the standard host query methods reflect the new state.
  ///
  /// Override this to rebuild internal data structures (e.g., hash rings, address-to-index
  /// maps) when the host set changes. The default implementation is a no-op.
  fn on_host_membership_update(
    &mut self,
    _envoy_lb: &dyn EnvoyClusterLoadBalancer,
    _num_hosts_added: usize,
    _num_hosts_removed: usize,
  ) {
  }

  /// Called on the worker thread when a timer created via
  /// [`EnvoyClusterLoadBalancer::worker_timer_new`] fires.
  ///
  /// The `timer` is a non-owning reference to the timer that fired. The module re-arms it by
  /// calling [`EnvoyClusterWorkerTimer::enable`] for periodic behavior, or
  /// [`EnvoyClusterWorkerTimer::disable`] to stop it. The default implementation is a no-op.
  fn on_worker_timer_fired(
    &mut self,
    _envoy_lb: &dyn EnvoyClusterLoadBalancer,
    _timer: &dyn EnvoyClusterWorkerTimer,
  ) {
  }

  /// Called on the worker thread after the module handed a selection's completion back with
  /// [`EnvoyAsyncHostSelectionComplete::resume`], while the selection is still in flight.
  ///
  /// `token` is the value the module passed to `resume`. The `context` is the selection's request
  /// context, valid only during this call, so the module reads what it needs and sets filter state
  /// or dynamic metadata here. It finishes the selection with `completion`, here or later, or
  /// resumes it again. The default fails the selection with no host and the details
  /// `async_host_selection_resume_unhandled`.
  ///
  /// A resume called after its selection ended, once a retry or a later request started another
  /// selection on the same context, arrives here for that other selection. A module that forgets a
  /// token in [`AsyncHostSelectionHandle::cancel`] and drops `completion` without completing it for
  /// a token it no longer tracks leaves that selection untouched.
  fn on_resume_host_selection(
    &mut self,
    _envoy_lb: &dyn EnvoyClusterLoadBalancer,
    _context: &mut dyn ClusterLbContext,
    _token: u64,
    completion: Box<dyn EnvoyAsyncHostSelectionComplete>,
  ) {
    completion.complete(None, "async_host_selection_resume_unhandled");
  }
}

/// Per-request context available during [`ClusterLb::choose_host`].
///
/// This provides access to downstream request information for making load balancing decisions
/// such as header-based routing, consistent hashing, and retry-aware host selection.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait ClusterLbContext {
  /// Compute a hash key from the request context for consistent hashing.
  ///
  /// Returns `Some(hash)` if a hash key was computed, `None` otherwise.
  fn compute_hash_key(&self) -> Option<u64>;

  /// Returns the number of downstream request headers.
  fn get_downstream_headers_size(&self) -> usize;

  /// Returns all downstream request headers as a vector of borrowed (key, value) pairs.
  ///
  /// Returns an empty vector if no headers are available.
  fn get_downstream_headers<'a>(&'a self) -> Vec<(EnvoyBuffer<'a>, EnvoyBuffer<'a>)>;

  /// Returns a downstream request header value by key and index.
  ///
  /// Since a header key can have multiple values, the `index` parameter selects a specific value.
  /// Returns `Some((value, total_count))` where `total_count` is the number of values for the key,
  /// or `None` if the header was not found at the given index.
  fn get_downstream_header<'a>(
    &'a self,
    key: &str,
    index: usize,
  ) -> Option<(EnvoyBuffer<'a>, usize)>;

  /// Returns the maximum number of times host selection should be retried if the chosen host
  /// is rejected by [`ClusterLbContext::should_select_another_host`].
  fn get_host_selection_retry_count(&self) -> u32;

  /// Checks whether the load balancer should reject the given host and retry selection.
  ///
  /// This is used during retries to avoid selecting hosts that were already attempted.
  /// The host is identified by priority and index within the healthy host list at that priority.
  fn should_select_another_host(&self, priority: u32, index: usize) -> bool;

  /// Returns the override host address and strict mode flag from the context.
  ///
  /// Override host allows upstream filters to direct the load balancer to prefer a specific host
  /// by address. Returns `Some((address, strict))` if an override host is set, `None` otherwise.
  /// When `strict` is true, the load balancer should return no host if the override is not valid.
  fn get_override_host<'a>(&'a self) -> Option<(EnvoyBuffer<'a>, bool)>;

  /// Returns the requested server name (SNI) from the downstream connection.
  ///
  /// Returns `None` if the downstream connection or SNI is not available.
  fn get_downstream_connection_sni<'a>(&'a self) -> Option<EnvoyBuffer<'a>>;

  /// Returns the bytes value of a `Router::StringAccessor` filter state stored on the request.
  ///
  /// This lets a cluster consume filter state that an upstream HTTP filter set via
  /// `EnvoyHttpFilter::set_filter_state_bytes` (or anything else that stores a `StringAccessor`)
  /// to make a host-selection decision.
  ///
  /// Returns `None` if the request has no stream info, the key is not present, or the stored
  /// value is not a `StringAccessor`. The returned buffer borrows from Envoy, so it ends before
  /// the next call of [`ClusterLbContext::set_filter_state_bytes`] or
  /// [`ClusterLbContext::set_filter_state_typed`], which free the value when they set its key.
  fn get_filter_state_bytes<'a>(&'a self, key: &[u8]) -> Option<EnvoyBuffer<'a>>;

  /// Returns the serialized bytes of a typed filter state object stored on the request.
  ///
  /// Works for any filter state object whose registered `ObjectFactory` produces an object that
  /// supports `serializeAsString` — e.g. one set by an upstream HTTP filter via
  /// `EnvoyHttpFilter::set_filter_state_typed`.
  ///
  /// Returns `None` if the request has no stream info, the key is not present, or the object
  /// does not support serialization. The returned buffer borrows from Envoy and is valid until
  /// the end of the current host-selection callback.
  fn get_filter_state_typed<'a>(&'a self, key: &[u8]) -> Option<EnvoyBuffer<'a>>;

  /// Stores a `Router::StringAccessor` filter state on the request under `key`, so a later filter,
  /// the access log (`%FILTER_STATE(key:PLAIN)%`), or another consumer can read it back on the
  /// same request. The value is stored with FilterChain life span. If the key does not exist it is
  /// created.
  ///
  /// Setting a key replaces its value, which frees the value that
  /// [`ClusterLbContext::get_filter_state_bytes`] returned for it, so this takes `&mut self` and
  /// cannot run while such a view is held. Setting the key after the view is dropped compiles:
  ///
  /// ```
  /// use envoy_proxy_dynamic_modules_rust_sdk::cluster::ClusterLbContext;
  ///
  /// fn set_a_key_after_the_view(context: &mut dyn ClusterLbContext) {
  ///   let view = context.get_filter_state_bytes(b"key");
  ///   drop(view);
  ///   context.set_filter_state_bytes(b"key", b"new value");
  /// }
  /// ```
  ///
  /// Holding the view across the setter does not:
  ///
  /// ```compile_fail,E0502
  /// use envoy_proxy_dynamic_modules_rust_sdk::cluster::ClusterLbContext;
  ///
  /// fn use_a_view_after_the_setter(context: &mut dyn ClusterLbContext) {
  ///   let view = context.get_filter_state_bytes(b"key");
  ///   context.set_filter_state_bytes(b"key", b"new value");
  ///   drop(view);
  /// }
  /// ```
  ///
  /// Returns true on success, false if the request has no stream info.
  fn set_filter_state_bytes(&mut self, key: &[u8], value: &[u8]) -> bool;

  /// Stores a typed filter state on the request under `key` via the key's registered
  /// `ObjectFactory`, so a built-in Envoy filter that reads the key as a typed object can consume
  /// it. The value is stored with FilterChain life span.
  ///
  /// Like [`ClusterLbContext::set_filter_state_bytes`], this takes `&mut self`, since setting a key
  /// frees the value that [`ClusterLbContext::get_filter_state_bytes`] returned for it:
  ///
  /// ```compile_fail,E0502
  /// use envoy_proxy_dynamic_modules_rust_sdk::cluster::ClusterLbContext;
  ///
  /// fn use_a_view_after_the_typed_setter(context: &mut dyn ClusterLbContext) {
  ///   let view = context.get_filter_state_bytes(b"key");
  ///   context.set_filter_state_typed(b"key", b"new value");
  ///   drop(view);
  /// }
  /// ```
  ///
  /// Returns true on success, false if the request has no stream info, no `ObjectFactory` is
  /// registered for the key, or the factory fails to create the object.
  fn set_filter_state_typed(&mut self, key: &[u8], value: &[u8]) -> bool;

  /// Returns the value of a per-host stat for the given host pointer. The module must ensure
  /// `host` still belongs to the cluster's host set. Returns 0 if the host pointer is null.
  fn get_host_stat(
    &self,
    host: abi::envoy_dynamic_module_type_cluster_host_envoy_ptr,
    stat: abi::envoy_dynamic_module_type_host_stat,
  ) -> u64;

  /// Sets a number value on the request's dynamic metadata under `namespace` and `key`,
  /// overwriting any existing value. The value is observable in the access log via
  /// `%DYNAMIC_METADATA(namespace:key)%`.
  ///
  /// Returns `true` if the value was set, `false` if the request has no stream info.
  fn set_dynamic_metadata_number(&self, namespace: &str, key: &str, value: f64) -> bool;

  /// Sets a string value on the request's dynamic metadata under `namespace` and `key`,
  /// overwriting any existing value. The value is observable in the access log via
  /// `%DYNAMIC_METADATA(namespace:key)%`.
  ///
  /// Returns `true` if the value was set, `false` if the request has no stream info.
  fn set_dynamic_metadata_string(&self, namespace: &str, key: &str, value: &str) -> bool;

  /// Sets multiple string-typed dynamic metadata entries on the request under `namespace` in a
  /// single call.
  ///
  /// Equivalent to calling [`Self::set_dynamic_metadata_string`] once per entry but resolves the
  /// namespace and merges into the metadata struct only once. Existing entries with the same key
  /// are overwritten. Within `entries`, a later entry overwrites an earlier one with the same key.
  /// An empty `entries` is a no-op and does not create the namespace.
  ///
  /// Returns `true` if the values were set, `false` if the request has no stream info.
  fn set_dynamic_metadata_string_batch<'a>(
    &self,
    namespace: &'a str,
    entries: &'a [(&'a str, &'a str)],
  ) -> bool;

  /// Merges a serialized `google.protobuf.Struct` into the request's dynamic metadata under
  /// `namespace`. Existing entries with the same key are overwritten. An empty struct is a no-op
  /// and does not create the namespace.
  ///
  /// Returns `true` if the struct was merged, `false` if the request has no stream info or the
  /// buffer does not parse as a `google.protobuf.Struct`.
  fn set_dynamic_metadata_struct(&self, namespace: &str, serialized_struct: &[u8]) -> bool;

  /// Sets the `typed_filter_metadata` entry of the request's dynamic metadata under `namespace`
  /// from a serialized `google.protobuf.Any`, replacing an existing entry.
  ///
  /// Returns `true` if the entry was set, `false` if the request has no stream info or the buffer
  /// does not parse as a `google.protobuf.Any` with a type URL.
  fn set_dynamic_typed_metadata(&self, namespace: &str, serialized_any: &[u8]) -> bool;

  /// Creates a per-worker timer on this request's worker dispatcher.
  ///
  /// The worker dispatcher is captured on this load balancer during host selection for a request
  /// with a downstream connection, so this is callable during [`ClusterLb::choose_host`] once such
  /// a request has run on this worker. A worker whose load balancer has only served async client
  /// streams gets `None`. The timer is not armed on creation. Call
  /// [`EnvoyClusterWorkerTimer::enable`] to arm it. When it fires,
  /// [`ClusterLb::on_worker_timer_fired`] is invoked on this same worker thread.
  ///
  /// Returns `None` if no worker dispatcher is available. The returned handle owns the underlying
  /// Envoy timer and destroys it when dropped, which must happen on this worker thread.
  fn worker_timer_new(&self) -> Option<Box<dyn EnvoyClusterWorkerTimer>>;
}

/// Envoy-side cluster operations available to the module.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyCluster: Send + Sync {
  /// Add multiple hosts to the cluster in a single batch operation.
  ///
  /// Each address must be in `ip:port` format (e.g., `127.0.0.1:8080`).
  /// Each weight must be between 1 and 128. The `addresses` and `weights` slices must have the
  /// same length.
  ///
  /// This triggers only one priority set update regardless of how many hosts are added, avoiding
  /// the overhead of updating the priority set per host.
  ///
  /// Returns the host pointers if all hosts were added successfully, or `None` if any host failed
  /// (e.g., invalid address or weight) or `addresses` and `weights` have different lengths. On
  /// failure, no hosts are added.
  fn add_hosts(
    &self,
    addresses: &[String],
    weights: &[u32],
  ) -> Option<Vec<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>>;

  /// Add multiple hosts with logical hostnames in a single batch operation.
  ///
  /// Each non-empty hostname is stored separately from its corresponding `ip:port` address and is
  /// available to upstream features such as automatic SNI and SAN validation. An empty hostname
  /// uses the same synthesized hostname as [`EnvoyCluster::add_hosts`]. `hostnames` must have the
  /// same length as `addresses`.
  fn add_hosts_with_hostnames(
    &self,
    addresses: &[String],
    hostnames: &[String],
    weights: &[u32],
  ) -> Option<Vec<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>>;

  /// Remove multiple hosts from the cluster in a single batch operation.
  ///
  /// The host pointers must have been returned by a previous [`EnvoyCluster::add_hosts`] call.
  ///
  /// This triggers only one priority set update regardless of how many hosts are removed.
  ///
  /// Returns the number of hosts that were successfully removed. Hosts not found in the cluster
  /// are skipped.
  fn remove_hosts(&self, hosts: &[abi::envoy_dynamic_module_type_cluster_host_envoy_ptr]) -> usize;

  /// Signal that the cluster's initial host discovery is complete.
  ///
  /// This must be called from [`ClusterConfig::new_cluster`] onward to allow Envoy to start
  /// routing traffic to this cluster. Called before [`Cluster::on_init`] returns, for example
  /// inside [`ClusterConfig::new_cluster`], it takes effect once [`Cluster::on_init`] returns.
  /// Otherwise it takes effect from a later callback on the main thread.
  fn pre_init_complete(&self);

  /// Back the cluster's cross-priority host map with a persistent map instead of the default
  /// flat map, so that each host update costs O(log N) instead of a full copy of the map. In
  /// exchange a lookup by address costs O(log N) rather than O(1).
  ///
  /// This is optional and must be called during [`Cluster::on_init`] before any host is added.
  /// A call made after a host has been added has no effect and is reported as a bug.
  fn use_persistent_host_map(&self);

  /// Add multiple hosts to the cluster with per-host locality and metadata.
  ///
  /// Each address must be in `ip:port` format (e.g., `127.0.0.1:8080`).
  /// Each weight must be between 1 and 128. All per-host slices must have the same length.
  ///
  /// `localities` specifies (region, zone, sub_zone) for each host. An empty string indicates
  /// no value for that field.
  ///
  /// `metadata` specifies endpoint metadata as (filter_name, key, value) triples per host.
  /// All values are stored as strings. Pass an empty inner slice for hosts with no metadata.
  /// The number of triples per host must be the same for all hosts (pad with empty triples
  /// if needed) or the outer slice can be empty to skip metadata entirely.
  ///
  /// Returns the host pointers on success, or `None` if any host failed or the per-host slice
  /// lengths are inconsistent.
  fn add_hosts_with_locality(
    &self,
    addresses: &[String],
    weights: &[u32],
    localities: &[(String, String, String)],
    metadata: &[Vec<(String, String, String)>],
  ) -> Option<Vec<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>>;

  /// Add multiple hosts to the cluster at the specified priority level in a single batch operation.
  ///
  /// This is the priority-aware version of [`EnvoyCluster::add_hosts`]. Only modules that manage
  /// hosts across multiple priority levels need to use this.
  ///
  /// Each address must be in `ip:port` format (e.g., `127.0.0.1:8080`).
  /// Each weight must be between 1 and 128.
  ///
  /// Returns the host pointers if all hosts were added successfully, or `None` if any host failed
  /// or `addresses` and `weights` have different lengths.
  /// Also returns `None` if `priority` is above 0 and this is the local cluster, which
  /// `local_cluster_name` names in the bootstrap.
  fn add_hosts_to_priority(
    &self,
    priority: u32,
    addresses: &[String],
    weights: &[u32],
  ) -> Option<Vec<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>>;

  /// Add multiple hosts to the cluster at the specified priority level with per-host locality and
  /// metadata in a single batch operation.
  ///
  /// This is the priority-aware version of [`EnvoyCluster::add_hosts_with_locality`]. Only modules
  /// that manage hosts across multiple priority levels need to use this.
  ///
  /// Each address must be in `ip:port` format. Each weight must be between 1 and 128.
  ///
  /// Returns the host pointers on success, or `None` if any host failed or the per-host slice
  /// lengths are inconsistent.
  /// Also returns `None` if `priority` is above 0 and this is the local cluster, which
  /// `local_cluster_name` names in the bootstrap.
  fn add_hosts_with_locality_to_priority(
    &self,
    priority: u32,
    addresses: &[String],
    weights: &[u32],
    localities: &[(String, String, String)],
    metadata: &[Vec<(String, String, String)>],
  ) -> Option<Vec<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>>;

  /// Add multiple hosts with logical hostnames at the specified priority level, including
  /// per-host locality and metadata.
  ///
  /// Each non-empty hostname is stored separately from its corresponding `ip:port` address and is
  /// available to upstream features such as automatic SNI and SAN validation. An empty hostname
  /// uses the same synthesized hostname as [`EnvoyCluster::add_hosts_with_locality_to_priority`].
  /// `hostnames` must have the same length as `addresses`.
  ///
  /// Returns the host pointers on success, or `None` if any host failed or the per-host slice
  /// lengths are inconsistent.
  /// Also returns `None` if `priority` is above 0 and this is the local cluster, which
  /// `local_cluster_name` names in the bootstrap.
  fn add_hosts_with_hostnames_and_locality_to_priority(
    &self,
    priority: u32,
    addresses: &[String],
    hostnames: &[String],
    weights: &[u32],
    localities: &[(String, String, String)],
    metadata: &[Vec<(String, String, String)>],
  ) -> Option<Vec<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>>;

  /// Update the health status of a host.
  ///
  /// This allows the module to mark hosts as unhealthy, degraded, or healthy based on
  /// external health information (e.g., from a custom service discovery system).
  ///
  /// Returns true if the host was found and updated, false otherwise.
  fn update_host_health(
    &self,
    host: abi::envoy_dynamic_module_type_cluster_host_envoy_ptr,
    health_status: abi::envoy_dynamic_module_type_host_health,
  ) -> bool;

  /// Look up a host by its address string across all priorities and return the host pointer.
  ///
  /// This uses the cross-priority host map internally, so the lookup is O(1) with the default flat
  /// host map, or O(log N) if the cluster selected the persistent host map via
  /// [`EnvoyCluster::use_persistent_host_map`].
  /// The address must match the format "ip:port" (e.g., "10.0.0.1:8080").
  ///
  /// Returns the host pointer if found, or `None` if the address is not in the cluster.
  fn find_host_by_address(
    &self,
    address: &str,
  ) -> Option<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>;

  /// Create a new implementation of the [`EnvoyClusterScheduler`] trait.
  ///
  /// This can be used to schedule an event to the main thread where the cluster is running.
  ///
  /// This must only be called on the main thread, e.g. during the cluster creation or from the
  /// main thread hooks. Only the returned scheduler can be used from any thread.
  fn new_scheduler(&self) -> Box<dyn EnvoyClusterScheduler>;

  /// Posts the module's worker-event hook to every worker thread registered with the server's
  /// thread-local engine. The main thread is excluded. Must be called from the main thread. Called
  /// inside [`ClusterConfig::new_cluster`], the events are posted once it returns. Once Envoy
  /// stopped its workers at exit, this does nothing.
  fn run_on_all_workers(&self, event_id: u64);

  /// Publishes a raw opaque pointer to every registered thread's worker slot. Must be called
  /// from the main thread. Once Envoy stopped its workers at exit, the pointer is released through
  /// the destroy hook right away. Most callers should prefer the typed
  /// [`EnvoyClusterWorkerSlotExt::worker_slot_set`].
  fn worker_slot_set_raw(
    &self,
    data_ptr: abi::envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr,
  );

  /// Returns the raw opaque pointer most recently delivered to this thread's worker slot, or
  /// `NULL` if none. Callable from any thread that has a TLS registration. Most callers should
  /// prefer the typed [`EnvoyClusterWorkerSlotExt::worker_slot_get`].
  fn worker_slot_get_raw(
    &self,
  ) -> abi::envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr;

  /// This cluster's CDS name (`ClusterInfo::name()`). Available in any cluster-side callback.
  fn get_cluster_name<'a>(&'a self) -> EnvoyBuffer<'a>;

  /// Sends an HTTP request to the specified cluster and asynchronously delivers the response
  /// via [`Cluster::on_http_callout_done`].
  ///
  /// This must be called on the main thread. The request requires `:method`, `:path`, and `host`
  /// headers to be present. To call from other threads, use the scheduler mechanism to post an
  /// event to the main thread first. Off the main thread this reports an Envoy bug and returns
  /// `CannotCreateRequest`.
  ///
  /// Returns a tuple of the callout initialization result and the callout ID. The callout ID is
  /// only valid if the result is `Success`.
  fn send_http_callout<'a>(
    &self,
    cluster_name: &'a str,
    headers: &[(&'a str, &'a [u8])],
    body: Option<&'a [u8]>,
    timeout_milliseconds: u64,
  ) -> (abi::envoy_dynamic_module_type_http_callout_init_result, u64);
}

/// Type-safe access to the cluster's worker thread-local slot. Provided as an extension trait
/// because generic methods on `EnvoyCluster` would break its object safety, and modules receive
/// `&dyn EnvoyCluster` in their callbacks.
pub trait EnvoyClusterWorkerSlotExt {
  /// Publishes an `Arc<T>` to every registered thread's worker slot. Replaces any prior payload.
  /// Must be called from the main thread. Once Envoy stopped its workers at exit, `value` is
  /// dropped before this returns and the prior payload stays.
  fn worker_slot_set<T: Send + Sync + 'static>(&self, value: Arc<T>);

  /// Returns the current `Arc<T>` for this thread, or `None` if the slot has not been populated
  /// on this thread or the stored payload was not an `Arc<T>` of the requested type.
  fn worker_slot_get<T: Send + Sync + 'static>(&self) -> Option<Arc<T>>;
}

impl<C: EnvoyCluster + ?Sized> EnvoyClusterWorkerSlotExt for C {
  fn worker_slot_set<T: Send + Sync + 'static>(&self, value: Arc<T>) {
    let any_box: WorkerSlotPayload = Box::new(value);
    let outer: Box<WorkerSlotPayload> = Box::new(any_box);
    let raw =
      Box::into_raw(outer) as abi::envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr;
    self.worker_slot_set_raw(raw);
  }

  fn worker_slot_get<T: Send + Sync + 'static>(&self) -> Option<Arc<T>> {
    let raw = self.worker_slot_get_raw();
    if raw.is_null() {
      return None;
    }
    // SAFETY: raw came from a leaked Box<WorkerSlotPayload> stored in the slot. The slot keeps
    // the wrapping shared_ptr alive for at least the duration of this dispatcher tick on the
    // calling thread, so a shared borrow is valid here.
    let outer: &WorkerSlotPayload = unsafe { &*(raw as *const WorkerSlotPayload) };
    debug_assert!(
      outer.is::<Arc<T>>(),
      "worker_slot_get<T> called with type mismatch"
    );
    outer.downcast_ref::<Arc<T>>().cloned()
  }
}

/// Envoy-side load balancer operations available to the module.
///
/// This trait provides access to the cluster's host set for load balancing decisions.
/// It mirrors the standalone load balancer's [`EnvoyLoadBalancer`] trait, operating on the
/// cluster's priority set.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyClusterLoadBalancer: Send {
  /// Get the number of healthy hosts at the given priority level.
  fn get_healthy_host_count(&self, priority: u32) -> usize;

  /// Get a healthy host by index at the given priority level.
  ///
  /// Returns the host pointer, or `None` if the index is out of bounds.
  fn get_healthy_host(
    &self,
    priority: u32,
    index: usize,
  ) -> Option<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>;

  /// Get every healthy host at the given priority level in one ABI crossing.
  ///
  /// This reads the whole partition at once. [`EnvoyClusterLoadBalancer::get_healthy_host`] instead
  /// costs one crossing per host, which a module rebuilding its own view pays on every membership
  /// update.
  ///
  /// `hosts` is cleared first, then filled in the same order [`get_healthy_host`] reports. Returns
  /// `false` and leaves `hosts` empty when the priority level does not exist, or when the partition
  /// grows between the internal sizing and fill passes.
  ///
  /// [`get_healthy_host`]: EnvoyClusterLoadBalancer::get_healthy_host
  fn get_healthy_hosts(
    &self,
    priority: u32,
    hosts: &mut Vec<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>,
  ) -> bool;

  /// Get a host by index within all hosts at the given priority level, regardless of health status.
  ///
  /// Unlike [`EnvoyClusterLoadBalancer::get_healthy_host`] which only returns healthy hosts, this
  /// returns any host at the given index in the full host list.
  ///
  /// Returns the host pointer, or `None` if the index is out of bounds.
  fn get_host(
    &self,
    priority: u32,
    index: usize,
  ) -> Option<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>;

  /// Look up a host by its address string across all priorities in the cluster's priority set.
  ///
  /// This uses the cross-priority host map internally, so the lookup is O(1) with the default flat
  /// host map, or O(log N) if the cluster selected the persistent host map via
  /// [`EnvoyCluster::use_persistent_host_map`]. The address must match the format
  /// "ip:port" (e.g., "10.0.0.1:8080").
  ///
  /// Unlike [`EnvoyCluster::find_host_by_address`] which operates on the main thread, this is
  /// safe to call from worker threads during load balancing decisions.
  ///
  /// Returns the host pointer if found, or `None` if the address is not in the cluster.
  fn find_host_by_address(
    &self,
    address: &str,
  ) -> Option<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>;

  /// Returns the cluster name, or `None` if the name is empty.
  fn get_cluster_name<'a>(&'a self) -> Option<EnvoyBuffer<'a>>;

  /// Returns the number of all hosts at a given priority, regardless of health status.
  fn get_hosts_count(&self, priority: u32) -> usize;

  /// Returns the number of degraded hosts at a given priority.
  fn get_degraded_hosts_count(&self, priority: u32) -> usize;

  /// Returns the number of priority levels in the cluster.
  fn get_priority_set_size(&self) -> usize;

  /// Returns the address of a healthy host by index at a given priority.
  fn get_healthy_host_address<'a>(&'a self, priority: u32, index: usize)
    -> Option<EnvoyBuffer<'a>>;

  /// Returns the weight of a healthy host by index at a given priority.
  fn get_healthy_host_weight(&self, priority: u32, index: usize) -> u32;

  /// Returns the health status of a host by index within all hosts at a given priority.
  fn get_host_health(
    &self,
    priority: u32,
    index: usize,
  ) -> abi::envoy_dynamic_module_type_host_health;

  /// Looks up a host by its address string across all priorities and returns its health status.
  /// This uses the cross-priority host map internally, so the lookup is O(1) with the default flat
  /// host map, or O(log N) if the cluster selected the persistent host map via
  /// [`EnvoyCluster::use_persistent_host_map`].
  ///
  /// The address must match the format "ip:port" (e.g., "10.0.0.1:8080").
  fn get_host_health_by_address(
    &self,
    address: &str,
  ) -> Option<abi::envoy_dynamic_module_type_host_health>;

  /// Returns the address of a host by index within all hosts at a given priority.
  fn get_host_address<'a>(&'a self, priority: u32, index: usize) -> Option<EnvoyBuffer<'a>>;

  /// Returns the weight of a host by index within all hosts at a given priority.
  fn get_host_weight(&self, priority: u32, index: usize) -> u32;

  /// Returns the value of a per-host stat. This provides access to host-level counters and gauges
  /// such as total connections, request errors, active requests, and active connections.
  fn get_host_stat(
    &self,
    priority: u32,
    index: usize,
    stat: abi::envoy_dynamic_module_type_host_stat,
  ) -> u64;

  /// Returns the locality information (region, zone, sub_zone) for a host by index within all
  /// hosts at a given priority. This enables zone-aware and locality-aware load balancing.
  fn get_host_locality<'a>(
    &'a self,
    priority: u32,
    index: usize,
  ) -> Option<(EnvoyBuffer<'a>, EnvoyBuffer<'a>, EnvoyBuffer<'a>)>;

  /// Stores an opaque value on a host identified by priority and index. This data is stored per
  /// load balancer instance (per worker thread) and can be used for per-host state such as moving
  /// averages or request tracking. Use 0 to clear the data.
  ///
  /// The value follows its host when a membership update moves the host to another index, and a
  /// membership update that removes the host drops it without freeing what it points to.
  fn set_host_data(&self, priority: u32, index: usize, data: usize) -> bool;

  /// Retrieves a previously stored opaque value for a host. Returns `None` if the host was not
  /// found. Returns `Some(0)` if the host exists but no data was stored.
  fn get_host_data(&self, priority: u32, index: usize) -> Option<usize>;

  /// Returns the string metadata value for a host by looking up the given filter name and key in
  /// the host's endpoint metadata. Returns `None` if the key was not found or the value is not a
  /// string.
  fn get_host_metadata_string(
    &self,
    priority: u32,
    index: usize,
    filter_name: &str,
    key: &str,
  ) -> Option<String>;

  /// Returns the number metadata value for a host by looking up the given filter name and key in
  /// the host's endpoint metadata. Returns `None` if the key was not found or the value is not a
  /// number.
  fn get_host_metadata_number(
    &self,
    priority: u32,
    index: usize,
    filter_name: &str,
    key: &str,
  ) -> Option<f64>;

  /// Returns the bool metadata value for a host by looking up the given filter name and key in
  /// the host's endpoint metadata. Returns `None` if the key was not found or the value is not a
  /// bool.
  fn get_host_metadata_bool(
    &self,
    priority: u32,
    index: usize,
    filter_name: &str,
    key: &str,
  ) -> Option<bool>;

  /// Returns the number of locality buckets for the healthy hosts at a given priority.
  fn get_locality_count(&self, priority: u32) -> usize;

  /// Returns the number of healthy hosts in a specific locality bucket at a given priority.
  fn get_locality_host_count(&self, priority: u32, locality_index: usize) -> usize;

  /// Returns the address of a host within a specific locality bucket at a given priority.
  fn get_locality_host_address(
    &self,
    priority: u32,
    locality_index: usize,
    host_index: usize,
  ) -> Option<String>;

  /// Returns the weight of a locality bucket at a given priority.
  fn get_locality_weight(&self, priority: u32, locality_index: usize) -> u32;

  /// Returns the address of an added or removed host during the
  /// [`ClusterLb::on_host_membership_update`] callback.
  ///
  /// This is only valid during the `on_host_membership_update` callback.
  ///
  /// Set `is_added` to `true` to get an added host address, `false` for a removed host address.
  fn get_member_update_host_address(&self, index: usize, is_added: bool) -> Option<String>;

  /// Returns the host pointer of an added or removed host during the
  /// [`ClusterLb::on_host_membership_update`] callback.
  ///
  /// Unlike [`EnvoyClusterLoadBalancer::get_member_update_host_address`], this returns the host
  /// directly from the added or removed list without an address lookup. It is only valid during
  /// the `on_host_membership_update` callback.
  ///
  /// Set `is_added` to `true` to get an added host, `false` for a removed host. Returns `None`
  /// when the index is out of bounds or the callback is not active.
  fn get_member_update_host(
    &self,
    index: usize,
    is_added: bool,
  ) -> Option<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>;

  /// Returns the address of an added or removed host during the
  /// [`ClusterLb::on_host_membership_update`] callback as packed integers.
  ///
  /// Unlike [`EnvoyClusterLoadBalancer::get_member_update_host_address`], this reads the IP address
  /// and port directly from the host's sockaddr without formatting a string, so a module can key
  /// its own host map by an integer. It is only valid during the `on_host_membership_update`
  /// callback.
  ///
  /// Set `is_added` to `true` to get an added host address, `false` for a removed host address.
  /// Returns `None` when the index is out of bounds, the callback is not active, or the host has a
  /// non-IP (pipe) address.
  fn get_member_update_host_packed_address(
    &self,
    index: usize,
    is_added: bool,
  ) -> Option<PackedAddress>;

  /// Returns how many hosts changed health since the previous update this worker applied, so the
  /// module can patch its healthy set from the current [`ClusterLb::on_host_membership_update`]
  /// call instead of rereading every host. Envoy merges updates within the cluster's
  /// `update_merge_window`, so one call can carry several health changes. Each host is listed
  /// once, and hosts removed since the previous update are reported only by
  /// [`EnvoyClusterLoadBalancer::get_member_update_host`]. It is only valid during the
  /// `on_host_membership_update` callback.
  ///
  /// Returns `None` outside the callback, or when Envoy does not know which hosts changed health:
  /// the cluster does not keep persistent host partitions, or a health refresh happened since the
  /// previous update. A refresh covers every host, and with an active health checker it precedes a
  /// worker's first update. The module must then reread the hosts it tracks.
  fn get_member_update_health_changed_host_count(&self) -> Option<usize>;

  /// Returns a host whose health changed since the previous update this worker applied, with its
  /// priority and current health. The health is read when this is called, so it can be newer than
  /// the host lists of the same update. The host pointer stays valid while the host is in the
  /// cluster's host set. Valid indexes are below
  /// [`EnvoyClusterLoadBalancer::get_member_update_health_changed_host_count`]. It is only valid
  /// during the `on_host_membership_update` callback.
  ///
  /// Returns `None` when the index is out of bounds or the count is unknown.
  fn get_member_update_health_changed_host(
    &self,
    index: usize,
  ) -> Option<(
    abi::envoy_dynamic_module_type_cluster_host_envoy_ptr,
    u32,
    abi::envoy_dynamic_module_type_host_health,
  )>;
}

/// A per-worker timer handle, created via [`EnvoyClusterLoadBalancer::worker_timer_new`].
///
/// The timer runs on the worker thread that created it and fires by calling
/// [`ClusterLb::on_worker_timer_fired`]. All methods, including dropping the owning handle, must be
/// called on that worker thread, since the underlying Envoy timer is removed from the worker
/// dispatcher's timer list when destroyed.
///
/// The owning handle returned by `worker_timer_new` automatically destroys the underlying Envoy
/// timer when dropped. The non-owning reference passed to [`ClusterLb::on_worker_timer_fired`] does
/// not. Each timer has a unique [`id`](EnvoyClusterWorkerTimer::id) stable for its lifetime.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyClusterWorkerTimer: Send {
  /// Returns a unique opaque identifier for this timer, stable for its lifetime. Lets a module with
  /// multiple timers identify which one fired in [`ClusterLb::on_worker_timer_fired`].
  fn id(&self) -> usize;

  /// Enable the timer with the given delay. If already enabled, it is reset to the new delay.
  fn enable(&self, delay: std::time::Duration);

  /// Disable the timer without destroying it. It can be re-enabled later.
  fn disable(&self);

  /// Check whether the timer is currently armed.
  fn enabled(&self) -> bool;
}

/// Envoy-side scheduler that dispatches events to the main thread.
///
/// The scheduler can be used from any thread. When [`EnvoyClusterScheduler::commit`] is called,
/// the event is posted to the main thread dispatcher and [`Cluster::on_scheduled`] will be
/// invoked on the main thread with the corresponding `event_id`.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyClusterScheduler: Send + Sync {
  /// Commit the scheduled event to the main thread.
  fn commit(&self, event_id: u64);
}

/// A counter vec child already resolved for one label-value tuple.
///
/// Recording through this allocates nothing and builds no stat name, unlike the id-plus-labels
/// callbacks which resolve on every call. Obtained from
/// [`EnvoyClusterMetrics::resolve_counter_vec`] and valid until the cluster configuration is
/// destroyed.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct EnvoyResolvedCounter(abi::envoy_dynamic_module_type_cluster_metric_counter_envoy_ptr);

// SAFETY: the handle is a `Stats::Counter*` whose `add` is atomic and whose lifetime is the
// owning configuration's scope, so it is safe to send and share across the worker threads that
// record on it.
unsafe impl Send for EnvoyResolvedCounter {}
unsafe impl Sync for EnvoyResolvedCounter {}

impl EnvoyResolvedCounter {
  /// Add `value` to this counter. Safe from any thread.
  pub fn add(&self, value: u64) {
    unsafe { abi::envoy_dynamic_module_callback_cluster_metric_counter_add(self.0, value) }
  }
}

/// A gauge vec child already resolved for one label-value tuple. See [`EnvoyResolvedCounter`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct EnvoyResolvedGauge(abi::envoy_dynamic_module_type_cluster_metric_gauge_envoy_ptr);

// SAFETY: as for `EnvoyResolvedCounter`, the handle is a `Stats::Gauge*` with atomic mutators.
unsafe impl Send for EnvoyResolvedGauge {}
unsafe impl Sync for EnvoyResolvedGauge {}

impl EnvoyResolvedGauge {
  /// Set this gauge to `value`. Safe from any thread.
  pub fn set(&self, value: u64) {
    unsafe { abi::envoy_dynamic_module_callback_cluster_metric_gauge_set(self.0, value) }
  }

  /// Add `value` to this gauge. Safe from any thread.
  pub fn add(&self, value: u64) {
    unsafe { abi::envoy_dynamic_module_callback_cluster_metric_gauge_add(self.0, value) }
  }

  /// Subtract `value` from this gauge. Safe from any thread.
  pub fn sub(&self, value: u64) {
    unsafe { abi::envoy_dynamic_module_callback_cluster_metric_gauge_sub(self.0, value) }
  }
}

/// A histogram vec child already resolved for one label-value tuple. See [`EnvoyResolvedCounter`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct EnvoyResolvedHistogram(
  abi::envoy_dynamic_module_type_cluster_metric_histogram_envoy_ptr,
);

// SAFETY: the handle is a `Stats::Histogram*` whose lifetime is the owning configuration's scope.
// `recordValue` is safe to call from any Envoy worker or main thread, where each thread records
// into its own thread-local histogram.
unsafe impl Send for EnvoyResolvedHistogram {}
unsafe impl Sync for EnvoyResolvedHistogram {}

impl EnvoyResolvedHistogram {
  /// Record `value` on this histogram. Safe to call from any Envoy worker or main thread.
  pub fn record(&self, value: u64) {
    unsafe { abi::envoy_dynamic_module_callback_cluster_metric_histogram_record(self.0, value) }
  }
}

/// Envoy-side metrics interface for the cluster dynamic module.
///
/// This trait provides the ability to define and record custom metrics (counters, gauges,
/// histograms) scoped to the cluster configuration. Metrics should be defined during
/// config creation and can be recorded at any point during the cluster lifecycle.
///
/// Implementations must be `Send + Sync` since they may be accessed from multiple threads.
#[cfg_attr(any(test, feature = "mock"), automock)]
#[allow(clippy::needless_lifetimes)]
pub trait EnvoyClusterMetrics: Send + Sync {
  /// Make the cluster keep persistent host partitions, as if its `ClusterConfig` set
  /// `use_persistent_host_partitions`. The same costs apply, so pair it with
  /// [`EnvoyCluster::use_persistent_host_map`].
  ///
  /// This is optional and must be called during config creation, before the cluster and its host
  /// sets exist. Returns `false` if called later or if the cluster's `lb_policy` is not
  /// `CLUSTER_PROVIDED`.
  fn use_persistent_host_partitions(&self) -> bool;

  // -------------------------------------------------------------------------
  // Define metrics (call during config creation).
  // -------------------------------------------------------------------------

  /// Define a new counter with the given name and no labels.
  fn define_counter(
    &self,
    name: &str,
  ) -> Result<EnvoyCounterId, abi::envoy_dynamic_module_type_metrics_result>;

  /// Define a new counter vec with the given name and label names.
  fn define_counter_vec<'a>(
    &self,
    name: &str,
    label_names: &[&'a str],
  ) -> Result<EnvoyCounterVecId, abi::envoy_dynamic_module_type_metrics_result>;

  /// Define a new gauge with the given name and no labels.
  fn define_gauge(
    &self,
    name: &str,
  ) -> Result<EnvoyGaugeId, abi::envoy_dynamic_module_type_metrics_result>;

  /// Define a new gauge vec with the given name and label names.
  fn define_gauge_vec<'a>(
    &self,
    name: &str,
    label_names: &[&'a str],
  ) -> Result<EnvoyGaugeVecId, abi::envoy_dynamic_module_type_metrics_result>;

  /// Define a new histogram with the given name and no labels.
  fn define_histogram(
    &self,
    name: &str,
  ) -> Result<EnvoyHistogramId, abi::envoy_dynamic_module_type_metrics_result>;

  /// Define a new histogram vec with the given name and label names.
  fn define_histogram_vec<'a>(
    &self,
    name: &str,
    label_names: &[&'a str],
  ) -> Result<EnvoyHistogramVecId, abi::envoy_dynamic_module_type_metrics_result>;

  // -------------------------------------------------------------------------
  // Resolve a label-value tuple once, then record by handle.
  // -------------------------------------------------------------------------

  /// Resolve one label-value tuple of a counter vec to a handle.
  ///
  /// [`EnvoyClusterMetrics::increment_counter_vec`] resolves the tuple on every call, which
  /// allocates per label value and rebuilds the tagged stat name. Resolving once and recording
  /// through the returned handle allocates nothing per record, which is what matters for a metric
  /// written on a per-request path.
  ///
  /// The handle is valid until the cluster configuration is destroyed, so resolve it once per
  /// configuration and keep it.
  fn resolve_counter_vec<'a>(
    &self,
    id: EnvoyCounterVecId,
    label_values: &[&'a str],
  ) -> Result<EnvoyResolvedCounter, abi::envoy_dynamic_module_type_metrics_result>;

  /// Resolve one label-value tuple of a gauge vec to a handle. See [`resolve_counter_vec`].
  ///
  /// [`resolve_counter_vec`]: EnvoyClusterMetrics::resolve_counter_vec
  fn resolve_gauge_vec<'a>(
    &self,
    id: EnvoyGaugeVecId,
    label_values: &[&'a str],
  ) -> Result<EnvoyResolvedGauge, abi::envoy_dynamic_module_type_metrics_result>;

  /// Resolve one label-value tuple of a histogram vec to a handle. See [`resolve_counter_vec`].
  ///
  /// [`resolve_counter_vec`]: EnvoyClusterMetrics::resolve_counter_vec
  fn resolve_histogram_vec<'a>(
    &self,
    id: EnvoyHistogramVecId,
    label_values: &[&'a str],
  ) -> Result<EnvoyResolvedHistogram, abi::envoy_dynamic_module_type_metrics_result>;

  // -------------------------------------------------------------------------
  // Record metrics (call at runtime, e.g., during cluster lifecycle).
  // -------------------------------------------------------------------------

  /// Increment a previously defined counter by the given value.
  fn increment_counter(
    &self,
    id: EnvoyCounterId,
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result>;

  /// Increment a previously defined counter vec by the given value with label values.
  fn increment_counter_vec<'a>(
    &self,
    id: EnvoyCounterVecId,
    label_values: &[&'a str],
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result>;

  /// Set the value of a previously defined gauge.
  fn set_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result>;

  /// Set the value of a previously defined gauge vec with label values.
  fn set_gauge_vec<'a>(
    &self,
    id: EnvoyGaugeVecId,
    label_values: &[&'a str],
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result>;

  /// Increase a previously defined gauge by the given value.
  fn increase_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result>;

  /// Increase a previously defined gauge vec by the given value with label values.
  fn increase_gauge_vec<'a>(
    &self,
    id: EnvoyGaugeVecId,
    label_values: &[&'a str],
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result>;

  /// Decrease a previously defined gauge by the given value.
  fn decrease_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result>;

  /// Decrease a previously defined gauge vec by the given value with label values.
  fn decrease_gauge_vec<'a>(
    &self,
    id: EnvoyGaugeVecId,
    label_values: &[&'a str],
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result>;

  /// Record a value in a previously defined histogram.
  fn record_histogram_value(
    &self,
    id: EnvoyHistogramId,
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result>;

  /// Record a value in a previously defined histogram vec with label values.
  fn record_histogram_value_vec<'a>(
    &self,
    id: EnvoyHistogramVecId,
    label_values: &[&'a str],
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result>;
}

struct EnvoyClusterSchedulerImpl {
  raw_ptr: abi::envoy_dynamic_module_type_cluster_scheduler_module_ptr,
}

unsafe impl Send for EnvoyClusterSchedulerImpl {}
unsafe impl Sync for EnvoyClusterSchedulerImpl {}

impl Drop for EnvoyClusterSchedulerImpl {
  fn drop(&mut self) {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_scheduler_delete(self.raw_ptr);
    }
  }
}

impl EnvoyClusterScheduler for EnvoyClusterSchedulerImpl {
  fn commit(&self, event_id: u64) {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_scheduler_commit(self.raw_ptr, event_id);
    }
  }
}

impl EnvoyClusterScheduler for Box<dyn EnvoyClusterScheduler> {
  fn commit(&self, event_id: u64) {
    (**self).commit(event_id);
  }
}

// Implementations

struct EnvoyClusterImpl {
  raw: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
}

unsafe impl Send for EnvoyClusterImpl {}
unsafe impl Sync for EnvoyClusterImpl {}

impl EnvoyClusterImpl {
  fn new(raw: abi::envoy_dynamic_module_type_cluster_envoy_ptr) -> Self {
    Self { raw }
  }

  fn add_hosts_to_priority_impl(
    &self,
    priority: u32,
    addresses: &[String],
    hostnames: Option<&[String]>,
    weights: &[u32],
    localities: &[(String, String, String)],
    metadata: &[Vec<(String, String, String)>],
  ) -> Option<Vec<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>> {
    let count = addresses.len();
    // The host reads weights and localities up to count and expects a rectangular metadata block,
    // so reject any inconsistent length before crossing the ABI to avoid an out of bounds read.
    if hostnames.is_some_and(|hostnames| hostnames.len() != count) {
      return None;
    }
    if weights.len() != count || localities.len() != count {
      return None;
    }
    if !metadata.is_empty() {
      let pairs_per_host = metadata[0].len();
      if metadata.len() != count || metadata.iter().any(|host| host.len() != pairs_per_host) {
        return None;
      }
    }
    let address_buffers: Vec<abi::envoy_dynamic_module_type_module_buffer> =
      addresses.iter().map(|a| str_to_module_buffer(a)).collect();
    let hostname_buffers: Vec<abi::envoy_dynamic_module_type_module_buffer> = hostnames
      .unwrap_or_default()
      .iter()
      .map(|hostname| str_to_module_buffer(hostname))
      .collect();
    let region_buffers: Vec<abi::envoy_dynamic_module_type_module_buffer> = localities
      .iter()
      .map(|(r, ..)| str_to_module_buffer(r))
      .collect();
    let zone_buffers: Vec<abi::envoy_dynamic_module_type_module_buffer> = localities
      .iter()
      .map(|(_, z, _)| str_to_module_buffer(z))
      .collect();
    let sub_zone_buffers: Vec<abi::envoy_dynamic_module_type_module_buffer> = localities
      .iter()
      .map(|(_, _, s)| str_to_module_buffer(s))
      .collect();

    let metadata_pairs_per_host = if metadata.is_empty() {
      0
    } else {
      metadata[0].len()
    };
    let mut metadata_flat: Vec<abi::envoy_dynamic_module_type_module_buffer> = Vec::new();
    if !metadata.is_empty() {
      for host_meta in metadata {
        for (filter_name, key, value) in host_meta {
          metadata_flat.push(str_to_module_buffer(filter_name));
          metadata_flat.push(str_to_module_buffer(key));
          metadata_flat.push(str_to_module_buffer(value));
        }
      }
    }
    let metadata_ptr = if metadata_flat.is_empty() {
      std::ptr::null()
    } else {
      metadata_flat.as_ptr()
    };

    let mut result_ptrs: Vec<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr> =
      vec![std::ptr::null_mut(); count];
    let success = unsafe {
      match hostnames {
        Some(_) => abi::envoy_dynamic_module_callback_cluster_add_hosts_with_hostnames(
          self.raw,
          priority,
          address_buffers.as_ptr(),
          hostname_buffers.as_ptr(),
          weights.as_ptr(),
          region_buffers.as_ptr(),
          zone_buffers.as_ptr(),
          sub_zone_buffers.as_ptr(),
          metadata_ptr,
          metadata_pairs_per_host,
          count,
          result_ptrs.as_mut_ptr(),
        ),
        None => abi::envoy_dynamic_module_callback_cluster_add_hosts(
          self.raw,
          priority,
          address_buffers.as_ptr(),
          weights.as_ptr(),
          region_buffers.as_ptr(),
          zone_buffers.as_ptr(),
          sub_zone_buffers.as_ptr(),
          metadata_ptr,
          metadata_pairs_per_host,
          count,
          result_ptrs.as_mut_ptr(),
        ),
      }
    };
    if success {
      Some(result_ptrs)
    } else {
      None
    }
  }
}

impl EnvoyCluster for EnvoyClusterImpl {
  fn add_hosts(
    &self,
    addresses: &[String],
    weights: &[u32],
  ) -> Option<Vec<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>> {
    let empty_localities: Vec<(String, String, String)> = addresses
      .iter()
      .map(|_| (String::new(), String::new(), String::new()))
      .collect();
    self.add_hosts_with_locality_to_priority(0, addresses, weights, &empty_localities, &[])
  }

  fn add_hosts_with_hostnames(
    &self,
    addresses: &[String],
    hostnames: &[String],
    weights: &[u32],
  ) -> Option<Vec<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>> {
    let empty_localities: Vec<(String, String, String)> = addresses
      .iter()
      .map(|_| (String::new(), String::new(), String::new()))
      .collect();
    self.add_hosts_with_hostnames_and_locality_to_priority(
      0,
      addresses,
      hostnames,
      weights,
      &empty_localities,
      &[],
    )
  }

  fn add_hosts_with_locality(
    &self,
    addresses: &[String],
    weights: &[u32],
    localities: &[(String, String, String)],
    metadata: &[Vec<(String, String, String)>],
  ) -> Option<Vec<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>> {
    self.add_hosts_with_locality_to_priority(0, addresses, weights, localities, metadata)
  }

  fn add_hosts_to_priority(
    &self,
    priority: u32,
    addresses: &[String],
    weights: &[u32],
  ) -> Option<Vec<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>> {
    let empty_localities: Vec<(String, String, String)> = addresses
      .iter()
      .map(|_| (String::new(), String::new(), String::new()))
      .collect();
    self.add_hosts_with_locality_to_priority(priority, addresses, weights, &empty_localities, &[])
  }

  fn add_hosts_with_locality_to_priority(
    &self,
    priority: u32,
    addresses: &[String],
    weights: &[u32],
    localities: &[(String, String, String)],
    metadata: &[Vec<(String, String, String)>],
  ) -> Option<Vec<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>> {
    self.add_hosts_to_priority_impl(priority, addresses, None, weights, localities, metadata)
  }

  fn add_hosts_with_hostnames_and_locality_to_priority(
    &self,
    priority: u32,
    addresses: &[String],
    hostnames: &[String],
    weights: &[u32],
    localities: &[(String, String, String)],
    metadata: &[Vec<(String, String, String)>],
  ) -> Option<Vec<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>> {
    self.add_hosts_to_priority_impl(
      priority,
      addresses,
      Some(hostnames),
      weights,
      localities,
      metadata,
    )
  }

  fn update_host_health(
    &self,
    host: abi::envoy_dynamic_module_type_cluster_host_envoy_ptr,
    health_status: abi::envoy_dynamic_module_type_host_health,
  ) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_update_host_health(self.raw, host, health_status)
    }
  }

  fn find_host_by_address(
    &self,
    address: &str,
  ) -> Option<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr> {
    let address_buffer = str_to_module_buffer(address);
    let host = unsafe {
      abi::envoy_dynamic_module_callback_cluster_find_host_by_address(self.raw, address_buffer)
    };
    if host.is_null() {
      None
    } else {
      Some(host)
    }
  }

  fn remove_hosts(&self, hosts: &[abi::envoy_dynamic_module_type_cluster_host_envoy_ptr]) -> usize {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_remove_hosts(self.raw, hosts.as_ptr(), hosts.len())
    }
  }

  fn pre_init_complete(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_pre_init_complete(self.raw);
    }
  }

  fn use_persistent_host_map(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_use_persistent_host_map(self.raw);
    }
  }

  fn new_scheduler(&self) -> Box<dyn EnvoyClusterScheduler> {
    unsafe {
      let scheduler_ptr = abi::envoy_dynamic_module_callback_cluster_scheduler_new(self.raw);
      Box::new(EnvoyClusterSchedulerImpl {
        raw_ptr: scheduler_ptr,
      })
    }
  }

  fn run_on_all_workers(&self, event_id: u64) {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_run_on_all_workers(self.raw, event_id);
    }
  }

  fn worker_slot_set_raw(
    &self,
    data_ptr: abi::envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr,
  ) {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_worker_slot_set(self.raw, data_ptr);
    }
  }

  fn worker_slot_get_raw(
    &self,
  ) -> abi::envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr {
    unsafe { abi::envoy_dynamic_module_callback_cluster_worker_slot_get(self.raw) }
  }

  fn get_cluster_name(&self) -> EnvoyBuffer<'_> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_get_name(self.raw, &mut result);
    }
    unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const u8, result.length) }
  }

  fn send_http_callout<'a>(
    &self,
    cluster_name: &'a str,
    headers: &[(&'a str, &'a [u8])],
    body: Option<&'a [u8]>,
    timeout_milliseconds: u64,
  ) -> (abi::envoy_dynamic_module_type_http_callout_init_result, u64) {
    let body_ptr = body.map(|s| s.as_ptr()).unwrap_or(std::ptr::null());
    let body_length = body.map(|s| s.len()).unwrap_or(0);

    let module_headers: Vec<abi::envoy_dynamic_module_type_module_http_header> = headers
      .iter()
      .map(|(k, v)| abi::envoy_dynamic_module_type_module_http_header {
        key_ptr: k.as_ptr() as *const _,
        key_length: k.len(),
        value_ptr: v.as_ptr() as *const _,
        value_length: v.len(),
      })
      .collect();

    let mut callout_id: u64 = 0;

    let result = unsafe {
      abi::envoy_dynamic_module_callback_cluster_http_callout(
        self.raw,
        &mut callout_id as *mut _ as *mut _,
        str_to_module_buffer(cluster_name),
        module_headers.as_ptr() as *mut _,
        module_headers.len(),
        abi::envoy_dynamic_module_type_module_buffer {
          ptr: body_ptr as *mut _,
          length: body_length,
        },
        timeout_milliseconds,
      )
    };
    (result, callout_id)
  }
}

struct EnvoyClusterLoadBalancerImpl {
  raw: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
}

unsafe impl Send for EnvoyClusterLoadBalancerImpl {}

impl EnvoyClusterLoadBalancerImpl {
  fn new(raw: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr) -> Self {
    Self { raw }
  }
}

impl EnvoyClusterLoadBalancer for EnvoyClusterLoadBalancerImpl {
  fn get_healthy_host_count(&self, priority: u32) -> usize {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(self.raw, priority)
    }
  }

  fn get_healthy_host(
    &self,
    priority: u32,
    index: usize,
  ) -> Option<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr> {
    let host = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_healthy_host(self.raw, priority, index)
    };
    if host.is_null() {
      None
    } else {
      Some(host)
    }
  }

  fn get_healthy_hosts(
    &self,
    priority: u32,
    hosts: &mut Vec<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>,
  ) -> bool {
    hosts.clear();
    let mut size: usize = 0;
    // First call sizes the partition. An empty buffer is legal, so a priority with no healthy hosts
    // succeeds here and needs no second call.
    // SAFETY: `size` is a live local and the callback tolerates a null buffer when the capacity is
    // zero.
    let fitted = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_healthy_hosts(
        self.raw,
        priority,
        std::ptr::null_mut(),
        0,
        &mut size,
      )
    };
    if fitted {
      return true;
    }
    if size == 0 {
      // The priority level does not exist. `hosts` is already empty.
      return false;
    }
    hosts.reserve(size);
    // SAFETY: the spare capacity is at least `size` elements of the exact pointer type the callback
    // writes, and the length is only committed once the callback reports it filled them all.
    let filled = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_healthy_hosts(
        self.raw,
        priority,
        hosts.as_mut_ptr(),
        hosts.capacity(),
        &mut size,
      )
    };
    if !filled {
      // A membership change between the two calls grew the partition. Leave `hosts` empty and let
      // the caller decide, rather than reporting a partial healthy set.
      return false;
    }
    // SAFETY: the callback wrote exactly `size` initialized elements, and `size <= capacity`.
    unsafe { hosts.set_len(size) };
    true
  }

  fn get_host(
    &self,
    priority: u32,
    index: usize,
  ) -> Option<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr> {
    let host =
      unsafe { abi::envoy_dynamic_module_callback_cluster_lb_get_host(self.raw, priority, index) };
    if host.is_null() {
      None
    } else {
      Some(host)
    }
  }

  fn find_host_by_address(
    &self,
    address: &str,
  ) -> Option<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr> {
    let address_buffer = str_to_module_buffer(address);
    let host = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_find_host_by_address(self.raw, address_buffer)
    };
    if host.is_null() {
      None
    } else {
      Some(host)
    }
  }

  fn get_cluster_name(&self) -> Option<EnvoyBuffer<'_>> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_cluster_name(self.raw, &mut result);
    }
    if result.ptr.is_null() || result.length == 0 {
      None
    } else {
      Some(unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const u8, result.length) })
    }
  }

  fn get_hosts_count(&self, priority: u32) -> usize {
    unsafe { abi::envoy_dynamic_module_callback_cluster_lb_get_hosts_count(self.raw, priority) }
  }

  fn get_degraded_hosts_count(&self, priority: u32) -> usize {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_degraded_hosts_count(self.raw, priority)
    }
  }

  fn get_priority_set_size(&self) -> usize {
    unsafe { abi::envoy_dynamic_module_callback_cluster_lb_get_priority_set_size(self.raw) }
  }

  fn get_healthy_host_address(&self, priority: u32, index: usize) -> Option<EnvoyBuffer<'_>> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let found = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_healthy_host_address(
        self.raw,
        priority,
        index,
        &mut result,
      )
    };
    if found && !result.ptr.is_null() && result.length > 0 {
      Some(unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const u8, result.length) })
    } else {
      None
    }
  }

  fn get_healthy_host_weight(&self, priority: u32, index: usize) -> u32 {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_healthy_host_weight(
        self.raw, priority, index,
      )
    }
  }

  fn get_host_health(
    &self,
    priority: u32,
    index: usize,
  ) -> abi::envoy_dynamic_module_type_host_health {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_host_health(self.raw, priority, index)
    }
  }

  fn get_host_health_by_address(
    &self,
    address: &str,
  ) -> Option<abi::envoy_dynamic_module_type_host_health> {
    let address_buf = str_to_module_buffer(address);
    let mut result = abi::envoy_dynamic_module_type_host_health::Unhealthy;
    let found = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_host_health_by_address(
        self.raw,
        address_buf,
        &mut result,
      )
    };
    if found {
      Some(result)
    } else {
      None
    }
  }

  fn get_host_address(&self, priority: u32, index: usize) -> Option<EnvoyBuffer<'_>> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let found = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_host_address(
        self.raw,
        priority,
        index,
        &mut result,
      )
    };
    if found && !result.ptr.is_null() && result.length > 0 {
      Some(unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const u8, result.length) })
    } else {
      None
    }
  }

  fn get_host_weight(&self, priority: u32, index: usize) -> u32 {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_host_weight(self.raw, priority, index)
    }
  }

  fn get_host_stat(
    &self,
    priority: u32,
    index: usize,
    stat: abi::envoy_dynamic_module_type_host_stat,
  ) -> u64 {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_host_stat(self.raw, priority, index, stat)
    }
  }

  fn get_host_locality(
    &self,
    priority: u32,
    index: usize,
  ) -> Option<(EnvoyBuffer<'_>, EnvoyBuffer<'_>, EnvoyBuffer<'_>)> {
    let mut region = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let mut zone = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let mut sub_zone = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let found = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_host_locality(
        self.raw,
        priority,
        index,
        &mut region,
        &mut zone,
        &mut sub_zone,
      )
    };
    if found {
      Some(unsafe {
        (
          EnvoyBuffer::new_from_raw(region.ptr as *const u8, region.length),
          EnvoyBuffer::new_from_raw(zone.ptr as *const u8, zone.length),
          EnvoyBuffer::new_from_raw(sub_zone.ptr as *const u8, sub_zone.length),
        )
      })
    } else {
      None
    }
  }

  fn set_host_data(&self, priority: u32, index: usize, data: usize) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_set_host_data(self.raw, priority, index, data)
    }
  }

  fn get_host_data(&self, priority: u32, index: usize) -> Option<usize> {
    let mut data: usize = 0;
    let found = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_host_data(
        self.raw, priority, index, &mut data,
      )
    };
    if found {
      Some(data)
    } else {
      None
    }
  }

  fn get_host_metadata_string(
    &self,
    priority: u32,
    index: usize,
    filter_name: &str,
    key: &str,
  ) -> Option<String> {
    let filter_buf = str_to_module_buffer(filter_name);
    let key_buf = str_to_module_buffer(key);
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let found = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_host_metadata_string(
        self.raw,
        priority,
        index,
        filter_buf,
        key_buf,
        &mut result,
      )
    };
    if found && !result.ptr.is_null() && result.length > 0 {
      Some(unsafe {
        crate::ffi_helpers::str_lossy_from_raw(result.ptr as *const u8, result.length).into_owned()
      })
    } else {
      None
    }
  }

  fn get_host_metadata_number(
    &self,
    priority: u32,
    index: usize,
    filter_name: &str,
    key: &str,
  ) -> Option<f64> {
    let filter_buf = str_to_module_buffer(filter_name);
    let key_buf = str_to_module_buffer(key);
    let mut result: f64 = 0.0;
    let found = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_host_metadata_number(
        self.raw,
        priority,
        index,
        filter_buf,
        key_buf,
        &mut result,
      )
    };
    if found {
      Some(result)
    } else {
      None
    }
  }

  fn get_host_metadata_bool(
    &self,
    priority: u32,
    index: usize,
    filter_name: &str,
    key: &str,
  ) -> Option<bool> {
    let filter_buf = str_to_module_buffer(filter_name);
    let key_buf = str_to_module_buffer(key);
    let mut result: bool = false;
    let found = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_host_metadata_bool(
        self.raw,
        priority,
        index,
        filter_buf,
        key_buf,
        &mut result,
      )
    };
    if found {
      Some(result)
    } else {
      None
    }
  }

  fn get_locality_count(&self, priority: u32) -> usize {
    unsafe { abi::envoy_dynamic_module_callback_cluster_lb_get_locality_count(self.raw, priority) }
  }

  fn get_locality_host_count(&self, priority: u32, locality_index: usize) -> usize {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_locality_host_count(
        self.raw,
        priority,
        locality_index,
      )
    }
  }

  fn get_locality_host_address(
    &self,
    priority: u32,
    locality_index: usize,
    host_index: usize,
  ) -> Option<String> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let found = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_locality_host_address(
        self.raw,
        priority,
        locality_index,
        host_index,
        &mut result,
      )
    };
    if found && !result.ptr.is_null() && result.length > 0 {
      Some(unsafe {
        crate::ffi_helpers::str_lossy_from_raw(result.ptr as *const u8, result.length).into_owned()
      })
    } else {
      None
    }
  }

  fn get_locality_weight(&self, priority: u32, locality_index: usize) -> u32 {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_locality_weight(
        self.raw,
        priority,
        locality_index,
      )
    }
  }

  fn get_member_update_host_address(&self, index: usize, is_added: bool) -> Option<String> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let found = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_member_update_host_address(
        self.raw,
        index,
        is_added,
        &mut result,
      )
    };
    if found && !result.ptr.is_null() && result.length > 0 {
      Some(unsafe {
        crate::ffi_helpers::str_lossy_from_raw(result.ptr as *const u8, result.length).into_owned()
      })
    } else {
      None
    }
  }

  fn get_member_update_host(
    &self,
    index: usize,
    is_added: bool,
  ) -> Option<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr> {
    let host = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_member_update_host(
        self.raw, index, is_added,
      )
    };
    if host.is_null() {
      None
    } else {
      Some(host)
    }
  }

  fn get_member_update_host_packed_address(
    &self,
    index: usize,
    is_added: bool,
  ) -> Option<PackedAddress> {
    let mut result = abi::envoy_dynamic_module_type_packed_address {
      address_bytes: [0; 16],
      port: 0,
      family: 0,
    };
    let found = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_member_update_host_packed_address(
        self.raw,
        index,
        is_added,
        &mut result,
      )
    };
    if !found {
      return None;
    }
    match result.family {
      4 => {
        let mut v4 = [0u8; 4];
        v4.copy_from_slice(&result.address_bytes[.. 4]);
        Some(PackedAddress::V4(v4, result.port))
      },
      6 => Some(PackedAddress::V6(result.address_bytes, result.port)),
      _ => None,
    }
  }

  fn get_member_update_health_changed_host_count(&self) -> Option<usize> {
    let mut count = 0usize;
    let known = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host_count(
        self.raw, &mut count,
      )
    };
    known.then_some(count)
  }

  fn get_member_update_health_changed_host(
    &self,
    index: usize,
  ) -> Option<(
    abi::envoy_dynamic_module_type_cluster_host_envoy_ptr,
    u32,
    abi::envoy_dynamic_module_type_host_health,
  )> {
    let mut priority = 0u32;
    let mut health = abi::envoy_dynamic_module_type_host_health::Unhealthy;
    let host = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host(
        self.raw,
        index,
        &mut priority,
        &mut health,
      )
    };
    if host.is_null() {
      None
    } else {
      Some((host, priority, health))
    }
  }
}

/// Owning implementation of [`EnvoyClusterWorkerTimer`]. Calls `worker_timer_delete` on drop.
struct EnvoyClusterWorkerTimerImpl {
  raw_ptr: abi::envoy_dynamic_module_type_cluster_worker_timer_module_ptr,
}

// SAFETY: The raw pointer is only used on the worker thread that created the timer, matching
// Envoy's threading model for worker timers.
unsafe impl Send for EnvoyClusterWorkerTimerImpl {}

impl Drop for EnvoyClusterWorkerTimerImpl {
  fn drop(&mut self) {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_worker_timer_delete(self.raw_ptr);
    }
  }
}

impl EnvoyClusterWorkerTimer for EnvoyClusterWorkerTimerImpl {
  fn id(&self) -> usize {
    self.raw_ptr as usize
  }

  fn enable(&self, delay: std::time::Duration) {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_worker_timer_enable(
        self.raw_ptr,
        delay.as_millis() as u64,
      );
    }
  }

  fn disable(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_worker_timer_disable(self.raw_ptr);
    }
  }

  fn enabled(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_cluster_worker_timer_enabled(self.raw_ptr) }
  }
}

/// Non-owning reference to a worker timer, used in the [`ClusterLb::on_worker_timer_fired`]
/// callback. Does NOT call `worker_timer_delete` on drop.
struct EnvoyClusterWorkerTimerRef {
  raw_ptr: abi::envoy_dynamic_module_type_cluster_worker_timer_module_ptr,
}

// SAFETY: The raw pointer is only used on the worker thread that owns the timer.
unsafe impl Send for EnvoyClusterWorkerTimerRef {}

impl EnvoyClusterWorkerTimer for EnvoyClusterWorkerTimerRef {
  fn id(&self) -> usize {
    self.raw_ptr as usize
  }

  fn enable(&self, delay: std::time::Duration) {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_worker_timer_enable(
        self.raw_ptr,
        delay.as_millis() as u64,
      );
    }
  }

  fn disable(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_worker_timer_disable(self.raw_ptr);
    }
  }

  fn enabled(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_cluster_worker_timer_enabled(self.raw_ptr) }
  }
}

impl EnvoyClusterWorkerTimer for Box<dyn EnvoyClusterWorkerTimer> {
  fn id(&self) -> usize {
    (**self).id()
  }

  fn enable(&self, delay: std::time::Duration) {
    (**self).enable(delay);
  }

  fn disable(&self) {
    (**self).disable();
  }

  fn enabled(&self) -> bool {
    (**self).enabled()
  }
}

/// Implementation of [`EnvoyClusterMetrics`] that calls into the Envoy ABI.
pub struct EnvoyClusterMetricsImpl {
  raw: abi::envoy_dynamic_module_type_cluster_config_envoy_ptr,
}

// The raw pointer references C++ DynamicModuleClusterConfig which is safe for metric operations
// from any thread.
unsafe impl Send for EnvoyClusterMetricsImpl {}
unsafe impl Sync for EnvoyClusterMetricsImpl {}

fn cluster_metric_result_to_rust(
  res: abi::envoy_dynamic_module_type_metrics_result,
) -> Result<(), abi::envoy_dynamic_module_type_metrics_result> {
  if res == abi::envoy_dynamic_module_type_metrics_result::Success {
    Ok(())
  } else {
    Err(res)
  }
}

impl EnvoyClusterMetrics for EnvoyClusterMetricsImpl {
  fn use_persistent_host_partitions(&self) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_use_persistent_host_partitions(self.raw)
    }
  }

  fn define_counter(
    &self,
    name: &str,
  ) -> Result<EnvoyCounterId, abi::envoy_dynamic_module_type_metrics_result> {
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_define_counter(
        self.raw,
        str_to_module_buffer(name),
        std::ptr::null_mut(),
        0,
        &mut id,
      )
    })?;
    Ok(EnvoyCounterId(id))
  }

  fn define_counter_vec(
    &self,
    name: &str,
    label_names: &[&str],
  ) -> Result<EnvoyCounterVecId, abi::envoy_dynamic_module_type_metrics_result> {
    let mut label_names = strs_to_module_buffers(label_names);
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_define_counter(
        self.raw,
        str_to_module_buffer(name),
        label_names.as_mut_ptr(),
        label_names.len(),
        &mut id,
      )
    })?;
    Ok(EnvoyCounterVecId(id))
  }

  fn resolve_counter_vec(
    &self,
    id: EnvoyCounterVecId,
    label_values: &[&str],
  ) -> Result<EnvoyResolvedCounter, abi::envoy_dynamic_module_type_metrics_result> {
    let EnvoyCounterVecId(id) = id;
    let mut label_values = strs_to_module_buffers(label_values);
    let mut handle: abi::envoy_dynamic_module_type_cluster_metric_counter_envoy_ptr =
      std::ptr::null_mut();
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_resolve_counter_vec(
        self.raw,
        id,
        label_values.as_mut_ptr(),
        label_values.len(),
        &mut handle,
      )
    })?;
    Ok(EnvoyResolvedCounter(handle))
  }

  fn resolve_gauge_vec(
    &self,
    id: EnvoyGaugeVecId,
    label_values: &[&str],
  ) -> Result<EnvoyResolvedGauge, abi::envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeVecId(id) = id;
    let mut label_values = strs_to_module_buffers(label_values);
    let mut handle: abi::envoy_dynamic_module_type_cluster_metric_gauge_envoy_ptr =
      std::ptr::null_mut();
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_resolve_gauge_vec(
        self.raw,
        id,
        label_values.as_mut_ptr(),
        label_values.len(),
        &mut handle,
      )
    })?;
    Ok(EnvoyResolvedGauge(handle))
  }

  fn resolve_histogram_vec(
    &self,
    id: EnvoyHistogramVecId,
    label_values: &[&str],
  ) -> Result<EnvoyResolvedHistogram, abi::envoy_dynamic_module_type_metrics_result> {
    let EnvoyHistogramVecId(id) = id;
    let mut label_values = strs_to_module_buffers(label_values);
    let mut handle: abi::envoy_dynamic_module_type_cluster_metric_histogram_envoy_ptr =
      std::ptr::null_mut();
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_resolve_histogram_vec(
        self.raw,
        id,
        label_values.as_mut_ptr(),
        label_values.len(),
        &mut handle,
      )
    })?;
    Ok(EnvoyResolvedHistogram(handle))
  }

  fn define_gauge(
    &self,
    name: &str,
  ) -> Result<EnvoyGaugeId, abi::envoy_dynamic_module_type_metrics_result> {
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_define_gauge(
        self.raw,
        str_to_module_buffer(name),
        std::ptr::null_mut(),
        0,
        &mut id,
      )
    })?;
    Ok(EnvoyGaugeId(id))
  }

  fn define_gauge_vec(
    &self,
    name: &str,
    label_names: &[&str],
  ) -> Result<EnvoyGaugeVecId, abi::envoy_dynamic_module_type_metrics_result> {
    let mut label_names = strs_to_module_buffers(label_names);
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_define_gauge(
        self.raw,
        str_to_module_buffer(name),
        label_names.as_mut_ptr(),
        label_names.len(),
        &mut id,
      )
    })?;
    Ok(EnvoyGaugeVecId(id))
  }

  fn define_histogram(
    &self,
    name: &str,
  ) -> Result<EnvoyHistogramId, abi::envoy_dynamic_module_type_metrics_result> {
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_define_histogram(
        self.raw,
        str_to_module_buffer(name),
        std::ptr::null_mut(),
        0,
        &mut id,
      )
    })?;
    Ok(EnvoyHistogramId(id))
  }

  fn define_histogram_vec(
    &self,
    name: &str,
    label_names: &[&str],
  ) -> Result<EnvoyHistogramVecId, abi::envoy_dynamic_module_type_metrics_result> {
    let mut label_names = strs_to_module_buffers(label_names);
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_define_histogram(
        self.raw,
        str_to_module_buffer(name),
        label_names.as_mut_ptr(),
        label_names.len(),
        &mut id,
      )
    })?;
    Ok(EnvoyHistogramVecId(id))
  }

  fn increment_counter(
    &self,
    id: EnvoyCounterId,
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result> {
    let EnvoyCounterId(id) = id;
    cluster_metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_increment_counter(
        self.raw,
        id,
        std::ptr::null_mut(),
        0,
        value,
      )
    })
  }

  fn increment_counter_vec(
    &self,
    id: EnvoyCounterVecId,
    label_values: &[&str],
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result> {
    let EnvoyCounterVecId(id) = id;
    let mut label_values = strs_to_module_buffers(label_values);
    cluster_metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_increment_counter(
        self.raw,
        id,
        label_values.as_mut_ptr(),
        label_values.len(),
        value,
      )
    })
  }

  fn set_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeId(id) = id;
    cluster_metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_set_gauge(
        self.raw,
        id,
        std::ptr::null_mut(),
        0,
        value,
      )
    })
  }

  fn set_gauge_vec(
    &self,
    id: EnvoyGaugeVecId,
    label_values: &[&str],
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeVecId(id) = id;
    let mut label_values = strs_to_module_buffers(label_values);
    cluster_metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_set_gauge(
        self.raw,
        id,
        label_values.as_mut_ptr(),
        label_values.len(),
        value,
      )
    })
  }

  fn increase_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeId(id) = id;
    cluster_metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_increment_gauge(
        self.raw,
        id,
        std::ptr::null_mut(),
        0,
        value,
      )
    })
  }

  fn increase_gauge_vec(
    &self,
    id: EnvoyGaugeVecId,
    label_values: &[&str],
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeVecId(id) = id;
    let mut label_values = strs_to_module_buffers(label_values);
    cluster_metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_increment_gauge(
        self.raw,
        id,
        label_values.as_mut_ptr(),
        label_values.len(),
        value,
      )
    })
  }

  fn decrease_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeId(id) = id;
    cluster_metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_decrement_gauge(
        self.raw,
        id,
        std::ptr::null_mut(),
        0,
        value,
      )
    })
  }

  fn decrease_gauge_vec(
    &self,
    id: EnvoyGaugeVecId,
    label_values: &[&str],
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeVecId(id) = id;
    let mut label_values = strs_to_module_buffers(label_values);
    cluster_metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_decrement_gauge(
        self.raw,
        id,
        label_values.as_mut_ptr(),
        label_values.len(),
        value,
      )
    })
  }

  fn record_histogram_value(
    &self,
    id: EnvoyHistogramId,
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result> {
    let EnvoyHistogramId(id) = id;
    cluster_metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_record_histogram_value(
        self.raw,
        id,
        std::ptr::null_mut(),
        0,
        value,
      )
    })
  }

  fn record_histogram_value_vec(
    &self,
    id: EnvoyHistogramVecId,
    label_values: &[&str],
    value: u64,
  ) -> Result<(), abi::envoy_dynamic_module_type_metrics_result> {
    let EnvoyHistogramVecId(id) = id;
    let mut label_values = strs_to_module_buffers(label_values);
    cluster_metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_cluster_config_record_histogram_value(
        self.raw,
        id,
        label_values.as_mut_ptr(),
        label_values.len(),
        value,
      )
    })
  }
}

struct EnvoyAsyncHostSelectionCompleteImpl {
  raw_lb: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  raw_context: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
}

unsafe impl Send for EnvoyAsyncHostSelectionCompleteImpl {}

impl EnvoyAsyncHostSelectionComplete for EnvoyAsyncHostSelectionCompleteImpl {
  fn complete(
    self: Box<Self>,
    host: Option<abi::envoy_dynamic_module_type_cluster_host_envoy_ptr>,
    details: &str,
  ) {
    let host_ptr = host.unwrap_or(std::ptr::null_mut());
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
        self.raw_lb,
        self.raw_context,
        host_ptr,
        str_to_module_buffer(details),
      );
    }
  }

  fn resume(self: Box<Self>, token: u64) {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_async_host_selection_resume(
        self.raw_lb,
        self.raw_context,
        token,
      );
    }
  }
}

/// A view over a request's load-balancing context, valid only while the source it was obtained
/// from is alive. Owns its handles like [`crate::EnvoyBuffer`]; the lifetime ties validity to that
/// source rather than to any Rust-owned storage. It is neither `Clone` nor `Copy`, since a second
/// handle to the same context could free a filter state value that a view from the first still
/// reads.
pub struct ClusterLbContextRef<'a> {
  raw_context: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  raw_lb: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _marker: std::marker::PhantomData<&'a ()>,
}

impl ClusterLbContextRef<'_> {
  pub(crate) fn new(
    raw_context: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
    raw_lb: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  ) -> Self {
    Self {
      raw_context,
      raw_lb,
      _marker: std::marker::PhantomData,
    }
  }
}

impl ClusterLbContext for ClusterLbContextRef<'_> {
  fn compute_hash_key(&self) -> Option<u64> {
    let mut hash: u64 = 0;
    let ok = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_compute_hash_key(
        self.raw_context,
        &mut hash,
      )
    };
    if ok {
      Some(hash)
    } else {
      None
    }
  }

  fn get_downstream_headers_size(&self) -> usize {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers_size(
        self.raw_context,
      )
    }
  }

  fn get_downstream_headers(&self) -> Vec<(EnvoyBuffer<'_>, EnvoyBuffer<'_>)> {
    crate::utility::collect_headers(
      || self.get_downstream_headers_size(),
      |headers| unsafe {
        abi::envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers(
          self.raw_context,
          headers,
        )
      },
    )
  }

  fn get_downstream_header(&self, key: &str, index: usize) -> Option<(EnvoyBuffer<'_>, usize)> {
    let key_buf = str_to_module_buffer(key);
    let mut result_buffer = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null_mut(),
      length: 0,
    };
    let mut total_size: usize = 0;
    let ok = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_get_downstream_header(
        self.raw_context,
        key_buf,
        &mut result_buffer,
        index,
        &mut total_size,
      )
    };
    if !ok {
      return None;
    }
    Some((
      unsafe { EnvoyBuffer::new_from_raw(result_buffer.ptr as *const u8, result_buffer.length) },
      total_size,
    ))
  }

  fn get_host_selection_retry_count(&self) -> u32 {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_get_host_selection_retry_count(
        self.raw_context,
      )
    }
  }

  fn should_select_another_host(&self, priority: u32, index: usize) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_should_select_another_host(
        self.raw_lb,
        self.raw_context,
        priority,
        index,
      )
    }
  }

  fn get_override_host(&self) -> Option<(EnvoyBuffer<'_>, bool)> {
    let mut address = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null_mut(),
      length: 0,
    };
    let mut strict = false;
    let ok = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_get_override_host(
        self.raw_context,
        &mut address,
        &mut strict,
      )
    };
    if !ok {
      return None;
    }
    Some((
      unsafe { EnvoyBuffer::new_from_raw(address.ptr as *const u8, address.length) },
      strict,
    ))
  }

  fn get_downstream_connection_sni(&self) -> Option<EnvoyBuffer<'_>> {
    let mut result_buffer = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null_mut(),
      length: 0,
    };
    let ok = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_get_downstream_connection_sni(
        self.raw_context,
        &mut result_buffer,
      )
    };
    if !ok {
      return None;
    }
    Some(unsafe { EnvoyBuffer::new_from_raw(result_buffer.ptr as *const u8, result_buffer.length) })
  }

  fn get_filter_state_bytes(&self, key: &[u8]) -> Option<EnvoyBuffer<'_>> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null_mut(),
      length: 0,
    };
    let success = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_bytes(
        self.raw_context,
        bytes_to_module_buffer(key),
        &mut result,
      )
    };
    if success {
      Some(unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const _, result.length) })
    } else {
      None
    }
  }

  fn get_filter_state_typed(&self, key: &[u8]) -> Option<EnvoyBuffer<'_>> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null_mut(),
      length: 0,
    };
    let success = unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_typed(
        self.raw_context,
        bytes_to_module_buffer(key),
        &mut result,
      )
    };
    if success {
      Some(unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const _, result.length) })
    } else {
      None
    }
  }

  fn set_filter_state_bytes(&mut self, key: &[u8], value: &[u8]) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_bytes(
        self.raw_context,
        bytes_to_module_buffer(key),
        bytes_to_module_buffer(value),
      )
    }
  }

  fn set_filter_state_typed(&mut self, key: &[u8], value: &[u8]) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_typed(
        self.raw_context,
        bytes_to_module_buffer(key),
        bytes_to_module_buffer(value),
      )
    }
  }

  // `host` is an opaque Envoy handle passed back to Envoy, never dereferenced in Rust.
  #[allow(clippy::not_unsafe_ptr_arg_deref)]
  fn get_host_stat(
    &self,
    host: abi::envoy_dynamic_module_type_cluster_host_envoy_ptr,
    stat: abi::envoy_dynamic_module_type_host_stat,
  ) -> u64 {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_get_host_stat(
        self.raw_context,
        host,
        stat,
      )
    }
  }

  fn set_dynamic_metadata_number(&self, namespace: &str, key: &str, value: f64) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_number(
        self.raw_context,
        str_to_module_buffer(namespace),
        str_to_module_buffer(key),
        value,
      )
    }
  }

  fn set_dynamic_metadata_string(&self, namespace: &str, key: &str, value: &str) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_string(
        self.raw_context,
        str_to_module_buffer(namespace),
        str_to_module_buffer(key),
        str_to_module_buffer(value),
      )
    }
  }

  fn set_dynamic_metadata_string_batch(&self, namespace: &str, entries: &[(&str, &str)]) -> bool {
    type KvPair<'a> = (&'a str, &'a str);

    debug_assert!({
      let pair: KvPair<'_> = ("test", "value");
      let constructed = abi::envoy_dynamic_module_type_module_key_value_pair {
        key_ptr: pair.0.as_ptr() as *const _,
        key_length: pair.0.len(),
        value_ptr: pair.1.as_ptr() as *const _,
        value_length: pair.1.len(),
      };
      let punned = unsafe {
        std::mem::transmute::<KvPair, abi::envoy_dynamic_module_type_module_key_value_pair>(pair)
      };
      constructed == punned
    });

    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_string_batch(
        self.raw_context,
        str_to_module_buffer(namespace),
        entries.as_ptr() as *const abi::envoy_dynamic_module_type_module_key_value_pair,
        entries.len(),
      )
    }
  }

  fn set_dynamic_metadata_struct(&self, namespace: &str, serialized_struct: &[u8]) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_struct(
        self.raw_context,
        str_to_module_buffer(namespace),
        bytes_to_module_buffer(serialized_struct),
      )
    }
  }

  fn set_dynamic_typed_metadata(&self, namespace: &str, serialized_any: &[u8]) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_typed_metadata(
        self.raw_context,
        str_to_module_buffer(namespace),
        bytes_to_module_buffer(serialized_any),
      )
    }
  }

  fn worker_timer_new(&self) -> Option<Box<dyn EnvoyClusterWorkerTimer>> {
    let raw_ptr =
      unsafe { abi::envoy_dynamic_module_callback_cluster_worker_timer_new(self.raw_lb) };
    if raw_ptr.is_null() {
      return None;
    }
    Some(Box::new(EnvoyClusterWorkerTimerImpl { raw_ptr }))
  }
}

// Cluster Event Hook Implementations

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_config_new(
    config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_config_envoy_ptr,
    name: abi::envoy_dynamic_module_type_envoy_buffer,
    config: abi::envoy_dynamic_module_type_envoy_buffer,
  ) -> abi::envoy_dynamic_module_type_cluster_config_module_ptr {
    // SAFETY: `name` is a protobuf string (UTF-8 by contract) and `config` is opaque bytes.
    // The helpers additionally tolerate `(nullptr, 0)` empty inputs, and `str_lossy_from_raw`
    // substitutes `U+FFFD` for any malformed UTF-8 rather than triggering UB.
    let name_str =
      unsafe { crate::ffi_helpers::str_lossy_from_raw(name.ptr as *const u8, name.length) };
    let config_slice = unsafe {
      crate::ffi_helpers::slice_from_raw_or_empty(config.ptr as *const u8, config.length)
    };
    let new_config_fn = NEW_CLUSTER_CONFIG_FUNCTION
      .get()
      .expect("NEW_CLUSTER_CONFIG_FUNCTION must be set");
    let envoy_cluster_metrics: Arc<dyn EnvoyClusterMetrics> = Arc::new(EnvoyClusterMetricsImpl {
      raw: config_envoy_ptr,
    });
    match new_config_fn(name_str.as_ref(), config_slice, envoy_cluster_metrics) {
      Some(config) => wrap_into_c_void_ptr!(config),
      None => std::ptr::null(),
    }
  }
  on_panic = std::ptr::null()
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_config_destroy(
    config_module_ptr: abi::envoy_dynamic_module_type_cluster_config_module_ptr,
  ) {
    drop_wrapped_c_void_ptr!(config_module_ptr, ClusterConfig);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_new(
    config_module_ptr: abi::envoy_dynamic_module_type_cluster_config_module_ptr,
    cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
  ) -> abi::envoy_dynamic_module_type_cluster_module_ptr {
    let config = config_module_ptr as *const *const dyn ClusterConfig;
    let config = &**config;
    let envoy_cluster = EnvoyClusterImpl::new(cluster_envoy_ptr);
    let cluster = config.new_cluster(&envoy_cluster);
    wrap_into_c_void_ptr!(cluster)
  }
  on_panic = std::ptr::null()
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_init(
    cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
    cluster_module_ptr: abi::envoy_dynamic_module_type_cluster_module_ptr,
  ) {
    let cluster = cluster_module_ptr as *const *const dyn Cluster;
    let cluster = &**cluster;
    let envoy_cluster = EnvoyClusterImpl::new(cluster_envoy_ptr);
    cluster.on_init(&envoy_cluster);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_destroy(
    cluster_module_ptr: abi::envoy_dynamic_module_type_cluster_module_ptr,
  ) {
    drop_wrapped_c_void_ptr!(cluster_module_ptr, Cluster);
  }
}

/// Wrapper that pairs a module-side load balancer with the Envoy-side LB pointer.
/// The `lb_envoy_ptr` is needed by [`ClusterLbContextRef::should_select_another_host`] to
/// resolve host pointers from the priority set.
///
/// If the module returns None from `new_load_balancer()`, this wrapper is not created and
/// a null pointer is returned, signaling to Envoy to use the native factory load balancer.
pub(crate) struct ClusterLbWrapper {
  pub(crate) lb: Box<dyn ClusterLb>,
  pub(crate) lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_lb_new(
    cluster_module_ptr: abi::envoy_dynamic_module_type_cluster_module_ptr,
    lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  ) -> abi::envoy_dynamic_module_type_cluster_lb_module_ptr {
    let cluster = cluster_module_ptr as *const *const dyn Cluster;
    let cluster = &**cluster;
    let envoy_lb = EnvoyClusterLoadBalancerImpl::new(lb_envoy_ptr);
    match cluster.new_load_balancer(&envoy_lb) {
      Some(lb) => {
        let wrapper = Box::new(ClusterLbWrapper { lb, lb_envoy_ptr });
        Box::into_raw(wrapper) as abi::envoy_dynamic_module_type_cluster_lb_module_ptr
      },
      None => {
        // Module does not provide a load balancer; return null so Envoy uses native LB.
        std::ptr::null()
      },
    }
  }
  on_panic = std::ptr::null()
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_lb_destroy(
    lb_module_ptr: abi::envoy_dynamic_module_type_cluster_lb_module_ptr,
  ) {
    let wrapper = lb_module_ptr as *mut ClusterLbWrapper;
    let _ = Box::from_raw(wrapper);
  }
}

/// # Safety
///
/// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
/// by the Envoy dynamic module ABI.
#[export_name = crate::__export_name!("envoy_dynamic_module_on_cluster_lb_choose_host")]
pub unsafe extern "C" fn envoy_dynamic_module_on_cluster_lb_choose_host(
  lb_module_ptr: abi::envoy_dynamic_module_type_cluster_lb_module_ptr,
  context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  host_out: *mut abi::envoy_dynamic_module_type_cluster_host_envoy_ptr,
  async_handle_out: *mut abi::envoy_dynamic_module_type_cluster_lb_async_handle_module_ptr,
) {
  let _ = catch_unwind(AssertUnwindSafe(|| {
    let wrapper = &mut *(lb_module_ptr as *mut ClusterLbWrapper);
    let mut context = if context_envoy_ptr.is_null() {
      None
    } else {
      Some(ClusterLbContextRef::new(
        context_envoy_ptr,
        wrapper.lb_envoy_ptr,
      ))
    };

    let async_completion = Box::new(EnvoyAsyncHostSelectionCompleteImpl {
      raw_lb: wrapper.lb_envoy_ptr,
      raw_context: context_envoy_ptr,
    });

    let result = wrapper.lb.choose_host(
      context.as_mut().map(|c| c as &mut dyn ClusterLbContext),
      async_completion,
    );

    match result {
      HostSelectionResult::Selected(host) => {
        *host_out = host;
        *async_handle_out = std::ptr::null_mut();
      },
      HostSelectionResult::NoHost => {
        *host_out = std::ptr::null_mut();
        *async_handle_out = std::ptr::null_mut();
      },
      HostSelectionResult::AsyncPending(handle) => {
        *host_out = std::ptr::null_mut();
        *async_handle_out = Box::into_raw(Box::new(handle))
          as abi::envoy_dynamic_module_type_cluster_lb_async_handle_module_ptr;
      },
    }
  }))
  .map_err(|panic| {
    crate::log_ffi_panic("envoy_dynamic_module_on_cluster_lb_choose_host", panic);
    // Fail-closed: signal NoHost so Envoy returns 503 rather than dispatching to
    // a stale or uninitialised pointer.
    if !host_out.is_null() {
      *host_out = std::ptr::null_mut();
    }
    if !async_handle_out.is_null() {
      *async_handle_out = std::ptr::null_mut();
    }
  });
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_lb_cancel_host_selection(
    _lb_module_ptr: abi::envoy_dynamic_module_type_cluster_lb_module_ptr,
    async_handle_module_ptr: abi::envoy_dynamic_module_type_cluster_lb_async_handle_module_ptr,
  ) {
    let handle = async_handle_module_ptr as *mut Box<dyn AsyncHostSelectionHandle>;
    let mut handle = Box::from_raw(handle);
    handle.cancel();
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_lb_on_host_membership_update(
    lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
    lb_module_ptr: abi::envoy_dynamic_module_type_cluster_lb_module_ptr,
    num_hosts_added: usize,
    num_hosts_removed: usize,
  ) {
    let wrapper = &mut *(lb_module_ptr as *mut ClusterLbWrapper);
    let envoy_lb = EnvoyClusterLoadBalancerImpl::new(lb_envoy_ptr);
    wrapper
      .lb
      .on_host_membership_update(&envoy_lb, num_hosts_added, num_hosts_removed);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_worker_timer_fired(
    lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
    lb_module_ptr: abi::envoy_dynamic_module_type_cluster_lb_module_ptr,
    timer_ptr: abi::envoy_dynamic_module_type_cluster_worker_timer_module_ptr,
  ) {
    let wrapper = &mut *(lb_module_ptr as *mut ClusterLbWrapper);
    let envoy_lb = EnvoyClusterLoadBalancerImpl::new(lb_envoy_ptr);
    // Non-owning reference so the module can re-arm the timer it already owns.
    let timer_ref = EnvoyClusterWorkerTimerRef { raw_ptr: timer_ptr };
    wrapper.lb.on_worker_timer_fired(&envoy_lb, &timer_ref);
  }
}

/// # Safety
///
/// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
/// by the Envoy dynamic module ABI, which keeps `context_envoy_ptr` valid during this call.
#[export_name = crate::__export_name!("envoy_dynamic_module_on_cluster_lb_resume_host_selection")]
pub unsafe extern "C" fn envoy_dynamic_module_on_cluster_lb_resume_host_selection(
  lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  lb_module_ptr: abi::envoy_dynamic_module_type_cluster_lb_module_ptr,
  context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  token: u64,
) {
  let _ = catch_unwind(AssertUnwindSafe(|| {
    let wrapper = &mut *(lb_module_ptr as *mut ClusterLbWrapper);
    let envoy_lb = EnvoyClusterLoadBalancerImpl::new(lb_envoy_ptr);
    let mut context = ClusterLbContextRef::new(context_envoy_ptr, lb_envoy_ptr);
    let completion = Box::new(EnvoyAsyncHostSelectionCompleteImpl {
      raw_lb: lb_envoy_ptr,
      raw_context: context_envoy_ptr,
    });
    wrapper
      .lb
      .on_resume_host_selection(&envoy_lb, &mut context, token, completion);
  }))
  .map_err(|panic| {
    crate::log_ffi_panic(
      "envoy_dynamic_module_on_cluster_lb_resume_host_selection",
      panic,
    );
    // Fail closed. The hook owned the selection's only completion, so fail the selection here
    // rather than leave the stream to its timeout. Envoy drops this when the module completed
    // before it panicked.
    abi::envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
      lb_envoy_ptr,
      context_envoy_ptr,
      std::ptr::null_mut(),
      str_to_module_buffer("async_host_selection_resume_panicked"),
    );
  });
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_scheduled(
    cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
    cluster_module_ptr: abi::envoy_dynamic_module_type_cluster_module_ptr,
    event_id: u64,
  ) {
    let cluster = cluster_module_ptr as *const *const dyn Cluster;
    let cluster = &**cluster;
    cluster.on_scheduled(&EnvoyClusterImpl::new(cluster_envoy_ptr), event_id);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_worker_event(
    cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
    cluster_module_ptr: abi::envoy_dynamic_module_type_cluster_module_ptr,
    event_id: u64,
  ) {
    let cluster = cluster_module_ptr as *const *const dyn Cluster;
    let cluster = &**cluster;
    cluster.on_worker_event(&EnvoyClusterImpl::new(cluster_envoy_ptr), event_id);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_worker_slot_data_destroy(
    data_module_ptr: abi::envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr,
  ) {
    if data_module_ptr.is_null() {
      return;
    }
    // Reclaim the outer Box; dropping it drops the inner Arc<T> via vtable dispatch.
    let _: Box<WorkerSlotPayload> = Box::from_raw(data_module_ptr as *mut WorkerSlotPayload);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_server_initialized(
    cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
    cluster_module_ptr: abi::envoy_dynamic_module_type_cluster_module_ptr,
  ) {
    let cluster = cluster_module_ptr as *const *const dyn Cluster;
    let cluster = &**cluster;
    cluster.on_server_initialized(&EnvoyClusterImpl::new(cluster_envoy_ptr));
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_drain_started(
    cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
    cluster_module_ptr: abi::envoy_dynamic_module_type_cluster_module_ptr,
  ) {
    let cluster = cluster_module_ptr as *const *const dyn Cluster;
    let cluster = &**cluster;
    cluster.on_drain_started(&EnvoyClusterImpl::new(cluster_envoy_ptr));
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_shutdown(
    cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
    cluster_module_ptr: abi::envoy_dynamic_module_type_cluster_module_ptr,
    completion_callback: abi::envoy_dynamic_module_type_event_cb,
    completion_context: *mut std::os::raw::c_void,
  ) {
    let cluster = cluster_module_ptr as *const *const dyn Cluster;
    let cluster = &**cluster;
    let completion = CompletionCallback::new(completion_callback, completion_context);
    cluster.on_shutdown(&EnvoyClusterImpl::new(cluster_envoy_ptr), completion);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_cluster_http_callout_done(
    cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
    cluster_module_ptr: abi::envoy_dynamic_module_type_cluster_module_ptr,
    callout_id: u64,
    result: abi::envoy_dynamic_module_type_http_callout_result,
    headers: *const abi::envoy_dynamic_module_type_envoy_http_header,
    headers_size: usize,
    body_chunks: *const abi::envoy_dynamic_module_type_envoy_buffer,
    body_chunks_size: usize,
  ) {
    let cluster = cluster_module_ptr as *const *const dyn Cluster;
    let cluster = &**cluster;

    let headers = if headers_size > 0 {
      Some(crate::ffi_helpers::slice_from_raw_or_empty(
        headers as *const (EnvoyBuffer, EnvoyBuffer),
        headers_size,
      ))
    } else {
      None
    };
    let body = if body_chunks_size > 0 {
      Some(crate::ffi_helpers::slice_from_raw_or_empty(
        body_chunks as *const EnvoyBuffer,
        body_chunks_size,
      ))
    } else {
      None
    };

    cluster.on_http_callout_done(
      &EnvoyClusterImpl::new(cluster_envoy_ptr),
      callout_id,
      result,
      headers,
      body,
    );
  }
}

#[cfg(test)]
mod tests {
  use super::*;

  // Drives the real wrappers against the stubs in `lib_test.rs`, so the resolve handshake and the
  // record-by-handle path are both checked rather than mocked away.
  #[test]
  fn resolved_metric_handles_record_by_handle() {
    crate::mod_test::MOCK_CLUSTER_METRIC_OPS
      .lock()
      .unwrap()
      .clear();
    let metrics = EnvoyClusterMetricsImpl { raw: 0x1 as _ };

    let counter = metrics
      .resolve_counter_vec(EnvoyCounterVecId(1), &["success", "dicer"])
      .expect("a defined counter vec resolves");
    let gauge = metrics
      .resolve_gauge_vec(EnvoyGaugeVecId(2), &["warming"])
      .expect("a defined gauge vec resolves");
    let histogram = metrics
      .resolve_histogram_vec(EnvoyHistogramVecId(3), &["l1"])
      .expect("a defined histogram vec resolves");

    counter.add(7);
    gauge.set(1);
    gauge.add(2);
    gauge.sub(3);
    histogram.record(42);

    assert_eq!(
      *crate::mod_test::MOCK_CLUSTER_METRIC_OPS.lock().unwrap(),
      vec![
        ("counter_add".to_owned(), 0x1001, 7),
        ("gauge_set".to_owned(), 0x2002, 1),
        ("gauge_add".to_owned(), 0x2002, 2),
        ("gauge_sub".to_owned(), 0x2002, 3),
        ("histogram_record".to_owned(), 0x3003, 42),
      ]
    );

    // An undefined metric reports the ABI failure instead of handing back a null handle.
    assert_eq!(
      metrics
        .resolve_counter_vec(EnvoyCounterVecId(0), &[])
        .unwrap_err(),
      abi::envoy_dynamic_module_type_metrics_result::MetricNotFound
    );
    assert_eq!(
      metrics
        .resolve_gauge_vec(EnvoyGaugeVecId(0), &[])
        .unwrap_err(),
      abi::envoy_dynamic_module_type_metrics_result::MetricNotFound
    );
    assert_eq!(
      metrics
        .resolve_histogram_vec(EnvoyHistogramVecId(0), &[])
        .unwrap_err(),
      abi::envoy_dynamic_module_type_metrics_result::MetricNotFound
    );
  }

  // Checks the wrapper flattens the `(&str, &str)` slice into the ABI pair array in order.
  #[test]
  fn set_dynamic_metadata_string_batch_flattens_entries_in_order() {
    let context = ClusterLbContextRef::new(0x1 as _, std::ptr::null_mut());

    assert!(context.set_dynamic_metadata_string_batch(
      "dec",
      &[("l1_decision", "resolved"), ("l2_selector", "dicer")],
    ));
    assert_eq!(
      *crate::mod_test::MOCK_CLUSTER_LB_CONTEXT_METADATA_BATCH
        .lock()
        .unwrap(),
      vec![
        ("l1_decision".to_owned(), "resolved".to_owned()),
        ("l2_selector".to_owned(), "dicer".to_owned()),
      ]
    );

    // An empty slice records nothing.
    assert!(context.set_dynamic_metadata_string_batch("dec", &[]));
    assert!(crate::mod_test::MOCK_CLUSTER_LB_CONTEXT_METADATA_BATCH
      .lock()
      .unwrap()
      .is_empty());
  }

  // Checks the struct and typed wrappers forward the context, namespace and buffer unchanged.
  #[test]
  fn set_dynamic_metadata_struct_and_typed_forward_their_buffers() {
    let context = ClusterLbContextRef::new(0x1 as _, std::ptr::null_mut());

    assert!(context.set_dynamic_metadata_struct("dec", b"struct-bytes"));
    assert!(context.set_dynamic_typed_metadata("dec", b"any-bytes"));
    assert_eq!(
      *crate::mod_test::MOCK_CLUSTER_LB_CONTEXT_SERIALIZED_METADATA
        .lock()
        .unwrap(),
      vec![
        ("struct", 0x1, "dec".to_owned(), b"struct-bytes".to_vec()),
        ("typed", 0x1, "dec".to_owned(), b"any-bytes".to_vec()),
      ]
    );
  }

  // The stub in `lib_test.rs` maps each priority to a scenario, so this drives the real wrapper's
  // size-then-fill handshake rather than a mock.
  #[test]
  fn get_healthy_hosts_fills_the_whole_partition_in_one_pass() {
    let lb = EnvoyClusterLoadBalancerImpl::new(std::ptr::null_mut());
    let mut hosts = Vec::new();

    // Priority 0 has two healthy hosts, filled in order through the size-then-fill handshake.
    assert!(lb.get_healthy_hosts(0, &mut hosts));
    assert_eq!(hosts.len(), 2);
    assert_eq!(hosts[0] as usize, 0xAB);
    assert_eq!(hosts[1] as usize, 0xCD);

    // Priority 1 exists but is empty, so a single sizing pass succeeds and leaves the buffer empty.
    hosts.push(std::ptr::null_mut());
    assert!(lb.get_healthy_hosts(1, &mut hosts));
    assert!(hosts.is_empty());

    // Priority 2 never fits, modeling a partition that grows between the two calls, so the wrapper
    // fails and leaves the buffer empty rather than reporting a partial set.
    hosts.push(std::ptr::null_mut());
    assert!(!lb.get_healthy_hosts(2, &mut hosts));
    assert!(hosts.is_empty());

    // A missing priority level reports failure and leaves the buffer empty, so a caller cannot
    // mistake it for an empty healthy set.
    assert!(!lb.get_healthy_hosts(7, &mut hosts));
    assert!(hosts.is_empty());

    // A reused buffer is cleared first, so a second call cannot append to a stale partition.
    hosts.push(std::ptr::null_mut());
    assert!(lb.get_healthy_hosts(0, &mut hosts));
    assert_eq!(hosts.len(), 2);
    assert!(hosts.iter().all(|host| !host.is_null()));
  }

  #[test]
  fn add_hosts_dispatches_and_validates_slice_lengths() {
    use std::sync::atomic::Ordering;

    crate::mod_test::MOCK_CLUSTER_ADD_HOSTS_CALLS.store(0, Ordering::SeqCst);
    crate::mod_test::MOCK_CLUSTER_ADD_HOSTS_WITH_HOSTNAMES_CALLS
      .lock()
      .unwrap()
      .clear();

    let cluster = EnvoyClusterImpl::new(std::ptr::null_mut());
    let addresses = vec!["192.0.2.10:443".to_owned(), "192.0.2.11:443".to_owned()];
    let hostnames = vec!["service-a.test".to_owned(), "service-b.test".to_owned()];
    let weights = vec![1, 2];

    assert!(cluster
      .add_hosts_with_hostnames(&addresses, &hostnames[.. 1], &weights)
      .is_none());
    assert!(crate::mod_test::MOCK_CLUSTER_ADD_HOSTS_WITH_HOSTNAMES_CALLS
      .lock()
      .unwrap()
      .is_empty());

    let hosts = cluster
      .add_hosts_with_hostnames(&addresses, &hostnames, &weights)
      .expect("matching slices must call the hostname-aware ABI");
    assert_eq!(hosts.len(), 2);
    assert!(hosts.iter().all(|host| !host.is_null()));

    let locality = vec![(
      "region".to_owned(),
      "zone".to_owned(),
      "sub-zone".to_owned(),
    )];
    let metadata = vec![vec![(
      "envoy.lb".to_owned(),
      "service".to_owned(),
      "service-c".to_owned(),
    )]];
    cluster
      .add_hosts_with_hostnames_and_locality_to_priority(
        2,
        &["192.0.2.12:443".to_owned()],
        &["service-c.test".to_owned()],
        &[3],
        &locality,
        &metadata,
      )
      .expect("the full hostname-aware method must call the same ABI");

    assert_eq!(
      *crate::mod_test::MOCK_CLUSTER_ADD_HOSTS_WITH_HOSTNAMES_CALLS
        .lock()
        .unwrap(),
      vec![
        (
          0,
          vec![b"service-a.test".to_vec(), b"service-b.test".to_vec()]
        ),
        (2, vec![b"service-c.test".to_vec()])
      ]
    );

    cluster
      .add_hosts(&addresses, &weights)
      .expect("the existing method must call the existing ABI callback");
    assert_eq!(
      crate::mod_test::MOCK_CLUSTER_ADD_HOSTS_CALLS.load(Ordering::SeqCst),
      1
    );

    // Mismatched non-hostname slice lengths must be rejected before the ABI call.
    let localities = vec![
      (
        "region".to_owned(),
        "zone".to_owned(),
        "sub-zone".to_owned(),
      ),
      (
        "region".to_owned(),
        "zone".to_owned(),
        "sub-zone".to_owned(),
      ),
    ];
    assert!(cluster.add_hosts(&addresses, &weights[.. 1]).is_none());
    assert!(cluster
      .add_hosts_with_locality(&addresses, &weights, &localities[.. 1], &[])
      .is_none());
    let metadata_short = vec![vec![("f".to_owned(), "k".to_owned(), "v".to_owned())]];
    assert!(cluster
      .add_hosts_with_locality(&addresses, &weights, &localities, &metadata_short)
      .is_none());
    let metadata_ragged = vec![
      vec![("f".to_owned(), "k".to_owned(), "v".to_owned())],
      Vec::new(),
    ];
    assert!(cluster
      .add_hosts_with_locality(&addresses, &weights, &localities, &metadata_ragged)
      .is_none());

    // The rejected calls must not reach the ABI, so the call count is unchanged.
    assert_eq!(
      crate::mod_test::MOCK_CLUSTER_ADD_HOSTS_CALLS.load(Ordering::SeqCst),
      1
    );

    // A rectangular metadata block with matching lengths still dispatches.
    let metadata_ok = vec![
      vec![("f".to_owned(), "k".to_owned(), "v0".to_owned())],
      vec![("f".to_owned(), "k".to_owned(), "v1".to_owned())],
    ];
    let hosts = cluster
      .add_hosts_with_locality(&addresses, &weights, &localities, &metadata_ok)
      .expect("matching rectangular slices must dispatch");
    assert_eq!(hosts.len(), 2);
    assert_eq!(
      crate::mod_test::MOCK_CLUSTER_ADD_HOSTS_CALLS.load(Ordering::SeqCst),
      2
    );
  }

  // The stub in `lib_test.rs` accepts any non-null config.
  #[test]
  fn use_persistent_host_partitions_forwards_to_envoy() {
    let config = EnvoyClusterMetricsImpl {
      raw: 0x1 as abi::envoy_dynamic_module_type_cluster_config_envoy_ptr,
    };
    assert!(config.use_persistent_host_partitions());
    let null_config = EnvoyClusterMetricsImpl {
      raw: std::ptr::null_mut(),
    };
    assert!(!null_config.use_persistent_host_partitions());
  }

  // The stubs in `lib_test.rs` report two health-changed hosts for a null load balancer and an
  // unknown count for any other.
  #[test]
  fn get_member_update_health_changed_hosts_reads_count_and_hosts() {
    let lb = EnvoyClusterLoadBalancerImpl::new(std::ptr::null_mut());
    assert_eq!(lb.get_member_update_health_changed_host_count(), Some(2));

    let (host, priority, health) = lb.get_member_update_health_changed_host(0).unwrap();
    assert_eq!(host as usize, 0xAB);
    assert_eq!(priority, 1);
    assert_eq!(health, abi::envoy_dynamic_module_type_host_health::Degraded);
    let (host, priority, health) = lb.get_member_update_health_changed_host(1).unwrap();
    assert_eq!(host as usize, 0xCD);
    assert_eq!(priority, 0);
    assert_eq!(health, abi::envoy_dynamic_module_type_host_health::Healthy);
    assert!(lb.get_member_update_health_changed_host(2).is_none());

    let unknown =
      EnvoyClusterLoadBalancerImpl::new(0x1 as abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr);
    assert_eq!(unknown.get_member_update_health_changed_host_count(), None);
  }

  // The per-request accessor callbacks are satisfied by the link-time stubs in lib_test.rs.
  #[test]
  fn cluster_lb_context_ref_reads_through_the_per_request_callbacks() {
    // A non-null sentinel: the stubs ignore the pointer value, and report no hash and zero headers.
    let ctx = ClusterLbContextRef::new(0x1 as _, std::ptr::null_mut());
    assert_eq!(ctx.compute_hash_key(), None);
    assert_eq!(ctx.get_downstream_headers_size(), 0);
  }
}
