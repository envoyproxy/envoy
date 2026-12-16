pub use crate::abi::envoy_dynamic_module_type_bootstrap_ecds_config_encoding as EcdsConfigEncoding;
use crate::abi::{
  envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_add_or_update,
  envoy_dynamic_module_type_bootstrap_config_snapshot_result as ConfigSnapshotResult,
  envoy_dynamic_module_type_metrics_result,
};
use crate::buffer::EnvoyBuffer;
use crate::{
  abi,
  bytes_to_module_buffer,
  drop_wrapped_c_void_ptr,
  ffi_export,
  str_to_module_buffer,
  strs_to_module_buffers,
  wrap_into_c_void_ptr,
  EnvoyCounterId,
  EnvoyCounterVecId,
  EnvoyGaugeId,
  EnvoyGaugeVecId,
  EnvoyHistogramId,
  EnvoyHistogramVecId,
  NewBootstrapExtensionConfigFunction,
  NEW_BOOTSTRAP_EXTENSION_CONFIG_FUNCTION,
};
#[cfg(any(test, feature = "mock"))]
use mockall::*;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr::NonNull;

/// A config dump provider to include in a snapshot.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum ConfigSnapshotProvider<'a> {
  /// The server's bootstrap configuration.
  Bootstrap,
  /// Cluster configurations.
  Clusters,
  /// Endpoint assignments for active clusters. The name filter and each assignment's
  /// `cluster_name` use the EDS service name, or the cluster name when none is set.
  Endpoints,
  /// Listener configurations.
  Listeners,
  /// Route configurations.
  Routes,
  /// Scoped route configurations.
  RouteScopes,
  /// Secret configurations.
  Secrets,
  /// HTTP filters configured through ECDS.
  EcdsHttpFilters,
  /// Upstream HTTP filters configured through ECDS.
  EcdsUpstreamHttpFilters,
  /// Network filters configured through ECDS.
  EcdsNetworkFilters,
  /// Upstream network filters configured through ECDS.
  EcdsUpstreamNetworkFilters,
  /// TCP listener filters configured through ECDS.
  EcdsTcpListenerFilters,
  /// UDP listener filters configured through ECDS.
  EcdsUdpListenerFilters,
  /// UDP session filters configured through ECDS.
  EcdsUdpSessionFilters,
  /// QUIC listener filters configured through ECDS.
  EcdsQuicListenerFilters,
  /// A provider registered by another extension.
  Custom(&'a str),
}

impl ConfigSnapshotProvider<'_> {
  fn as_str(&self) -> &str {
    match self {
      Self::Bootstrap => "bootstrap",
      Self::Clusters => "clusters",
      Self::Endpoints => "endpoint",
      Self::Listeners => "listeners",
      Self::Routes => "routes",
      Self::RouteScopes => "route_scopes",
      Self::Secrets => "secrets",
      Self::EcdsHttpFilters => "ecds_filter_http",
      Self::EcdsUpstreamHttpFilters => "ecds_filter_upstream_http",
      Self::EcdsNetworkFilters => "ecds_filter_network",
      Self::EcdsUpstreamNetworkFilters => "ecds_filter_upstream_network",
      Self::EcdsTcpListenerFilters => "ecds_filter_tcp_listener",
      Self::EcdsUdpListenerFilters => "ecds_filter_udp_listener",
      Self::EcdsUdpSessionFilters => "ecds_filter_udp_session",
      Self::EcdsQuicListenerFilters => "ecds_filter_quic_listener",
      Self::Custom(name) => name,
    }
  }
}

/// A configuration snapshot that can move between threads.
/// Drop it before its owning [`BootstrapExtensionConfig`] is destroyed. Join workers holding
/// snapshots in the config's [`Drop`] implementation.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyBootstrapExtensionConfigSnapshot: Send {
  /// Encodes the snapshot as ConfigDump JSON.
  /// Encoding can be expensive; use a module-owned thread to avoid blocking Envoy's main thread or
  /// workers.
  /// Only protobuf fields annotated as sensitive are redacted. Metadata, opaque strings and module
  /// configuration may still contain sensitive data. Encoding fails for unknown or unlinked Any
  /// types.
  fn into_json(self: Box<Self>) -> Result<Vec<u8>, ConfigSnapshotError>;
}

#[derive(Debug)]
struct EnvoyBootstrapExtensionConfigSnapshotImpl {
  raw: NonNull<std::ffi::c_void>,
}

// the ABI permits exclusive use and release on any thread
unsafe impl Send for EnvoyBootstrapExtensionConfigSnapshotImpl {}

impl EnvoyBootstrapExtensionConfigSnapshot for EnvoyBootstrapExtensionConfigSnapshotImpl {
  fn into_json(self: Box<Self>) -> Result<Vec<u8>, ConfigSnapshotError> {
    extern "C" fn receive_json(
      json: abi::envoy_dynamic_module_type_envoy_buffer,
      user_data: *mut std::ffi::c_void,
    ) {
      let output = unsafe { &mut *user_data.cast::<Vec<u8>>() };
      let bytes =
        unsafe { crate::ffi_helpers::slice_from_raw_or_empty(json.ptr.cast::<u8>(), json.length) };
      output.extend_from_slice(bytes);
    }

    let mut output = Vec::new();
    let success = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_serialize(
        self.raw.as_ptr(),
        Some(receive_json),
        std::ptr::from_mut(&mut output).cast(),
      )
    };
    if success {
      Ok(output)
    } else {
      Err(ConfigSnapshotError::EncodingFailed)
    }
  }
}

impl Drop for EnvoyBootstrapExtensionConfigSnapshotImpl {
  fn drop(&mut self) {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_delete(
        self.raw.as_ptr(),
      )
    }
  }
}

/// A collection or encoding failure.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ConfigSnapshotError {
  /// Called off the main thread, before `on_server_initialized`, during shutdown, from a cluster,
  /// listener or secret lifecycle hook, whatever triggered it, from another bootstrap hook Envoy
  /// runs inside an xDS update or a resource's destruction, or while another collection runs. A
  /// call off the main thread also reports an Envoy bug.
  NotAllowed,
  /// The name filter is invalid or its RE2 program size exceeds
  /// `re2.max_program_size.error_level`.
  InvalidRegex,
  /// Admin support is unavailable.
  Unavailable,
  /// Collection failed for another reason, such as a provider throwing or returning no message.
  CollectionFailed,
  /// The collected messages could not be encoded as JSON.
  EncodingFailed,
}

impl std::fmt::Display for ConfigSnapshotError {
  fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
    f.write_str(match self {
      Self::NotAllowed => "config snapshot collection not allowed",
      Self::InvalidRegex => "invalid config snapshot name regex",
      Self::Unavailable => "config snapshot unavailable",
      Self::CollectionFailed => "config snapshot collection failed",
      Self::EncodingFailed => "config snapshot encoding failed",
    })
  }
}

impl std::error::Error for ConfigSnapshotError {}

/// The source of a bootstrap extension's ECDS configuration.
#[derive(Debug, Clone, Copy)]
pub struct EcdsSubscription<'a> {
  /// The name of the `envoy.config.core.v3.TypedExtensionConfig` resource.
  pub name: &'a str,
  /// A JSON-encoded `envoy.config.core.v3.ExtensionConfigSource`.
  pub source_json: &'a str,
}

/// A changed or removed ECDS resource. Buffers are borrowed for the hook invocation.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EcdsUpdate<'a> {
  /// A configuration with its SotW response version or Delta resource version. Filesystem
  /// updates may have an empty version. xDS-TP names have sorted context parameters.
  Config {
    name: &'a str,
    version: &'a str,
    type_url: &'a str,
    encoding: EcdsConfigEncoding,
    config: &'a [u8],
  },
  /// An explicit removal or TTL expiry. Delta may report a missing resource before any config.
  Removed { name: &'a str },
}

/// The kind of active resource to enumerate with
/// [`EnvoyBootstrapExtensionConfig::active_resource_names`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ActiveResourceKind {
  /// The named filter chains of the active listeners: inline chains, the default filter chain,
  /// and FCDS chains that an active listener's matcher references and that are committed.
  FilterChain,
  /// The names of the active clusters.
  Cluster,
  /// The transport socket match names present in every active cluster that has matches. Clusters
  /// with no matches do not constrain the result.
  TransportSocketMatch,
  /// The names of the delivered dynamic (SDS) secrets: TLS certificates, certificate validation
  /// contexts, session ticket keys and generic secrets.
  Secret,
}

/// An xDS processing outcome or client-initiated unsubscription.
///
/// Versions are `version_info` for SotW or `system_version_info` for Delta, rather than
/// per-resource versions. Nonces are scoped to the xDS stream and resource type.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum XdsUpdate<'a> {
  /// A response was accepted.
  Accepted { version: &'a str, nonce: &'a str },
  /// A response was rejected. The version and nonce identify the rejected response;
  /// `error_details` is the NACK message and may quote rejected configuration.
  Rejected {
    version: &'a str,
    nonce: &'a str,
    error_details: &'a str,
  },
  /// The last watch on the stream dropped interest in this resource.
  Unsubscribed { resource_name: &'a str },
}

/// EnvoyBootstrapExtensionConfig is the Envoy-side bootstrap extension configuration.
/// This is a handle to the Envoy configuration object.
#[cfg_attr(any(test, feature = "mock"), automock)]
#[allow(clippy::needless_lifetimes)] // Explicit lifetime specifiers are needed for mockall.
pub trait EnvoyBootstrapExtensionConfig {
  /// Create a new implementation of the [`EnvoyBootstrapExtensionConfigScheduler`] trait.
  ///
  /// This can be used to schedule an event to the main thread where the config is running.
  ///
  /// This must only be called on the main thread, e.g. during the bootstrap extension config
  /// creation or from the main thread hooks. Only the returned scheduler can be used from any
  /// thread.
  fn new_scheduler(&self) -> Box<dyn EnvoyBootstrapExtensionConfigScheduler>;

  /// Send an HTTP callout to the given cluster with the given headers and optional body.
  ///
  /// Headers must contain the `:method`, `:path`, and `host` headers.
  ///
  /// This returns a tuple of (status, callout_id):
  ///   * Success + valid callout_id: The callout was started successfully. The callout ID can be
  ///     used to correlate the response in [`BootstrapExtensionConfig::on_http_callout_done`].
  ///   * ClusterNotFound: The cluster does not exist, the server is not initialized yet, or the
  ///     extension is destroyed.
  ///   * MissingRequiredHeaders: The headers are missing required headers.
  ///   * CannotCreateRequest: The request could not be created, e.g., there's no healthy upstream
  ///     host in the cluster, or this was called off the main thread.
  ///
  /// The callout result will be delivered to the [`BootstrapExtensionConfig::on_http_callout_done`]
  /// method.
  ///
  /// This must be called on the main thread. To call from other threads, use the scheduler
  /// mechanism to post an event to the main thread first.
  fn send_http_callout<'a>(
    &mut self,
    _cluster_name: &'a str,
    _headers: Vec<(&'a str, &'a [u8])>,
    _body: Option<&'a [u8]>,
    _timeout_milliseconds: u64,
  ) -> (
    abi::envoy_dynamic_module_type_http_callout_init_result,
    u64, // callout id
  );

  /// Signal that the module's initialization is complete. Envoy automatically registers an init
  /// target for every bootstrap extension, blocking traffic until this is called.
  ///
  /// The module must call this exactly once during or after `new_bootstrap_extension_config` to
  /// unblock Envoy. If the module does not require asynchronous initialization, it should call
  /// this immediately during config creation.
  ///
  /// When this completes the initialization of Envoy, it can run other hooks and start the workers
  /// before it returns, and it waits until every worker ran the worker events posted before it. Do
  /// not hold a lock across this call that those hooks take. With the listener writer enabled,
  /// Envoy finishes initializing only once it applied the listener writes queued before this call,
  /// or the module removed them. Writes can only be queued after the server is initialized, so a
  /// module whose listeners must serve from the first connection calls this only after it queued
  /// their writes.
  ///
  /// This must be called on the main thread. To call from other threads, use the scheduler
  /// mechanism to post an event to the main thread first.
  fn signal_init_complete(&self);

  /// Define a new counter scoped to this bootstrap extension config with the given name.
  fn define_counter(
    &mut self,
    name: &str,
  ) -> Result<EnvoyCounterId, envoy_dynamic_module_type_metrics_result>;

  /// Define a new counter vec scoped to this bootstrap extension config with the given name.
  fn define_counter_vec<'a>(
    &mut self,
    name: &str,
    label_names: &[&'a str],
  ) -> Result<EnvoyCounterVecId, envoy_dynamic_module_type_metrics_result>;

  /// Define a new gauge scoped to this bootstrap extension config with the given name.
  fn define_gauge(
    &mut self,
    name: &str,
  ) -> Result<EnvoyGaugeId, envoy_dynamic_module_type_metrics_result>;

  /// Define a new gauge vec scoped to this bootstrap extension config with the given name.
  fn define_gauge_vec<'a>(
    &mut self,
    name: &str,
    label_names: &[&'a str],
  ) -> Result<EnvoyGaugeVecId, envoy_dynamic_module_type_metrics_result>;

  /// Define a new histogram scoped to this bootstrap extension config with the given name.
  fn define_histogram(
    &mut self,
    name: &str,
  ) -> Result<EnvoyHistogramId, envoy_dynamic_module_type_metrics_result>;

  /// Define a new histogram vec scoped to this bootstrap extension config with the given name.
  fn define_histogram_vec<'a>(
    &mut self,
    name: &str,
    label_names: &[&'a str],
  ) -> Result<EnvoyHistogramVecId, envoy_dynamic_module_type_metrics_result>;

  /// Increment the counter with the given id.
  fn increment_counter(
    &self,
    id: EnvoyCounterId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Increment the counter vec with the given id.
  fn increment_counter_vec<'a>(
    &self,
    id: EnvoyCounterVecId,
    label_values: &[&'a str],
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Set the value of the gauge with the given id.
  fn set_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Set the value of the gauge vec with the given id.
  fn set_gauge_vec<'a>(
    &self,
    id: EnvoyGaugeVecId,
    label_values: &[&'a str],
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Increase the gauge with the given id.
  fn increase_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Increase the gauge vec with the given id.
  fn increase_gauge_vec<'a>(
    &self,
    id: EnvoyGaugeVecId,
    label_values: &[&'a str],
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Decrease the gauge with the given id.
  fn decrease_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Decrease the gauge vec with the given id.
  fn decrease_gauge_vec<'a>(
    &self,
    id: EnvoyGaugeVecId,
    label_values: &[&'a str],
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Record a value in the histogram with the given id.
  fn record_histogram_value(
    &self,
    id: EnvoyHistogramId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Record a value in the histogram vec with the given id.
  fn record_histogram_value_vec<'a>(
    &self,
    id: EnvoyHistogramVecId,
    label_values: &[&'a str],
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Create a new timer on the main thread dispatcher.
  ///
  /// The timer is not armed upon creation. Call [`EnvoyBootstrapExtensionTimer::enable`] to arm it.
  /// When the timer fires, [`BootstrapExtensionConfig::on_timer_fired`] is called on the main
  /// thread.
  ///
  /// The returned timer handle owns the underlying Envoy timer and will destroy it when dropped.
  ///
  /// This must be called on the main thread.
  fn new_timer(&self) -> Box<dyn EnvoyBootstrapExtensionTimer>;

  /// Watch a file or directory for changes. Each call creates a new watcher for the given path.
  /// The watcher lifetime is managed by Envoy and tied to the config — all watchers are
  /// automatically destroyed when the config is destroyed.
  ///
  /// When a change is detected, [`BootstrapExtensionConfig::on_file_changed`] is called on the
  /// main thread.
  ///
  /// Returns `true` if the watch was successfully added, `false` otherwise (e.g. file does not
  /// exist).
  ///
  /// This must be called on the main thread.
  fn add_file_watch(&self, path: &str, events: u32) -> bool;

  /// Register a custom admin HTTP endpoint.
  ///
  /// When the endpoint is requested, [`BootstrapExtensionConfig::on_admin_request`] is called.
  ///
  /// * `path_prefix` is the URL prefix to handle (e.g. "/my_module/status").
  /// * `help_text` is the help text displayed in the admin console.
  /// * `removable` if true, allows the handler to be removed later via
  ///   [`EnvoyBootstrapExtensionConfig::remove_admin_handler`].
  /// * `mutates_server_state` if true, indicates the handler mutates server state.
  ///
  /// Returns `true` if the handler was successfully registered, `false` otherwise, for example
  /// once the extension is destroyed.
  ///
  /// This must be called on the main thread.
  fn register_admin_handler(
    &self,
    path_prefix: &str,
    help_text: &str,
    removable: bool,
    mutates_server_state: bool,
  ) -> bool;

  /// Remove a previously registered admin HTTP endpoint.
  ///
  /// * `path_prefix` is the URL prefix of the handler to remove.
  ///
  /// Returns `true` if the handler was successfully removed, `false` otherwise, for example once
  /// the extension is destroyed.
  ///
  /// This must be called on the main thread.
  fn remove_admin_handler(&self, path_prefix: &str) -> bool;

  /// Enable cluster lifecycle event notifications. When enabled, the module will receive
  /// [`BootstrapExtensionConfig::on_cluster_add_or_update`] and
  /// [`BootstrapExtensionConfig::on_cluster_removal`] callbacks when clusters are added, updated,
  /// or removed from the ClusterManager.
  ///
  /// This must be called on the main thread, typically during or after `on_server_initialized`,
  /// since the ClusterManager is not available until that point.
  ///
  /// This should be called at most once. Subsequent calls are no-ops and return `false`. This
  /// also returns `false` once the server began to shut down and when Envoy runs with
  /// `--mode init_only`.
  fn enable_cluster_lifecycle(&self) -> bool;

  /// Subscribes to ECDS on the main thread after server initialization. Updates call
  /// [`BootstrapExtensionConfig::on_ecds_update`] until shutdown. Filesystem sources can invoke
  /// the hook before this call returns; do not hold a lock across it that the hook takes.
  ///
  /// Returns false before server initialization, after shutdown, in `--mode init_only`, if already
  /// subscribed, or if the name or source is invalid or in use. Another bootstrap extension cannot
  /// use the same ADS or xDS-TP name. Filters conflict only on ADS. Default configs are
  /// unsupported. For types Envoy does not link, use `TypedStruct`, or `BytesValue` for binary
  /// payloads. An accepted payload that Envoy cannot render fails the whole unfiltered config dump.
  fn subscribe_ecds<'a>(&self, source: EcdsSubscription<'a>) -> bool;

  /// Collects and redacts selected providers synchronously on the main thread after initialization
  /// and before shutdown. Missing providers are omitted, duplicates are collected once, and results
  /// are sorted by provider key. An empty selection collects nothing.
  /// [`ConfigSnapshotProvider::Endpoints`] includes active cluster endpoint assignments.
  /// `name_regex` applies a full-match RE2 resource name filter where supported; `None` or an empty
  /// expression selects all names. Cost grows with the selected resources, so combine frequent
  /// notifications into one collection.
  ///
  /// Collection is refused in cluster, listener or secret lifecycle hooks, whatever triggered them,
  /// and in other bootstrap hooks Envoy runs inside an xDS update or a resource's destruction.
  /// Providers can contain partial changes under the previous version. Defer collection with
  /// [`Self::new_scheduler`]. Callout failures during cluster removal are already reported from a
  /// posted callback.
  /// No admin listener is needed and admin `allow_paths` does not restrict access.
  fn get_config_snapshot<'a>(
    &self,
    providers: &[ConfigSnapshotProvider<'a>],
    name_regex: Option<&'a str>,
  ) -> Result<Box<dyn EnvoyBootstrapExtensionConfigSnapshot>, ConfigSnapshotError>;

  /// Enable listener lifecycle event notifications. When enabled, the module will receive
  /// [`BootstrapExtensionConfig::on_listener_add_or_update`] and
  /// [`BootstrapExtensionConfig::on_listener_removal`] callbacks when listeners are added, updated,
  /// or removed from the ListenerManager.
  ///
  /// This must be called on the main thread, typically during or after `on_server_initialized`,
  /// since the ListenerManager is not available until that point.
  ///
  /// This should be called at most once. Subsequent calls are no-ops and return `false`. This
  /// also returns `false` once the server began to shut down and when Envoy runs with
  /// `--mode init_only`.
  fn enable_listener_lifecycle(&self) -> bool;

  /// Enable secret lifecycle event notifications. When enabled, the module will receive
  /// [`BootstrapExtensionConfig::on_secret_add_or_update`] and
  /// [`BootstrapExtensionConfig::on_secret_removal`] for the dynamic TLS certificate secrets only.
  /// SDS secrets are independent xDS resources, so these fire even when no cluster or listener is
  /// re-pushed.
  ///
  /// Before this returns, `on_secret_add_or_update` is called once for each name that has
  /// delivered a secret, so do not hold a lock or borrow across this call that the hook also takes.
  ///
  /// This must be called on the main thread, during or after `on_server_initialized`. Calls before
  /// that return `false`.
  ///
  /// This should be called at most once. Subsequent calls are no-ops and return `false`. This
  /// also returns `false` once the server began to shut down and when Envoy runs with
  /// `--mode init_only`.
  fn enable_secret_lifecycle(&self) -> bool;

  /// Enables or disables [`BootstrapExtensionConfig::on_xds_update`] notifications.
  ///
  /// Call on the main thread, typically during or after
  /// [`BootstrapExtension::on_server_initialized`]. Calls are idempotent. Disabling returns `true`.
  /// Enabling returns `false` before server initialization, after shutdown begins, or in
  /// `--mode init_only`. Calling off the main thread reports an Envoy bug and returns `false`.
  /// Notifications stop when shutdown begins.
  fn set_xds_notifications(&self, enabled: bool) -> bool;

  /// Returns the names of the currently active resources of the given kind, each at most once. See
  /// [`ActiveResourceKind`] for what each kind reports. This must be called on the main thread. It
  /// returns nothing before the server is initialized and once the extension is destroyed.
  fn active_resource_names(&self, kind: ActiveResourceKind) -> Vec<String>;

  /// Run [`BootstrapExtensionConfig::on_worker_event`] on every worker thread, followed by
  /// [`BootstrapExtensionConfig::on_run_on_all_workers_done`] on the main thread. The main thread
  /// does not run the worker event.
  ///
  /// A worker runs the event after it applied every cluster, host, listener and filter chain change
  /// that Envoy posted to it before this call. Host health, weight and metadata changes merged by
  /// the `update_merge_window` of a cluster may reach the workers later. The workers start only
  /// after initialization completes, so do not wait for the done hook before calling
  /// [`EnvoyBootstrapExtensionConfig::signal_init_complete`]. That call can wait for the workers to
  /// run these events, so do not hold a lock across it that the worker event hook takes.
  ///
  /// Returns `false` when called off the main thread, before
  /// [`BootstrapExtension::on_server_initialized`], or after shutdown began. A call off the main
  /// thread also reports an Envoy bug.
  fn run_on_all_workers(&self, event_id: u64) -> bool;

  /// Enable the cluster writer. Until this is called,
  /// [`EnvoyBootstrapExtensionConfig::cluster_writer_add_or_update`] and
  /// [`EnvoyBootstrapExtensionConfig::cluster_writer_remove`] return `NotAllowed`.
  ///
  /// This must be called on the main thread. It can be called before the server is initialized,
  /// for example from the config creation function.
  ///
  /// This should be called at most once. Subsequent calls are no-ops and return `false`. This
  /// also returns `false` once the server began to shut down.
  fn enable_cluster_writer(&self) -> bool;

  /// Queue a write of a cluster. This needs
  /// [`EnvoyBootstrapExtensionConfig::enable_cluster_writer`] first.
  ///
  /// * `cluster_name` is the name of the cluster. Only write clusters that no other component
  ///   writes. A write of a cluster that exists and that this extension does not own completes as
  ///   `Failed`.
  /// * `cluster` is the serialized `envoy.config.cluster.v3.Cluster`, whose name must equal
  ///   `cluster_name`.
  /// * `version_info` is stored with the cluster when the write changes it, and shown in the config
  ///   dump.
  ///
  /// This returns a tuple of (result, update_id). When the result is `Success`, the outcome
  /// arrives in [`BootstrapExtensionConfig::on_cluster_writer_update_done`] with the same update
  /// ID. Otherwise the update ID is 0.
  ///
  /// Envoy does not wait for written clusters before it finishes initializing. To serve them from
  /// the first request, call [`EnvoyBootstrapExtensionConfig::signal_init_complete`] only after
  /// their writes completed as active. While Envoy applies a burst of writes, it holds back the
  /// EDS, LEDS and SDS requests on the ADS stream and the xDS-TP authority streams, including their
  /// ACKs, for about one second. A burst of the listener writer extends this hold.
  ///
  /// This must be called on the main thread after the server is initialized, for example from
  /// [`BootstrapExtensionConfig::on_scheduled`].
  fn cluster_writer_add_or_update(
    &self,
    cluster_name: &str,
    cluster: &[u8],
    version_info: &str,
  ) -> (
    abi::envoy_dynamic_module_type_bootstrap_cluster_writer_update_result,
    u64,
  );

  /// Queue the removal of a cluster that this extension owns. A queued write of the cluster
  /// completes as `Removed`. Returns `NotFound` when the extension neither owns nor has queued a
  /// cluster with this name. A removal has no outcome of its own, and the workers can use the
  /// cluster until Envoy applies it and each worker processes the removal.
  ///
  /// This must be called on the main thread after the server is initialized, for example from
  /// [`BootstrapExtensionConfig::on_scheduled`].
  fn cluster_writer_remove(
    &self,
    cluster_name: &str,
  ) -> abi::envoy_dynamic_module_type_bootstrap_cluster_writer_removal_result;

  /// Enable the listener writer. Until this is called,
  /// [`EnvoyBootstrapExtensionConfig::listener_writer_add_or_update`] and
  /// [`EnvoyBootstrapExtensionConfig::listener_writer_remove`] return `NotAllowed`.
  ///
  /// This must be called on the main thread. It can be called before the server is initialized,
  /// for example from the config creation function.
  ///
  /// This should be called at most once. Subsequent calls are no-ops and return `false`. This
  /// also returns `false` once the server began to shut down.
  fn enable_listener_writer(&self) -> bool;

  /// Queue a write of a listener. This needs
  /// [`EnvoyBootstrapExtensionConfig::enable_listener_writer`] first.
  ///
  /// * `listener_name` is the name of the listener, which must not be empty. Only write listeners
  ///   that no other component writes. A write of a listener that exists and that this extension
  ///   does not own completes as `Failed`.
  /// * `listener` is the serialized `envoy.config.listener.v3.Listener`, whose name must equal
  ///   `listener_name`.
  /// * `version_info` is stored with the listener when the write changes it, and shown in the
  ///   config dump. A change of only the filter chains of an active listener can keep the previous
  ///   version.
  ///
  /// This returns a tuple of (result, update_id). When the result is `Success`, the update ID is
  /// nonzero and increases with every accepted write, and the outcome arrives in
  /// [`BootstrapExtensionConfig::on_listener_writer_update_done`] with the same update ID. The
  /// result is `NotAllowed` and the update ID is 0 before the writer is enabled, before
  /// [`BootstrapExtension::on_server_initialized`], after shutdown began, or off the main thread.
  /// A call off the main thread also reports an Envoy bug.
  ///
  /// A State-of-the-World LDS update that leaves the written listeners out does not remove them.
  /// Writes queued before Envoy finishes initializing its static and CDS clusters are applied once
  /// it has. When the listener is written again before Envoy applied the previous write, Envoy
  /// applies only the latest write and the previous one completes as `Superseded`. The cluster and
  /// listener writers apply their writes independently, so write a listener whose inline routes
  /// name a written cluster only after that cluster write completed as active. A listener can be
  /// written before the filter chains that it finds by name. The writes queued before
  /// [`EnvoyBootstrapExtensionConfig::signal_init_complete`] are applied before Envoy finishes
  /// initializing, and Envoy starts its workers once their listeners warmed. Their writes complete
  /// as active once the workers started, so do not wait for them before signaling. A written
  /// listener has the same authority as a listener delivered by LDS, so build listeners from a
  /// schema that the module owns. While Envoy applies a burst of writes, it holds back the RDS,
  /// SRDS, VHDS, FCDS and SDS requests on the ADS stream and the xDS-TP authority streams,
  /// including their ACKs, for about one second. A burst of the cluster writer extends this hold.
  ///
  /// This must be called on the main thread after the server is initialized, for example from
  /// [`BootstrapExtensionConfig::on_scheduled`].
  fn listener_writer_add_or_update(
    &self,
    listener_name: &str,
    listener: &[u8],
    version_info: &str,
  ) -> (
    abi::envoy_dynamic_module_type_bootstrap_listener_writer_update_result,
    u64,
  );

  /// Queue the removal of a listener that this extension owns. A write of the listener that is
  /// queued or warming completes as `Removed`, unless it becomes active before Envoy applies the
  /// removal. Returns `NotFound` when the extension neither owns nor has queued a listener with
  /// this name, and `NotAllowed` for the same reasons as a write. A removal has no outcome of its
  /// own. Once Envoy applies it, the workers stop accepting connections on the listener and drain
  /// its connections. With listener lifecycle events enabled,
  /// [`BootstrapExtensionConfig::on_listener_removal`] reports the removal.
  ///
  /// This must be called on the main thread after the server is initialized, for example from
  /// [`BootstrapExtensionConfig::on_scheduled`].
  fn listener_writer_remove(
    &self,
    listener_name: &str,
  ) -> abi::envoy_dynamic_module_type_bootstrap_listener_writer_removal_result;

  /// Enable the filter chain config writer. Until this is called,
  /// [`EnvoyBootstrapExtensionConfig::filter_chain_config_writer_add_or_update`] and
  /// [`EnvoyBootstrapExtensionConfig::filter_chain_config_writer_remove`] return `NotAllowed`.
  ///
  /// This must be called on the main thread. It can be called before the server is initialized,
  /// for example from the config creation function.
  ///
  /// This should be called at most once. Subsequent calls are no-ops and return `false`. This
  /// also returns `false` once the server began to shut down.
  fn enable_filter_chain_config_writer(&self) -> bool;

  /// Queue a write of a filter chain that the listeners with `fcds_config` find by name, as FCDS
  /// would deliver it. This needs
  /// [`EnvoyBootstrapExtensionConfig::enable_filter_chain_config_writer`] first.
  ///
  /// * `filter_chain_name` is the name of the filter chain, which must not be empty. Only write
  ///   filter chains that no other extension writes, since Envoy does not notice when another
  ///   extension writes or removes the same filter chain.
  /// * `filter_chain` is the serialized `envoy.config.listener.v3.FilterChain`, whose name must
  ///   equal `filter_chain_name`.
  ///
  /// This returns a tuple of (result, update_id). When the result is `Success`, the update ID is
  /// nonzero and increases with every accepted write, and the outcome arrives in
  /// [`BootstrapExtensionConfig::on_filter_chain_config_writer_update_done`] with the same update
  /// ID. The result is `NotAllowed` and the update ID is 0 before the writer is enabled, before
  /// [`BootstrapExtension::on_server_initialized`], after shutdown began, or off the main thread. A
  /// call off the main thread also reports an Envoy bug.
  ///
  /// A listener whose `fcds_config` has no `config_source` waits, without a timeout, until the
  /// filter chains that it finds by name are written and finished warming, so such a listener that
  /// Envoy creates before it starts its workers holds back the initialization of Envoy until then.
  /// A name is either discovered through FCDS or written by an extension. Envoy rejects a listener
  /// that requests a name of the other kind, and a write of a name that a listener requests through
  /// FCDS completes as `Failed`. A listener keeps its names until it is removed and has finished
  /// draining. Writes queued before Envoy finishes initializing its static and CDS clusters are
  /// applied once it has. When the filter chain is written again before Envoy applied the previous
  /// write, Envoy applies only the latest write and the previous one completes as `Superseded`. The
  /// cluster and filter chain config writers apply their writes independently, so write a filter
  /// chain whose inline routes name a written cluster only after that cluster write completed as
  /// active. A written filter chain has the same authority as a filter chain delivered by FCDS, so
  /// build filter chains from a schema that the module owns. A write that changes a filter chain
  /// drains the connections of its previous version on the listeners that use it.
  ///
  /// This must be called on the main thread after the server is initialized, for example from
  /// [`BootstrapExtensionConfig::on_scheduled`].
  fn filter_chain_config_writer_add_or_update(
    &self,
    filter_chain_name: &str,
    filter_chain: &[u8],
  ) -> (
    abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_result,
    u64,
  );

  /// Queue the removal of a filter chain that this extension owns. A write of the filter chain that
  /// is queued or warming completes as `Removed`, unless it becomes active before Envoy applies the
  /// removal. Returns `NotFound` when the extension neither owns nor has queued a filter chain with
  /// this name, and `NotAllowed` for the same reasons as a write. A removal has no outcome of its
  /// own. Once Envoy applies it, the listeners that use the filter chain drain its connections, and
  /// the listeners that wait for it stop waiting and can become active without it.
  ///
  /// This must be called on the main thread after the server is initialized, for example from
  /// [`BootstrapExtensionConfig::on_scheduled`].
  fn filter_chain_config_writer_remove(
    &self,
    filter_chain_name: &str,
  ) -> abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_removal_result;
}

/// EnvoyBootstrapExtension is the Envoy-side bootstrap extension.
/// This is a handle to the Envoy extension object.
pub trait EnvoyBootstrapExtension {
  /// Get the current value of a counter by name.
  ///
  /// Returns `Some(value)` if the counter exists, `None` otherwise.
  fn get_counter_value(&self, name: &str) -> Option<u64>;

  /// Get the current value of a gauge by name.
  ///
  /// Returns `Some(value)` if the gauge exists, `None` otherwise.
  fn get_gauge_value(&self, name: &str) -> Option<u64>;

  /// Get the summary statistics of a histogram by name.
  ///
  /// Returns `Some((sample_count, sample_sum))` if the histogram exists, `None` otherwise.
  /// These are cumulative statistics since the server started.
  fn get_histogram_summary(&self, name: &str) -> Option<(u64, f64)>;

  /// Iterate over all counters in the stats store.
  ///
  /// The callback receives the counter name and its current value.
  /// Return `true` to continue iteration, `false` to stop.
  ///
  /// This must be called on the main thread.
  fn iterate_counters(&self, callback: &mut dyn FnMut(&str, u64) -> bool);

  /// Iterate over all gauges in the stats store.
  ///
  /// The callback receives the gauge name and its current value.
  /// Return `true` to continue iteration, `false` to stop.
  ///
  /// This must be called on the main thread.
  fn iterate_gauges(&self, callback: &mut dyn FnMut(&str, u64) -> bool);

  /// Watch a runtime key. The extension then receives [`BootstrapExtension::on_runtime_update`]
  /// when the value of the key changes in a newly loaded runtime snapshot, for example on an RTDS
  /// update, a disk layer update or a request to the admin `/runtime_modify` endpoint. Call this
  /// once for each key to watch. The key does not need to have a value yet, and its value when this
  /// is called is not reported.
  ///
  /// This can only be called from [`BootstrapExtension::on_server_initialized`]. RTDS may or may
  /// not have delivered its layers by then, so read the current value with the runtime getters
  /// such as [`crate::get_runtime_bool`] when starting to watch the key.
  ///
  /// Returns `false` if the key is empty or already watched, outside of
  /// [`BootstrapExtension::on_server_initialized`], or once the server began to shut down.
  fn enable_runtime_update(&self, key: &str) -> bool;
}

/// The value of a watched runtime key, as given to [`BootstrapExtension::on_runtime_update`].
#[derive(Debug, Clone, PartialEq)]
pub enum RuntimeValue {
  /// A boolean, as read by [`crate::get_runtime_bool`].
  Bool(bool),
  /// A non-negative integer, as read exactly by [`crate::get_runtime_int`]. An integer is not
  /// reported as [`RuntimeValue::Bool`], though [`crate::get_runtime_bool`] also reads it as one.
  Int(u64),
  /// Any other number, as read by [`crate::get_runtime_number`].
  Number(f64),
  /// A non-empty string that reads as neither a number nor a boolean, as read by
  /// [`crate::get_runtime_string`]. The text of a structured value that is not a fractional
  /// percent is unspecified.
  String(String),
}

/// BootstrapExtensionConfig is the module-side bootstrap extension configuration.
///
/// This trait must be implemented by the module to handle bootstrap extension configuration.
/// The object is created when the corresponding Envoy bootstrap extension config is created, and
/// it is dropped when the corresponding Envoy bootstrap extension config is destroyed. Therefore,
/// the implementation is recommended to implement the [`Drop`] trait to handle the necessary
/// cleanup.
///
/// Implementations must also be `Send + Sync` since they may be accessed from multiple threads.
pub trait BootstrapExtensionConfig: Send + Sync {
  /// Create a new bootstrap extension instance.
  ///
  /// This is called when a new bootstrap extension is created.
  fn new_bootstrap_extension(
    &self,
    envoy_extension: &mut dyn EnvoyBootstrapExtension,
  ) -> Box<dyn BootstrapExtension>;

  /// This is called when a new event is scheduled via the
  /// [`EnvoyBootstrapExtensionConfigScheduler::commit`] for this [`BootstrapExtensionConfig`].
  ///
  /// * `envoy_extension_config` can be used to interact with the underlying Envoy config object.
  /// * `event_id` is the ID of the event that was scheduled with
  ///   [`EnvoyBootstrapExtensionConfigScheduler::commit`] to distinguish multiple scheduled events.
  fn on_scheduled(
    &self,
    _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _event_id: u64,
  ) {
  }

  /// This is called when an HTTP callout response is received. Envoy reports a failure of a
  /// callout in flight from a later callback on the main thread.
  ///
  /// * `envoy_extension_config` can be used to interact with the underlying Envoy config object.
  /// * `callout_id` is the ID of the callout returned by
  ///   [`EnvoyBootstrapExtensionConfig::send_http_callout`].
  /// * `result` is the result of the callout.
  /// * `response_headers` is a list of key-value pairs of the response headers. This is optional.
  /// * `response_body` is the response body. This is optional.
  fn on_http_callout_done(
    &self,
    _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _callout_id: u64,
    _result: abi::envoy_dynamic_module_type_http_callout_result,
    _response_headers: Option<&[(EnvoyBuffer, EnvoyBuffer)]>,
    _response_body: Option<&[EnvoyBuffer]>,
  ) {
  }

  /// This is called when a timer created via [`EnvoyBootstrapExtensionConfig::new_timer`] fires.
  ///
  /// * `envoy_extension_config` can be used to interact with the underlying Envoy config object.
  /// * `timer` is a non-owning reference to the timer that fired. The module can re-arm the timer
  ///   by calling [`EnvoyBootstrapExtensionTimer::enable`] on it.
  fn on_timer_fired(
    &self,
    _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _timer: &dyn EnvoyBootstrapExtensionTimer,
  ) {
  }

  /// Applies ECDS updates on the main thread with their payload encoding. Removals include TTL
  /// expiry and can arrive before any configuration.
  ///
  /// Return true to accept, or false to retain the previous settings. Rejecting an update NACKs
  /// the response, which may contain other ECDS resources and may have been partly applied.
  /// A rejected removal is only logged.
  /// The default rejects updates. This hook must not block.
  ///
  /// Initial fetch failures do not invoke this hook. A module waiting for its first configuration
  /// before completing initialization must set its own startup timeout.
  fn on_ecds_update(
    &self,
    _envoy: &mut dyn EnvoyBootstrapExtensionConfig,
    _update: EcdsUpdate<'_>,
  ) -> bool {
    false
  }

  /// This is called when a file watched via
  /// [`EnvoyBootstrapExtensionConfig::add_file_watch`] changes.
  ///
  /// * `envoy_extension_config` can be used to interact with the underlying Envoy config object.
  /// * `path` is the path that was registered via `add_file_watch` that triggered the change.
  /// * `events` is the bitmask of events that occurred ([`FILE_WATCHER_EVENT_MOVED_TO`],
  ///   [`FILE_WATCHER_EVENT_MODIFIED`]).
  fn on_file_changed(
    &self,
    _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _path: &str,
    _events: u32,
  ) {
  }

  /// This is called when an admin endpoint registered via
  /// [`EnvoyBootstrapExtensionConfig::register_admin_handler`] is requested.
  ///
  /// * `envoy_extension_config` can be used to interact with the underlying Envoy config object.
  /// * `method` is the HTTP method of the request (e.g. "GET", "POST").
  /// * `path` is the full path and query string of the request.
  /// * `body` is the request body. May be empty.
  ///
  /// Returns a tuple of (HTTP status code, response body string).
  fn on_admin_request(
    &self,
    _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _method: &str,
    _path: &str,
    _body: &[u8],
  ) -> (u32, String) {
    (404, String::new())
  }

  /// This is called when a cluster is added to or updated in the ClusterManager.
  ///
  /// This is only called if the module has opted in via
  /// [`EnvoyBootstrapExtensionConfig::enable_cluster_lifecycle`]. The callback is invoked on the
  /// main thread.
  ///
  /// * `envoy_extension_config` can be used to interact with the underlying Envoy config object.
  /// * `cluster_name` is the name of the cluster that was added or updated.
  fn on_cluster_add_or_update(
    &self,
    _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _cluster_name: &str,
  ) {
  }

  /// This is called when a cluster is removed from the ClusterManager.
  ///
  /// This is only called if the module has opted in via
  /// [`EnvoyBootstrapExtensionConfig::enable_cluster_lifecycle`]. The callback is invoked on the
  /// main thread.
  ///
  /// * `envoy_extension_config` can be used to interact with the underlying Envoy config object.
  /// * `cluster_name` is the name of the cluster that was removed.
  fn on_cluster_removal(
    &self,
    _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _cluster_name: &str,
  ) {
  }

  /// This is called when a listener is added to or updated in the ListenerManager.
  ///
  /// This is only called if the module has opted in via
  /// [`EnvoyBootstrapExtensionConfig::enable_listener_lifecycle`]. The callback is invoked on the
  /// main thread.
  ///
  /// * `envoy_extension_config` can be used to interact with the underlying Envoy config object.
  /// * `listener_name` is the name of the listener that was added or updated.
  fn on_listener_add_or_update(
    &self,
    _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _listener_name: &str,
  ) {
  }

  /// This is called when a listener is removed from the ListenerManager.
  ///
  /// This is only called if the module has opted in via
  /// [`EnvoyBootstrapExtensionConfig::enable_listener_lifecycle`]. The callback is invoked on the
  /// main thread.
  ///
  /// * `envoy_extension_config` can be used to interact with the underlying Envoy config object.
  /// * `listener_name` is the name of the listener that was removed.
  fn on_listener_removal(
    &self,
    _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _listener_name: &str,
  ) {
  }

  /// This is called each time a dynamic TLS certificate provider stores a secret, on first
  /// delivery and on every rotation. A name can be held by several providers, so this can repeat
  /// for the same name, and a rotation that a TLS context rejects can repeat on later file events
  /// or polls. The provider has stored the secret; the TLS contexts may never serve it.
  ///
  /// [`EnvoyBootstrapExtensionConfig::get_config_snapshot`] returns
  /// [`ConfigSnapshotError::NotAllowed`] during this hook, including the replay inside
  /// [`EnvoyBootstrapExtensionConfig::enable_secret_lifecycle`].
  ///
  /// This is only called if the module has opted in via
  /// [`EnvoyBootstrapExtensionConfig::enable_secret_lifecycle`]. The callback is invoked on the
  /// main thread.
  ///
  /// * `envoy_extension_config` can be used to interact with the underlying Envoy config object.
  /// * `secret_name` is the name of the secret that became active or was updated.
  fn on_secret_add_or_update(
    &self,
    _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _secret_name: &str,
  ) {
  }

  /// This is called when the last dynamic TLS certificate provider for a name that delivered a
  /// secret is destroyed, such as when the last listener or cluster that references it is removed,
  /// or when an on-demand certificate selector drops it after a delta xDS removal. A delta xDS
  /// removal alone does not trigger it while a listener or cluster still holds a provider for the
  /// name, and a name held only by a draining listener or filter chain is reported when the drain
  /// ends. Likewise a name held only by a removed cluster is reported once the connections and
  /// requests still using that cluster are done, so a long-lived stream can delay it well past the
  /// cluster's removal. The name can leave the active resource names before this is called.
  ///
  /// [`EnvoyBootstrapExtensionConfig::get_config_snapshot`] returns
  /// [`ConfigSnapshotError::NotAllowed`] during this hook.
  ///
  /// This is only called if the module has opted in via
  /// [`EnvoyBootstrapExtensionConfig::enable_secret_lifecycle`]. The callback is invoked on the
  /// main thread.
  ///
  /// * `envoy_extension_config` can be used to interact with the underlying Envoy config object.
  /// * `secret_name` is the name of the secret that was removed.
  fn on_secret_removal(
    &self,
    _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _secret_name: &str,
  ) {
  }

  /// Reports gRPC xDS outcomes on the main thread. Must not block.
  ///
  /// Accepted follows successful response processing, before ACK; resources may still be warming.
  /// Rejected precedes NACK and may follow partial application.
  /// Unsubscribed is posted once no watch on the stream still names the resource. It can arrive
  /// after later outcomes, such as the CDS Accepted that removed a cluster. Disabling notifications
  /// discards pending unsubscriptions, even if re-enabled before delivery.
  ///
  /// [`EnvoyBootstrapExtensionConfig::get_config_snapshot`] returns
  /// [`ConfigSnapshotError::NotAllowed`] during Accepted and Rejected. Use
  /// [`EnvoyBootstrapExtensionConfig::new_scheduler`] to defer it. Collection can succeed during
  /// the posted Unsubscribed callback.
  ///
  /// Resource payloads are not included. Update metadata is borrowed for this call.
  fn on_xds_update(
    &self,
    _envoy: &mut dyn EnvoyBootstrapExtensionConfig,
    _type_url: &str,
    _update: XdsUpdate<'_>,
  ) {
  }

  /// This is called on every worker thread for an event posted with
  /// [`EnvoyBootstrapExtensionConfig::run_on_all_workers`]. The worker threads call it
  /// concurrently.
  ///
  /// Only update metrics or commit events to a scheduler here, and return quickly.
  ///
  /// * `envoy_extension_config` can be used to update metrics.
  /// * `event_id` is the ID passed to [`EnvoyBootstrapExtensionConfig::run_on_all_workers`].
  fn on_worker_event(
    &self,
    _envoy_extension_config: &dyn EnvoyBootstrapExtensionConfig,
    _event_id: u64,
  ) {
  }

  /// This is called on the main thread once every worker thread ran the event posted with
  /// [`EnvoyBootstrapExtensionConfig::run_on_all_workers`]. Events complete in the order they
  /// were posted, and none completes after shutdown began.
  ///
  /// * `envoy_extension_config` can be used to interact with the underlying Envoy config object.
  /// * `event_id` is the ID passed to [`EnvoyBootstrapExtensionConfig::run_on_all_workers`].
  fn on_run_on_all_workers_done(
    &self,
    _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _event_id: u64,
  ) {
  }

  /// This is called on the main thread with the outcome of a write accepted by
  /// [`EnvoyBootstrapExtensionConfig::cluster_writer_add_or_update`]. Envoy calls it at most once
  /// per update ID, never from inside a call into Envoy, and not after shutdown began. It is called
  /// exactly once unless shutdown began first, the cluster never finishes warming, or Envoy never
  /// finishes initializing its clusters. To end a write that stays warming, write the cluster again
  /// or remove it. Outcomes can arrive out of update ID order.
  ///
  /// * `envoy_extension_config` can be used to interact with the underlying Envoy config object.
  /// * `update_id` is the ID returned by the write.
  /// * `cluster_name` is the name of the cluster.
  /// * `status` is the outcome of the write.
  /// * `error_details` describes the problem when the status is `Failed` or `OwnershipLost`, and is
  ///   empty otherwise.
  fn on_cluster_writer_update_done(
    &self,
    _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _update_id: u64,
    _cluster_name: &str,
    _status: abi::envoy_dynamic_module_type_bootstrap_cluster_writer_update_status,
    _error_details: &str,
  ) {
  }

  /// This is called on the main thread with the outcome of a write accepted by
  /// [`EnvoyBootstrapExtensionConfig::listener_writer_add_or_update`]. Envoy calls it at most once
  /// per update ID, never from inside a call into Envoy, and not after shutdown began. It is called
  /// exactly once unless shutdown began first, the listener never finishes warming, or the workers
  /// never start. To end a write that stays warming, write the listener again or remove it. Once
  /// Envoy stopped the listeners, only a removal ends the warming. Outcomes can arrive out of
  /// update ID order. A listener that fails to listen after it warmed fails its write. If the write
  /// added addresses in place, the workers keep serving the previous version. Otherwise Envoy
  /// removes the listener and its previous version, and the extension no longer owns it. The error
  /// details say which of the two happened. When Envoy fails to create the listener of a write, it
  /// logs the error at most once every 10 seconds, and the extension keeps owning the listener if
  /// it exists.
  ///
  /// * `envoy_extension_config` can be used to interact with the underlying Envoy config object.
  /// * `update_id` is the ID returned by the write.
  /// * `listener_name` is the name of the listener.
  /// * `status` is the outcome of the write. `Active` means that the listener finished warming with
  ///   this configuration or an identical one and that Envoy posted it to the workers. `Superseded`
  ///   and `Removed` mean that a later write or a removal ended this write before it became active.
  ///   `Failed` means that the listener failed to listen, or that Envoy rejected the write because
  ///   the listener failed to parse or validate, its name differs from `listener_name`, it is an
  ///   API listener, a listener with this name exists that this extension does not own, Envoy
  ///   failed to create it, or Envoy stopped the listeners of its traffic direction and the write
  ///   changes it. After a rejected write the workers keep serving the previous configuration, if
  ///   any. `OwnershipLost` means that another component removed or replaced the listener before
  ///   this write became active, so the extension no longer owns it.
  /// * `error_details` describes the problem when the status is `Failed` or `OwnershipLost`, and is
  ///   empty otherwise.
  fn on_listener_writer_update_done(
    &self,
    _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _update_id: u64,
    _listener_name: &str,
    _status: abi::envoy_dynamic_module_type_bootstrap_listener_writer_update_status,
    _error_details: &str,
  ) {
  }

  /// This is called on the main thread with the outcome of a write accepted by
  /// [`EnvoyBootstrapExtensionConfig::filter_chain_config_writer_add_or_update`]. Envoy calls it at
  /// most once per update ID, never from inside a call into Envoy, and not after shutdown began. It
  /// is called exactly once unless shutdown began first, the filter chain never finishes warming,
  /// or Envoy never finishes initializing its clusters. To end a write that stays warming, write
  /// the filter chain again or remove it. Outcomes can arrive out of update ID order. When Envoy
  /// fails to build the filter chain of a write, it logs the error at most once every 10 seconds,
  /// and the extension keeps owning the filter chain if it exists.
  ///
  /// * `envoy_extension_config` can be used to interact with the underlying Envoy config object.
  /// * `update_id` is the ID returned by the write.
  /// * `filter_chain_name` is the name of the filter chain.
  /// * `status` is the outcome of the write. `Active` means that the filter chain finished warming
  ///   with this configuration or an identical one and that Envoy posted it to the workers.
  ///   `Superseded` and `Removed` mean that a later write or a removal ended this write before it
  ///   became active. `Failed` means that Envoy rejected the write because the filter chain failed
  ///   to parse or validate, its name differs from `filter_chain_name`, a listener requests the
  ///   name through FCDS, or Envoy failed to build it. The listeners then keep using the previous
  ///   configuration, if any.
  /// * `error_details` describes the problem when the status is `Failed`, and is empty otherwise.
  fn on_filter_chain_config_writer_update_done(
    &self,
    _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _update_id: u64,
    _filter_chain_name: &str,
    _status: abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_status,
    _error_details: &str,
  ) {
  }
}

/// A completion callback that must be invoked exactly once to signal that an asynchronous
/// operation has finished. Envoy will wait for this callback before proceeding.
///
/// The callback is invoked by calling [`CompletionCallback::done`].
pub struct CompletionCallback {
  callback: abi::envoy_dynamic_module_type_event_cb,
  context: *mut std::os::raw::c_void,
}

// Safety: The completion callback is provided by Envoy and is safe to send across threads.
unsafe impl Send for CompletionCallback {}
// Safety: The completion callback function pointer is thread-safe when invoked exactly once.
unsafe impl Sync for CompletionCallback {}

impl CompletionCallback {
  pub(crate) fn new(
    callback: abi::envoy_dynamic_module_type_event_cb,
    context: *mut std::os::raw::c_void,
  ) -> Self {
    Self { callback, context }
  }

  /// Signal that the asynchronous operation is complete. This must be called exactly once.
  pub fn done(self) {
    unsafe {
      if let Some(cb) = self.callback {
        cb(self.context);
      }
    }
    // Prevent Drop from running since we've consumed the callback.
    std::mem::forget(self);
  }
}

impl Drop for CompletionCallback {
  fn drop(&mut self) {
    // If the callback is dropped without being called, invoke it to prevent Envoy from hanging.
    unsafe {
      if let Some(cb) = self.callback {
        cb(self.context);
      }
    }
  }
}

/// BootstrapExtension is the module-side bootstrap extension.
///
/// This trait must be implemented by the module to handle bootstrap extension lifecycle events.
///
/// All the event hooks are called on the main thread unless otherwise noted.
pub trait BootstrapExtension: Send + Sync {
  /// Called when the server is initialized.
  ///
  /// This is called on the main thread after the ServerFactoryContext is fully initialized.
  /// This is where you can perform initialization tasks like fetching configuration from
  /// external services, initializing global state, or registering singleton resources.
  fn on_server_initialized(&mut self, _envoy_extension: &mut dyn EnvoyBootstrapExtension) {}

  /// Called once on the main thread after Envoy creates its workers and before it starts their
  /// threads. To run code on every worker thread, call
  /// [`EnvoyBootstrapExtensionConfig::run_on_all_workers`] after the server is initialized.
  fn on_worker_thread_initialized(&mut self, _envoy_extension: &mut dyn EnvoyBootstrapExtension) {}

  /// Called when the value of a runtime key watched via
  /// [`EnvoyBootstrapExtension::enable_runtime_update`] changes. When several watched keys change
  /// in the same runtime snapshot, this is called for each of them in lexicographic order of the
  /// keys. The runtime getters such as [`crate::get_runtime_bool`] already return the new value on
  /// the main thread when this is called.
  ///
  /// * `envoy_extension` can be used to interact with the underlying Envoy extension object.
  /// * `key` is the watched runtime key whose value changed.
  /// * `value` is the new value of the key, typed the way the runtime getters read it, or `None`
  ///   when the key became unset. A value that is none of a boolean, a number or a non-empty string
  ///   counts as unset. See [`RuntimeValue`]. When a runtime guard becomes unset, the guard returns
  ///   to its value before any layer set it, normally its compiled default, while
  ///   [`crate::get_runtime_bool`] returns the default given by the caller.
  fn on_runtime_update(
    &mut self,
    _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    _key: &str,
    _value: Option<RuntimeValue>,
  ) {
  }

  /// Called when Envoy begins draining.
  ///
  /// This is called on the main thread before workers are stopped. The module can still make HTTP
  /// callouts and use timers during drain. This is the appropriate place to close persistent
  /// connections, stop background tasks, or de-register from service discovery.
  fn on_drain_started(&mut self, _envoy_extension: &mut dyn EnvoyBootstrapExtension) {}

  /// Called when Envoy is about to exit.
  ///
  /// This is called on the main thread during the ShutdownExit lifecycle stage. The module MUST
  /// signal completion by calling [`CompletionCallback::done`] when it has finished cleanup. Envoy
  /// will wait for the callback before terminating.
  ///
  /// If the [`CompletionCallback`] is dropped without calling `done`, it will automatically signal
  /// completion to prevent Envoy from hanging.
  ///
  /// Shutdown has begun when Envoy calls this, so
  /// [`EnvoyBootstrapExtensionConfig::run_on_all_workers`] and the writer enable calls return
  /// false, the other cluster, listener and filter chain config writer calls return `NotAllowed`,
  /// and Envoy drops the done hooks of pending worker events and the pending writer outcomes. A
  /// worker can still run the worker event hook of an event posted before shutdown began, until the
  /// workers stop.
  fn on_shutdown(
    &mut self,
    _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    completion: CompletionCallback,
  ) {
    completion.done();
  }
}

/// This represents a thread-safe object that can be used to schedule a generic event to the
/// Envoy bootstrap extension config on the main thread.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyBootstrapExtensionConfigScheduler: Send + Sync {
  /// Commit the scheduled event to the main thread.
  fn commit(&self, event_id: u64);
}

struct EnvoyBootstrapExtensionConfigSchedulerImpl {
  raw_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_scheduler_module_ptr,
}

unsafe impl Send for EnvoyBootstrapExtensionConfigSchedulerImpl {}
unsafe impl Sync for EnvoyBootstrapExtensionConfigSchedulerImpl {}

impl Drop for EnvoyBootstrapExtensionConfigSchedulerImpl {
  fn drop(&mut self) {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_delete(self.raw_ptr);
    }
  }
}

impl EnvoyBootstrapExtensionConfigScheduler for EnvoyBootstrapExtensionConfigSchedulerImpl {
  fn commit(&self, event_id: u64) {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_commit(
        self.raw_ptr,
        event_id,
      );
    }
  }
}

impl EnvoyBootstrapExtensionConfigScheduler for Box<dyn EnvoyBootstrapExtensionConfigScheduler> {
  fn commit(&self, event_id: u64) {
    (**self).commit(event_id);
  }
}

/// A timer handle for bootstrap extensions on the main thread event loop.
///
/// The timer is created via [`EnvoyBootstrapExtensionConfig::new_timer`] and fires by calling
/// [`BootstrapExtensionConfig::on_timer_fired`]. All methods must be called on the main thread,
/// including dropping the owning handle, since the underlying Envoy timer deregisters from the
/// main thread dispatcher when destroyed.
///
/// The owning handle (returned by `new_timer`) will automatically destroy the underlying Envoy
/// timer when dropped. If the handle is stored in a context that may be dropped off the main
/// thread (for example, a future spawned onto a worker pool), the module is responsible for
/// ensuring the drop happens on the main thread, typically by posting the drop through an
/// [`EnvoyBootstrapExtensionConfigScheduler`].
///
/// Each timer has a unique [`id`](EnvoyBootstrapExtensionTimer::id) that is stable for its
/// lifetime. This allows modules with multiple timers to identify which timer fired in the
/// [`BootstrapExtensionConfig::on_timer_fired`] callback by comparing the id of the fired timer
/// reference against the ids of their stored timer handles.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyBootstrapExtensionTimer: Send + Sync {
  /// Returns a unique opaque identifier for this timer. The identifier is stable for the
  /// lifetime of the timer and can be used to distinguish between multiple timers in the
  /// [`BootstrapExtensionConfig::on_timer_fired`] callback.
  fn id(&self) -> usize;

  /// Enable the timer with the given delay. If the timer is already enabled, it is reset.
  fn enable(&self, delay: std::time::Duration);

  /// Disable the timer without destroying it. The timer can be re-enabled later.
  fn disable(&self);

  /// Check whether the timer is currently armed.
  fn enabled(&self) -> bool;
}

/// Owning implementation of [`EnvoyBootstrapExtensionTimer`]. Calls `timer_delete` on drop.
struct EnvoyBootstrapExtensionTimerImpl {
  raw_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_timer_module_ptr,
}

unsafe impl Send for EnvoyBootstrapExtensionTimerImpl {}
unsafe impl Sync for EnvoyBootstrapExtensionTimerImpl {}

impl Drop for EnvoyBootstrapExtensionTimerImpl {
  fn drop(&mut self) {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_timer_delete(self.raw_ptr);
    }
  }
}

impl EnvoyBootstrapExtensionTimer for EnvoyBootstrapExtensionTimerImpl {
  fn id(&self) -> usize {
    self.raw_ptr as usize
  }

  fn enable(&self, delay: std::time::Duration) {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_timer_enable(
        self.raw_ptr,
        delay.as_millis() as u64,
      );
    }
  }

  fn disable(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_timer_disable(self.raw_ptr);
    }
  }

  fn enabled(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_bootstrap_extension_timer_enabled(self.raw_ptr) }
  }
}

/// Non-owning reference to a timer, used in the [`BootstrapExtensionConfig::on_timer_fired`]
/// callback. Does NOT call `timer_delete` on drop.
struct EnvoyBootstrapExtensionTimerRef {
  raw_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_timer_module_ptr,
}

// SAFETY: The raw pointer is only used on the main thread, matching Envoy's threading model.
unsafe impl Send for EnvoyBootstrapExtensionTimerRef {}
unsafe impl Sync for EnvoyBootstrapExtensionTimerRef {}

impl EnvoyBootstrapExtensionTimer for EnvoyBootstrapExtensionTimerRef {
  fn id(&self) -> usize {
    self.raw_ptr as usize
  }

  fn enable(&self, delay: std::time::Duration) {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_timer_enable(
        self.raw_ptr,
        delay.as_millis() as u64,
      );
    }
  }

  fn disable(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_timer_disable(self.raw_ptr);
    }
  }

  fn enabled(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_bootstrap_extension_timer_enabled(self.raw_ptr) }
  }
}

impl EnvoyBootstrapExtensionTimer for Box<dyn EnvoyBootstrapExtensionTimer> {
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

/// File watcher event: file was moved to the watched path (e.g. atomic rename).
pub const FILE_WATCHER_EVENT_MOVED_TO: u32 = 0x1;
/// File watcher event: file content was modified.
pub const FILE_WATCHER_EVENT_MODIFIED: u32 = 0x2;

// Implementation of EnvoyBootstrapExtensionConfig

pub(crate) struct EnvoyBootstrapExtensionConfigImpl {
  raw: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
}

impl EnvoyBootstrapExtensionConfigImpl {
  pub(crate) fn new(
    raw: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  ) -> Self {
    Self { raw }
  }
}

impl EnvoyBootstrapExtensionConfig for EnvoyBootstrapExtensionConfigImpl {
  fn new_scheduler(&self) -> Box<dyn EnvoyBootstrapExtensionConfigScheduler> {
    unsafe {
      let scheduler_ptr =
        abi::envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_new(self.raw);
      Box::new(EnvoyBootstrapExtensionConfigSchedulerImpl {
        raw_ptr: scheduler_ptr,
      })
    }
  }

  fn send_http_callout<'a>(
    &mut self,
    cluster_name: &'a str,
    headers: Vec<(&'a str, &'a [u8])>,
    body: Option<&'a [u8]>,
    timeout_milliseconds: u64,
  ) -> (abi::envoy_dynamic_module_type_http_callout_init_result, u64) {
    let body_ptr = body.map(|s| s.as_ptr()).unwrap_or(std::ptr::null());
    let body_length = body.map(|s| s.len()).unwrap_or(0);

    // Convert headers to module HTTP headers.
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
      abi::envoy_dynamic_module_callback_bootstrap_extension_http_callout(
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

  fn signal_init_complete(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_signal_init_complete(self.raw);
    }
  }

  fn define_counter(
    &mut self,
    name: &str,
  ) -> Result<EnvoyCounterId, envoy_dynamic_module_type_metrics_result> {
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_define_counter(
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
    &mut self,
    name: &str,
    label_names: &[&str],
  ) -> Result<EnvoyCounterVecId, envoy_dynamic_module_type_metrics_result> {
    let mut label_names = strs_to_module_buffers(label_names);
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_define_counter(
        self.raw,
        str_to_module_buffer(name),
        label_names.as_mut_ptr(),
        label_names.len(),
        &mut id,
      )
    })?;
    Ok(EnvoyCounterVecId(id))
  }

  fn define_gauge(
    &mut self,
    name: &str,
  ) -> Result<EnvoyGaugeId, envoy_dynamic_module_type_metrics_result> {
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_define_gauge(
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
    &mut self,
    name: &str,
    label_names: &[&str],
  ) -> Result<EnvoyGaugeVecId, envoy_dynamic_module_type_metrics_result> {
    let mut label_names = strs_to_module_buffers(label_names);
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_define_gauge(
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
    &mut self,
    name: &str,
  ) -> Result<EnvoyHistogramId, envoy_dynamic_module_type_metrics_result> {
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_define_histogram(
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
    &mut self,
    name: &str,
    label_names: &[&str],
  ) -> Result<EnvoyHistogramVecId, envoy_dynamic_module_type_metrics_result> {
    let mut label_names = strs_to_module_buffers(label_names);
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_define_histogram(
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
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyCounterId(id) = id;
    let res = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_increment_counter(
        self.raw,
        id,
        std::ptr::null_mut(),
        0,
        value,
      )
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn increment_counter_vec(
    &self,
    id: EnvoyCounterVecId,
    label_values: &[&str],
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyCounterVecId(id) = id;
    let mut label_values = strs_to_module_buffers(label_values);
    let res = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_increment_counter(
        self.raw,
        id,
        label_values.as_mut_ptr(),
        label_values.len(),
        value,
      )
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn set_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeId(id) = id;
    let res = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_set_gauge(
        self.raw,
        id,
        std::ptr::null_mut(),
        0,
        value,
      )
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn set_gauge_vec(
    &self,
    id: EnvoyGaugeVecId,
    label_values: &[&str],
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeVecId(id) = id;
    let mut label_values = strs_to_module_buffers(label_values);
    let res = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_set_gauge(
        self.raw,
        id,
        label_values.as_mut_ptr(),
        label_values.len(),
        value,
      )
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn increase_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeId(id) = id;
    let res = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_increment_gauge(
        self.raw,
        id,
        std::ptr::null_mut(),
        0,
        value,
      )
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn increase_gauge_vec(
    &self,
    id: EnvoyGaugeVecId,
    label_values: &[&str],
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeVecId(id) = id;
    let mut label_values = strs_to_module_buffers(label_values);
    let res = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_increment_gauge(
        self.raw,
        id,
        label_values.as_mut_ptr(),
        label_values.len(),
        value,
      )
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn decrease_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeId(id) = id;
    let res = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_decrement_gauge(
        self.raw,
        id,
        std::ptr::null_mut(),
        0,
        value,
      )
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn decrease_gauge_vec(
    &self,
    id: EnvoyGaugeVecId,
    label_values: &[&str],
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeVecId(id) = id;
    let mut label_values = strs_to_module_buffers(label_values);
    let res = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_decrement_gauge(
        self.raw,
        id,
        label_values.as_mut_ptr(),
        label_values.len(),
        value,
      )
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn record_histogram_value(
    &self,
    id: EnvoyHistogramId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyHistogramId(id) = id;
    let res = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_record_histogram_value(
        self.raw,
        id,
        std::ptr::null_mut(),
        0,
        value,
      )
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn record_histogram_value_vec(
    &self,
    id: EnvoyHistogramVecId,
    label_values: &[&str],
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyHistogramVecId(id) = id;
    let mut label_values = strs_to_module_buffers(label_values);
    let res = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_record_histogram_value(
        self.raw,
        id,
        label_values.as_mut_ptr(),
        label_values.len(),
        value,
      )
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn new_timer(&self) -> Box<dyn EnvoyBootstrapExtensionTimer> {
    unsafe {
      let timer_ptr = abi::envoy_dynamic_module_callback_bootstrap_extension_timer_new(self.raw);
      Box::new(EnvoyBootstrapExtensionTimerImpl { raw_ptr: timer_ptr })
    }
  }

  fn add_file_watch(&self, path: &str, events: u32) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_file_watcher_add_watch(
        self.raw,
        str_to_module_buffer(path),
        events,
      )
    }
  }

  fn register_admin_handler(
    &self,
    path_prefix: &str,
    help_text: &str,
    removable: bool,
    mutates_server_state: bool,
  ) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_register_admin_handler(
        self.raw,
        str_to_module_buffer(path_prefix),
        str_to_module_buffer(help_text),
        removable,
        mutates_server_state,
      )
    }
  }

  fn remove_admin_handler(&self, path_prefix: &str) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_remove_admin_handler(
        self.raw,
        str_to_module_buffer(path_prefix),
      )
    }
  }

  fn enable_cluster_lifecycle(&self) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_lifecycle(self.raw)
    }
  }

  fn subscribe_ecds<'a>(&self, source: EcdsSubscription<'a>) -> bool {
    let EcdsSubscription { name, source_json } = source;
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_subscribe_ecds(
        self.raw,
        str_to_module_buffer(name),
        str_to_module_buffer(source_json),
      )
    }
  }

  fn get_config_snapshot(
    &self,
    providers: &[ConfigSnapshotProvider<'_>],
    name_regex: Option<&str>,
  ) -> Result<Box<dyn EnvoyBootstrapExtensionConfigSnapshot>, ConfigSnapshotError> {
    let providers: smallvec::SmallVec<[_; 4]> = providers
      .iter()
      .map(|provider| str_to_module_buffer(provider.as_str()))
      .collect();
    let mut raw = std::ptr::null_mut();
    let result = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
        self.raw,
        providers.as_ptr(),
        providers.len(),
        name_regex.map(str_to_module_buffer).unwrap_or(
          abi::envoy_dynamic_module_type_module_buffer {
            ptr: std::ptr::null(),
            length: 0,
          },
        ),
        &mut raw,
      )
    };
    match result {
      ConfigSnapshotResult::Success => {},
      ConfigSnapshotResult::NotAllowed => return Err(ConfigSnapshotError::NotAllowed),
      ConfigSnapshotResult::InvalidRegex => return Err(ConfigSnapshotError::InvalidRegex),
      ConfigSnapshotResult::Unavailable => return Err(ConfigSnapshotError::Unavailable),
      ConfigSnapshotResult::CollectionFailed => return Err(ConfigSnapshotError::CollectionFailed),
    }
    let raw = NonNull::new(raw).ok_or(ConfigSnapshotError::CollectionFailed)?;
    Ok(Box::new(EnvoyBootstrapExtensionConfigSnapshotImpl { raw }))
  }

  fn enable_listener_lifecycle(&self) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_enable_listener_lifecycle(self.raw)
    }
  }

  fn enable_secret_lifecycle(&self) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_enable_secret_lifecycle(self.raw)
    }
  }

  fn set_xds_notifications(&self, enabled: bool) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_set_xds_notifications(
        self.raw, enabled,
      )
    }
  }

  fn active_resource_names(&self, kind: ActiveResourceKind) -> Vec<String> {
    extern "C" fn name_trampoline(
      name: abi::envoy_dynamic_module_type_envoy_buffer,
      user_data: *mut std::ffi::c_void,
    ) {
      let names = unsafe { &mut *(user_data as *mut Vec<String>) };
      let name_slice =
        unsafe { crate::ffi_helpers::slice_from_raw_or_empty(name.ptr as *const u8, name.length) };
      names.push(std::str::from_utf8(name_slice).unwrap_or("").to_owned());
    }

    let abi_kind = match kind {
      ActiveResourceKind::FilterChain => {
        abi::envoy_dynamic_module_type_bootstrap_active_resource_kind::FilterChain
      },
      ActiveResourceKind::Cluster => {
        abi::envoy_dynamic_module_type_bootstrap_active_resource_kind::Cluster
      },
      ActiveResourceKind::TransportSocketMatch => {
        abi::envoy_dynamic_module_type_bootstrap_active_resource_kind::TransportSocketMatch
      },
      ActiveResourceKind::Secret => {
        abi::envoy_dynamic_module_type_bootstrap_active_resource_kind::Secret
      },
    };

    let mut names: Vec<String> = Vec::new();
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_get_active_resource_names(
        self.raw,
        abi_kind,
        Some(name_trampoline),
        &mut names as *mut _ as *mut std::ffi::c_void,
      );
    }
    names
  }

  fn run_on_all_workers(&self, event_id: u64) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_run_on_all_workers(self.raw, event_id)
    }
  }

  fn enable_cluster_writer(&self) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_writer(self.raw)
    }
  }

  fn cluster_writer_add_or_update(
    &self,
    cluster_name: &str,
    cluster: &[u8],
    version_info: &str,
  ) -> (
    abi::envoy_dynamic_module_type_bootstrap_cluster_writer_update_result,
    u64,
  ) {
    let mut update_id: u64 = 0;
    let result = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_add_or_update(
        self.raw,
        str_to_module_buffer(cluster_name),
        bytes_to_module_buffer(cluster),
        str_to_module_buffer(version_info),
        &mut update_id,
      )
    };
    (result, update_id)
  }

  fn cluster_writer_remove(
    &self,
    cluster_name: &str,
  ) -> abi::envoy_dynamic_module_type_bootstrap_cluster_writer_removal_result {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_remove(
        self.raw,
        str_to_module_buffer(cluster_name),
      )
    }
  }

  fn enable_listener_writer(&self) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_enable_listener_writer(self.raw)
    }
  }

  fn listener_writer_add_or_update(
    &self,
    listener_name: &str,
    listener: &[u8],
    version_info: &str,
  ) -> (
    abi::envoy_dynamic_module_type_bootstrap_listener_writer_update_result,
    u64,
  ) {
    let mut update_id: u64 = 0;
    let result = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_listener_writer_add_or_update(
        self.raw,
        str_to_module_buffer(listener_name),
        bytes_to_module_buffer(listener),
        str_to_module_buffer(version_info),
        &mut update_id,
      )
    };
    (result, update_id)
  }

  fn listener_writer_remove(
    &self,
    listener_name: &str,
  ) -> abi::envoy_dynamic_module_type_bootstrap_listener_writer_removal_result {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_listener_writer_remove(
        self.raw,
        str_to_module_buffer(listener_name),
      )
    }
  }

  fn enable_filter_chain_config_writer(&self) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_enable_filter_chain_config_writer(
        self.raw,
      )
    }
  }

  fn filter_chain_config_writer_add_or_update(
    &self,
    filter_chain_name: &str,
    filter_chain: &[u8],
  ) -> (
    abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_result,
    u64,
  ) {
    let mut update_id: u64 = 0;
    let result = unsafe {
      envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_add_or_update(
        self.raw,
        str_to_module_buffer(filter_chain_name),
        bytes_to_module_buffer(filter_chain),
        &mut update_id,
      )
    };
    (result, update_id)
  }

  fn filter_chain_config_writer_remove(
    &self,
    filter_chain_name: &str,
  ) -> abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_removal_result {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_remove(
        self.raw,
        str_to_module_buffer(filter_chain_name),
      )
    }
  }
}

// Implementation of EnvoyBootstrapExtension

pub(crate) struct EnvoyBootstrapExtensionImpl {
  raw: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
}

impl EnvoyBootstrapExtensionImpl {
  pub(crate) fn new(raw: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr) -> Self {
    Self { raw }
  }
}

impl EnvoyBootstrapExtension for EnvoyBootstrapExtensionImpl {
  fn get_counter_value(&self, name: &str) -> Option<u64> {
    let mut value: u64 = 0;
    let found = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_get_counter_value(
        self.raw,
        str_to_module_buffer(name),
        &mut value,
      )
    };
    if found {
      Some(value)
    } else {
      None
    }
  }

  fn get_gauge_value(&self, name: &str) -> Option<u64> {
    let mut value: u64 = 0;
    let found = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_get_gauge_value(
        self.raw,
        str_to_module_buffer(name),
        &mut value,
      )
    };
    if found {
      Some(value)
    } else {
      None
    }
  }

  fn get_histogram_summary(&self, name: &str) -> Option<(u64, f64)> {
    let mut sample_count: u64 = 0;
    let mut sample_sum: f64 = 0.0;
    let found = unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_get_histogram_summary(
        self.raw,
        str_to_module_buffer(name),
        &mut sample_count,
        &mut sample_sum,
      )
    };
    if found {
      Some((sample_count, sample_sum))
    } else {
      None
    }
  }

  fn iterate_counters(&self, callback: &mut dyn FnMut(&str, u64) -> bool) {
    // We use a wrapper struct to pass the closure through the C callback.
    struct CallbackWrapper<'a> {
      callback: &'a mut dyn FnMut(&str, u64) -> bool,
      stopped: bool,
    }

    extern "C" fn counter_iterator_trampoline(
      name: abi::envoy_dynamic_module_type_envoy_buffer,
      value: u64,
      user_data: *mut std::ffi::c_void,
    ) -> abi::envoy_dynamic_module_type_stats_iteration_action {
      let wrapper = unsafe { &mut *(user_data as *mut CallbackWrapper) };
      if wrapper.stopped {
        return abi::envoy_dynamic_module_type_stats_iteration_action::Stop;
      }
      let name_slice =
        unsafe { crate::ffi_helpers::slice_from_raw_or_empty(name.ptr as *const u8, name.length) };
      let name_str = std::str::from_utf8(name_slice).unwrap_or("");
      // Catch panics so a panicking visitor never unwinds across the C boundary and aborts Envoy.
      match catch_unwind(AssertUnwindSafe(|| (wrapper.callback)(name_str, value))) {
        Ok(true) => abi::envoy_dynamic_module_type_stats_iteration_action::Continue,
        Ok(false) => {
          wrapper.stopped = true;
          abi::envoy_dynamic_module_type_stats_iteration_action::Stop
        },
        Err(panic) => {
          crate::log_ffi_panic("bootstrap_extension_iterate_counters", panic);
          wrapper.stopped = true;
          abi::envoy_dynamic_module_type_stats_iteration_action::Stop
        },
      }
    }

    let mut wrapper = CallbackWrapper {
      callback,
      stopped: false,
    };
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_iterate_counters(
        self.raw,
        Some(counter_iterator_trampoline),
        &mut wrapper as *mut _ as *mut std::ffi::c_void,
      );
    }
  }

  fn iterate_gauges(&self, callback: &mut dyn FnMut(&str, u64) -> bool) {
    // We use a wrapper struct to pass the closure through the C callback.
    struct CallbackWrapper<'a> {
      callback: &'a mut dyn FnMut(&str, u64) -> bool,
      stopped: bool,
    }

    extern "C" fn gauge_iterator_trampoline(
      name: abi::envoy_dynamic_module_type_envoy_buffer,
      value: u64,
      user_data: *mut std::ffi::c_void,
    ) -> abi::envoy_dynamic_module_type_stats_iteration_action {
      let wrapper = unsafe { &mut *(user_data as *mut CallbackWrapper) };
      if wrapper.stopped {
        return abi::envoy_dynamic_module_type_stats_iteration_action::Stop;
      }
      let name_slice =
        unsafe { crate::ffi_helpers::slice_from_raw_or_empty(name.ptr as *const u8, name.length) };
      let name_str = std::str::from_utf8(name_slice).unwrap_or("");
      // Catch panics so a panicking visitor never unwinds across the C boundary and aborts Envoy.
      match catch_unwind(AssertUnwindSafe(|| (wrapper.callback)(name_str, value))) {
        Ok(true) => abi::envoy_dynamic_module_type_stats_iteration_action::Continue,
        Ok(false) => {
          wrapper.stopped = true;
          abi::envoy_dynamic_module_type_stats_iteration_action::Stop
        },
        Err(panic) => {
          crate::log_ffi_panic("bootstrap_extension_iterate_gauges", panic);
          wrapper.stopped = true;
          abi::envoy_dynamic_module_type_stats_iteration_action::Stop
        },
      }
    }

    let mut wrapper = CallbackWrapper {
      callback,
      stopped: false,
    };
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_iterate_gauges(
        self.raw,
        Some(gauge_iterator_trampoline),
        &mut wrapper as *mut _ as *mut std::ffi::c_void,
      );
    }
  }

  fn enable_runtime_update(&self, key: &str) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_bootstrap_extension_enable_runtime_update(
        self.raw,
        str_to_module_buffer(key),
      )
    }
  }
}

// Bootstrap Extension Event Hook Implementations

ffi_export! {
  fn envoy_dynamic_module_on_bootstrap_extension_config_new(
    envoy_extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    name: abi::envoy_dynamic_module_type_envoy_buffer,
    config: abi::envoy_dynamic_module_type_envoy_buffer,
  ) -> abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr {
    let mut envoy_extension_config =
      EnvoyBootstrapExtensionConfigImpl::new(envoy_extension_config_ptr);
    let name_str =
      unsafe { crate::ffi_helpers::str_lossy_from_raw(name.ptr as *const u8, name.length) };
    let config_slice = unsafe {
      crate::ffi_helpers::slice_from_raw_or_empty(config.ptr as *const u8, config.length)
    };
    init_bootstrap_extension_config(
      &mut envoy_extension_config,
      name_str.as_ref(),
      config_slice,
      NEW_BOOTSTRAP_EXTENSION_CONFIG_FUNCTION
        .get()
        .expect("NEW_BOOTSTRAP_EXTENSION_CONFIG_FUNCTION must be set"),
    )
  }
  on_panic = std::ptr::null()
}

pub(crate) fn init_bootstrap_extension_config(
  envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
  name: &str,
  config: &[u8],
  new_extension_config_fn: &NewBootstrapExtensionConfigFunction,
) -> abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr {
  let extension_config = new_extension_config_fn(envoy_extension_config, name, config);
  match extension_config {
    Some(config) => wrap_into_c_void_ptr!(config),
    None => std::ptr::null(),
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_bootstrap_extension_config_destroy(
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
  ) {
    drop_wrapped_c_void_ptr!(extension_config_ptr, BootstrapExtensionConfig);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_bootstrap_extension_new(
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    envoy_extension_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
  ) -> abi::envoy_dynamic_module_type_bootstrap_extension_module_ptr {
    let mut envoy_extension = EnvoyBootstrapExtensionImpl::new(envoy_extension_ptr);
    let extension_config = {
      let raw = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
      &**raw
    };
    envoy_dynamic_module_on_bootstrap_extension_new_impl(&mut envoy_extension, extension_config)
  }
  on_panic = std::ptr::null()
}

pub(crate) fn envoy_dynamic_module_on_bootstrap_extension_new_impl(
  envoy_extension: &mut EnvoyBootstrapExtensionImpl,
  extension_config: &dyn BootstrapExtensionConfig,
) -> abi::envoy_dynamic_module_type_bootstrap_extension_module_ptr {
  let extension = extension_config.new_bootstrap_extension(envoy_extension);
  wrap_into_c_void_ptr!(extension)
}

ffi_export! {
  fn envoy_dynamic_module_on_bootstrap_extension_server_initialized(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
    extension_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_module_ptr,
  ) {
    let extension = extension_ptr as *mut Box<dyn BootstrapExtension>;
    let extension = unsafe { &mut *extension };
    extension.on_server_initialized(&mut EnvoyBootstrapExtensionImpl::new(envoy_ptr));
  }
}

ffi_export! {
  fn envoy_dynamic_module_on_bootstrap_extension_worker_thread_initialized(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
    extension_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_module_ptr,
  ) {
    let extension = extension_ptr as *mut Box<dyn BootstrapExtension>;
    let extension = unsafe { &mut *extension };
    extension.on_worker_thread_initialized(&mut EnvoyBootstrapExtensionImpl::new(envoy_ptr));
  }
}

ffi_export! {
  fn envoy_dynamic_module_on_bootstrap_extension_drain_started(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
    extension_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_module_ptr,
  ) {
    let extension = extension_ptr as *mut Box<dyn BootstrapExtension>;
    let extension = unsafe { &mut *extension };
    extension.on_drain_started(&mut EnvoyBootstrapExtensionImpl::new(envoy_ptr));
  }
}

ffi_export! {
  fn envoy_dynamic_module_on_bootstrap_extension_shutdown(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
    extension_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_module_ptr,
    completion_callback: abi::envoy_dynamic_module_type_event_cb,
    completion_context: *mut std::os::raw::c_void,
  ) {
    let extension = extension_ptr as *mut Box<dyn BootstrapExtension>;
    let extension = unsafe { &mut *extension };
    let completion = CompletionCallback::new(completion_callback, completion_context);
    extension.on_shutdown(&mut EnvoyBootstrapExtensionImpl::new(envoy_ptr), completion);
  }
}

ffi_export! {
  fn envoy_dynamic_module_on_bootstrap_extension_destroy(
    extension_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_module_ptr,
  ) {
    let _ = unsafe { Box::from_raw(extension_ptr as *mut Box<dyn BootstrapExtension>) };
  }
}

ffi_export! {
  fn envoy_dynamic_module_on_bootstrap_extension_config_scheduled(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    event_id: u64,
  ) {
    let extension_config = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
    let extension_config = unsafe { &**extension_config };
    extension_config.on_scheduled(
      &mut EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr),
      event_id,
    );
  }
}

ffi_export! {
  /// Event hook called by Envoy when an HTTP callout initiated by a bootstrap extension completes.
  ///
  /// # Safety
  /// This function is unsafe because it dereferences raw pointers passed from Envoy. The caller
  /// must ensure that all pointers are valid and that the memory they point to remains valid for
  /// the duration of the function call.
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_bootstrap_extension_http_callout_done(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    callout_id: u64,
    result: abi::envoy_dynamic_module_type_http_callout_result,
    headers: *const abi::envoy_dynamic_module_type_envoy_http_header,
    headers_size: usize,
    body_chunks: *const abi::envoy_dynamic_module_type_envoy_buffer,
    body_chunks_size: usize,
  ) {
    let extension_config = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
    let extension_config = unsafe { &**extension_config };

    let headers = if headers_size > 0 {
      Some(unsafe {
        crate::ffi_helpers::slice_from_raw_or_empty(
          headers as *const (EnvoyBuffer, EnvoyBuffer),
          headers_size,
        )
      })
    } else {
      None
    };
    let body = if body_chunks_size > 0 {
      Some(unsafe {
        crate::ffi_helpers::slice_from_raw_or_empty(
          body_chunks as *const EnvoyBuffer,
          body_chunks_size,
        )
      })
    } else {
      None
    };

    extension_config.on_http_callout_done(
      &mut EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr),
      callout_id,
      result,
      headers,
      body,
    );
  }
}

ffi_export! {
  /// Event hook called by Envoy when a timer created by a bootstrap extension fires.
  fn envoy_dynamic_module_on_bootstrap_extension_timer_fired(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    timer_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_timer_module_ptr,
  ) {
    let extension_config = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
    let extension_config = unsafe { &**extension_config };

    // Create a non-owning reference to the timer so the module can re-enable it.
    let timer_ref = EnvoyBootstrapExtensionTimerRef { raw_ptr: timer_ptr };

    extension_config.on_timer_fired(
      &mut EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr),
      &timer_ref,
    );
  }
}

ffi_export! {
  /// Event hook called by Envoy when a watched file changes for a bootstrap extension.
  fn envoy_dynamic_module_on_bootstrap_extension_file_changed(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    path: abi::envoy_dynamic_module_type_envoy_buffer,
    events: u32,
  ) {
    let extension_config = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
    let extension_config = unsafe { &**extension_config };

    let path_str =
      unsafe { crate::ffi_helpers::str_lossy_from_raw(path.ptr as *const u8, path.length) };

    extension_config.on_file_changed(
      &mut EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr),
      path_str.as_ref(),
      events,
    );
  }
}

ffi_export! {
  /// Event hook called by Envoy when an admin endpoint registered by a bootstrap extension is
  /// requested.
  ///
  /// # Safety
  /// This function is unsafe because it dereferences raw pointers passed from Envoy. The caller
  /// must ensure that all pointers are valid and that the memory they point to remains valid for
  /// the duration of the function call.
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_bootstrap_extension_admin_request(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    method: abi::envoy_dynamic_module_type_envoy_buffer,
    path: abi::envoy_dynamic_module_type_envoy_buffer,
    body: abi::envoy_dynamic_module_type_envoy_buffer,
  ) -> u32 {
    let extension_config = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
    let extension_config = unsafe { &**extension_config };

    let method_str =
      unsafe { crate::ffi_helpers::str_lossy_from_raw(method.ptr as *const u8, method.length) };
    let path_str =
      unsafe { crate::ffi_helpers::str_lossy_from_raw(path.ptr as *const u8, path.length) };
    let body_slice =
      unsafe { crate::ffi_helpers::slice_from_raw_or_empty(body.ptr as *const u8, body.length) };

    let (status_code, response_str) = extension_config.on_admin_request(
      &mut EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr),
      method_str.as_ref(),
      path_str.as_ref(),
      body_slice,
    );

    // Pass the response body to Envoy via the callback. Envoy copies the buffer immediately,
    // so the string only needs to live until the call returns.
    if !response_str.is_empty() {
      let response_buf = abi::envoy_dynamic_module_type_module_buffer {
        ptr: response_str.as_ptr() as *const _,
        length: response_str.len(),
      };
      abi::envoy_dynamic_module_callback_bootstrap_extension_admin_set_response(
        envoy_ptr,
        response_buf,
      );
    }

    status_code
  }
  // Fail-closed: 500 Internal Server Error.
  on_panic = 500
}

ffi_export! {
  /// Event hook called by Envoy when a cluster is added to or updated in the ClusterManager.
  ///
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_bootstrap_extension_cluster_add_or_update(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    cluster_name: abi::envoy_dynamic_module_type_envoy_buffer,
  ) {
    let extension_config = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
    let extension_config = unsafe { &**extension_config };

    let cluster_name_str = unsafe {
      crate::ffi_helpers::str_lossy_from_raw(cluster_name.ptr as *const u8, cluster_name.length)
    };

    extension_config.on_cluster_add_or_update(
      &mut EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr),
      cluster_name_str.as_ref(),
    );
  }
}

ffi_export! {
  /// Event hook called by Envoy when an ECDS configuration is updated or removed.
  ///
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_bootstrap_extension_ecds_update(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    name: abi::envoy_dynamic_module_type_envoy_buffer,
    version: abi::envoy_dynamic_module_type_envoy_buffer,
    type_url: abi::envoy_dynamic_module_type_envoy_buffer,
    encoding: EcdsConfigEncoding,
    has_config: bool,
    config: abi::envoy_dynamic_module_type_envoy_buffer,
  ) -> bool {
    let module = unsafe { &**(config_ptr as *const *const dyn BootstrapExtensionConfig) };
    let text = |buffer: abi::envoy_dynamic_module_type_envoy_buffer| {
      let bytes = unsafe {
        crate::ffi_helpers::slice_from_raw_or_empty(buffer.ptr.cast::<u8>(), buffer.length)
      };
      std::str::from_utf8(bytes)
    };
    let Ok(name) = text(name) else {
      return false;
    };
    let update = if has_config {
      let (Ok(version), Ok(type_url)) = (text(version), text(type_url)) else {
        return false;
      };
      let config = unsafe {
        crate::ffi_helpers::slice_from_raw_or_empty(config.ptr.cast::<u8>(), config.length)
      };
      EcdsUpdate::Config { name, version, type_url, encoding, config }
    } else {
      EcdsUpdate::Removed { name }
    };
    let mut envoy = EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr);
    module.on_ecds_update(&mut envoy, update)
  }
  on_panic = false
}

ffi_export! {
  /// Event hook called by Envoy when a cluster is removed from the ClusterManager.
  ///
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_bootstrap_extension_cluster_removal(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    cluster_name: abi::envoy_dynamic_module_type_envoy_buffer,
  ) {
    let extension_config = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
    let extension_config = unsafe { &**extension_config };

    let cluster_name_str = unsafe {
      crate::ffi_helpers::str_lossy_from_raw(cluster_name.ptr as *const u8, cluster_name.length)
    };

    extension_config.on_cluster_removal(
      &mut EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr),
      cluster_name_str.as_ref(),
    );
  }
}

ffi_export! {
  /// Event hook called by Envoy when a listener is added to or updated in the ListenerManager.
  ///
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_bootstrap_extension_listener_add_or_update(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    listener_name: abi::envoy_dynamic_module_type_envoy_buffer,
  ) {
    let extension_config = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
    let extension_config = unsafe { &**extension_config };

    let listener_name_str = unsafe {
      crate::ffi_helpers::str_lossy_from_raw(listener_name.ptr as *const u8, listener_name.length)
    };

    extension_config.on_listener_add_or_update(
      &mut EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr),
      listener_name_str.as_ref(),
    );
  }
}

ffi_export! {
  /// Event hook called by Envoy when a listener is removed from the ListenerManager.
  ///
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_bootstrap_extension_listener_removal(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    listener_name: abi::envoy_dynamic_module_type_envoy_buffer,
  ) {
    let extension_config = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
    let extension_config = unsafe { &**extension_config };

    let listener_name_str = unsafe {
      crate::ffi_helpers::str_lossy_from_raw(listener_name.ptr as *const u8, listener_name.length)
    };

    extension_config.on_listener_removal(
      &mut EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr),
      listener_name_str.as_ref(),
    );
  }
}

ffi_export! {
  /// Event hook called by Envoy when a dynamic TLS certificate provider stores a secret.
  ///
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_bootstrap_extension_secret_add_or_update(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    secret_name: abi::envoy_dynamic_module_type_envoy_buffer,
  ) {
    let extension_config = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
    let extension_config = unsafe { &**extension_config };

    let secret_name_str = unsafe {
      crate::ffi_helpers::str_lossy_from_raw(secret_name.ptr as *const u8, secret_name.length)
    };

    extension_config.on_secret_add_or_update(
      &mut EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr),
      secret_name_str.as_ref(),
    );
  }
}

ffi_export! {
  /// Event hook called by Envoy when the last provider for a dynamic TLS certificate secret leaves.
  ///
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_bootstrap_extension_secret_removal(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    secret_name: abi::envoy_dynamic_module_type_envoy_buffer,
  ) {
    let extension_config = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
    let extension_config = unsafe { &**extension_config };

    let secret_name_str = unsafe {
      crate::ffi_helpers::str_lossy_from_raw(secret_name.ptr as *const u8, secret_name.length)
    };

    extension_config.on_secret_removal(
      &mut EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr),
      secret_name_str.as_ref(),
    );
  }
}

fn on_runtime_update_impl(
  envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
  extension_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_module_ptr,
  key: abi::envoy_dynamic_module_type_envoy_buffer,
  value: RuntimeValue,
  removed: bool,
) {
  let extension = extension_ptr as *mut Box<dyn BootstrapExtension>;
  let extension = unsafe { &mut *extension };
  let key_str = unsafe { crate::ffi_helpers::str_lossy_from_raw(key.ptr as *const u8, key.length) };
  extension.on_runtime_update(
    &mut EnvoyBootstrapExtensionImpl::new(envoy_ptr),
    key_str.as_ref(),
    (!removed).then_some(value),
  );
}

ffi_export! {
  /// Event hook called by Envoy when a watched runtime key gets a new boolean value, or becomes
  /// unset after having one.
  fn envoy_dynamic_module_on_bootstrap_extension_runtime_bool_update(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
    extension_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_module_ptr,
    key: abi::envoy_dynamic_module_type_envoy_buffer,
    value: bool,
    removed: bool,
  ) {
    on_runtime_update_impl(envoy_ptr, extension_ptr, key, RuntimeValue::Bool(value), removed);
  }
}

ffi_export! {
  /// Event hook called by Envoy when a watched runtime key gets a new non-negative integer value,
  /// or becomes unset after having one.
  fn envoy_dynamic_module_on_bootstrap_extension_runtime_int_update(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
    extension_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_module_ptr,
    key: abi::envoy_dynamic_module_type_envoy_buffer,
    value: u64,
    removed: bool,
  ) {
    on_runtime_update_impl(envoy_ptr, extension_ptr, key, RuntimeValue::Int(value), removed);
  }
}

ffi_export! {
  /// Event hook called by Envoy when a watched runtime key gets any other new number, or becomes
  /// unset after having one.
  fn envoy_dynamic_module_on_bootstrap_extension_runtime_number_update(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
    extension_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_module_ptr,
    key: abi::envoy_dynamic_module_type_envoy_buffer,
    value: f64,
    removed: bool,
  ) {
    on_runtime_update_impl(envoy_ptr, extension_ptr, key, RuntimeValue::Number(value), removed);
  }
}

ffi_export! {
  /// Event hook called by Envoy when a watched runtime key gets a new string value, or becomes
  /// unset after having one.
  fn envoy_dynamic_module_on_bootstrap_extension_runtime_string_update(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
    extension_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_module_ptr,
    key: abi::envoy_dynamic_module_type_envoy_buffer,
    value: abi::envoy_dynamic_module_type_envoy_buffer,
    removed: bool,
  ) {
    let text =
      unsafe { crate::ffi_helpers::str_lossy_from_raw(value.ptr as *const u8, value.length) };
    let value = RuntimeValue::String(text.into_owned());
    on_runtime_update_impl(envoy_ptr, extension_ptr, key, value, removed);
  }
}

ffi_export! {
  /// Forwards an xDS outcome to the bootstrap config.
  ///
  /// # Safety
  /// All pointers and the status must satisfy the Envoy dynamic module ABI. Buffers and the
  /// module config remain valid until this call returns.
  unsafe fn envoy_dynamic_module_on_bootstrap_extension_xds_update(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    type_url: abi::envoy_dynamic_module_type_envoy_buffer,
    status: abi::envoy_dynamic_module_type_bootstrap_xds_update_status,
    error_details: abi::envoy_dynamic_module_type_envoy_buffer,
    version: abi::envoy_dynamic_module_type_envoy_buffer,
    nonce: abi::envoy_dynamic_module_type_envoy_buffer,
    resource_name: abi::envoy_dynamic_module_type_envoy_buffer,
  ) {
    use abi::envoy_dynamic_module_type_bootstrap_xds_update_status as Status;

    let config = unsafe { &**(config_ptr as *const *const dyn BootstrapExtensionConfig) };
    let [Ok(type_url), Ok(version), Ok(nonce), Ok(resource_name)] =
      [type_url, version, nonce, resource_name].map(|buffer| {
        std::str::from_utf8(unsafe {
          crate::ffi_helpers::slice_from_raw_or_empty(buffer.ptr.cast::<u8>(), buffer.length)
        })
      })
    else {
      return;
    };
    let error_details = unsafe {
      crate::ffi_helpers::str_lossy_from_raw(error_details.ptr.cast::<u8>(), error_details.length)
    };
    let update = match status {
      Status::Accepted => XdsUpdate::Accepted { version, nonce },
      Status::Rejected => XdsUpdate::Rejected {
        version,
        nonce,
        error_details: error_details.as_ref(),
      },
      Status::Unsubscribed => XdsUpdate::Unsubscribed { resource_name },
    };
    let mut envoy = EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr);
    config.on_xds_update(&mut envoy, type_url, update);
  }
}

ffi_export! {
  /// Event hook called by Envoy on every worker thread for an event posted by a bootstrap
  /// extension with `run_on_all_workers`.
  fn envoy_dynamic_module_on_bootstrap_extension_worker_event(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    event_id: u64,
  ) {
    let extension_config = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
    let extension_config = unsafe { &**extension_config };
    extension_config.on_worker_event(&EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr), event_id);
  }
}

ffi_export! {
  /// Event hook called by Envoy on the main thread once every worker thread ran an event posted
  /// by a bootstrap extension with `run_on_all_workers`.
  fn envoy_dynamic_module_on_bootstrap_extension_run_on_all_workers_done(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    event_id: u64,
  ) {
    let extension_config = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
    let extension_config = unsafe { &**extension_config };
    extension_config.on_run_on_all_workers_done(
      &mut EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr),
      event_id,
    );
  }
}

ffi_export! {
  /// Event hook called by Envoy with the outcome of a cluster write by a bootstrap extension.
  fn envoy_dynamic_module_on_bootstrap_extension_cluster_writer_update_done(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    update_id: u64,
    cluster_name: abi::envoy_dynamic_module_type_envoy_buffer,
    status: abi::envoy_dynamic_module_type_bootstrap_cluster_writer_update_status,
    error_details: abi::envoy_dynamic_module_type_envoy_buffer,
  ) {
    let extension_config = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
    let extension_config = unsafe { &**extension_config };

    let cluster_name_str = unsafe {
      crate::ffi_helpers::str_lossy_from_raw(cluster_name.ptr as *const u8, cluster_name.length)
    };
    let error_details_str = unsafe {
      crate::ffi_helpers::str_lossy_from_raw(error_details.ptr as *const u8, error_details.length)
    };

    extension_config.on_cluster_writer_update_done(
      &mut EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr),
      update_id,
      cluster_name_str.as_ref(),
      status,
      error_details_str.as_ref(),
    );
  }
}

ffi_export! {
  /// Event hook called by Envoy with the outcome of a listener write by a bootstrap extension.
  fn envoy_dynamic_module_on_bootstrap_extension_listener_writer_update_done(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    update_id: u64,
    listener_name: abi::envoy_dynamic_module_type_envoy_buffer,
    status: abi::envoy_dynamic_module_type_bootstrap_listener_writer_update_status,
    error_details: abi::envoy_dynamic_module_type_envoy_buffer,
  ) {
    let extension_config = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
    let extension_config = unsafe { &**extension_config };

    let listener_name_str = unsafe {
      crate::ffi_helpers::str_lossy_from_raw(listener_name.ptr as *const u8, listener_name.length)
    };
    let error_details_str = unsafe {
      crate::ffi_helpers::str_lossy_from_raw(error_details.ptr as *const u8, error_details.length)
    };

    extension_config.on_listener_writer_update_done(
      &mut EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr),
      update_id,
      listener_name_str.as_ref(),
      status,
      error_details_str.as_ref(),
    );
  }
}

ffi_export! {
  /// Event hook called by Envoy with the outcome of a filter chain write by a bootstrap extension.
  fn envoy_dynamic_module_on_bootstrap_extension_filter_chain_config_writer_update_done(
    envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    extension_config_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_module_ptr,
    update_id: u64,
    filter_chain_name: abi::envoy_dynamic_module_type_envoy_buffer,
    status: abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_status,
    error_details: abi::envoy_dynamic_module_type_envoy_buffer,
  ) {
    let extension_config = extension_config_ptr as *const *const dyn BootstrapExtensionConfig;
    let extension_config = unsafe { &**extension_config };

    let filter_chain_name_str = unsafe {
      crate::ffi_helpers::str_lossy_from_raw(
        filter_chain_name.ptr as *const u8,
        filter_chain_name.length,
      )
    };
    let error_details_str = unsafe {
      crate::ffi_helpers::str_lossy_from_raw(error_details.ptr as *const u8, error_details.length)
    };

    extension_config.on_filter_chain_config_writer_update_done(
      &mut EnvoyBootstrapExtensionConfigImpl::new(envoy_ptr),
      update_id,
      filter_chain_name_str.as_ref(),
      status,
      error_details_str.as_ref(),
    );
  }
}

#[cfg(test)]
mod ecds_tests {
  use super::*;
  use std::sync::Mutex;

  fn buffer(bytes: &[u8]) -> abi::envoy_dynamic_module_type_envoy_buffer {
    abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: if bytes.is_empty() {
        std::ptr::null()
      } else {
        bytes.as_ptr().cast()
      },
      length: bytes.len(),
    }
  }

  fn invoke(
    config: &dyn BootstrapExtensionConfig,
    payload: Option<&[u8]>,
    encoding: EcdsConfigEncoding,
  ) -> bool {
    unsafe {
      envoy_dynamic_module_on_bootstrap_extension_ecds_update(
        std::ptr::null_mut(),
        std::ptr::from_ref(&config).cast(),
        buffer(b"test-config"),
        buffer(b"v1"),
        buffer(b"type.googleapis.com/test.Config"),
        encoding,
        payload.is_some(),
        buffer(payload.unwrap_or_default()),
      )
    }
  }

  #[derive(Default)]
  struct Consumer {
    updates: Mutex<Vec<Option<Vec<u8>>>>,
    encodings: Mutex<Vec<EcdsConfigEncoding>>,
    panic: bool,
  }

  impl BootstrapExtensionConfig for Consumer {
    fn new_bootstrap_extension(
      &self,
      _: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      unreachable!()
    }

    fn on_ecds_update(
      &self,
      _: &mut dyn EnvoyBootstrapExtensionConfig,
      update: EcdsUpdate<'_>,
    ) -> bool {
      assert!(!self.panic, "test ECDS panic");
      let config = match update {
        EcdsUpdate::Config {
          name,
          version,
          type_url,
          encoding,
          config,
        } => {
          assert_eq!(name, "test-config");
          assert_eq!(version, "v1");
          assert_eq!(type_url, "type.googleapis.com/test.Config");
          self.encodings.lock().unwrap().push(encoding);
          Some(config)
        },
        EcdsUpdate::Removed { name } => {
          assert_eq!(name, "test-config");
          None
        },
      };
      self
        .updates
        .lock()
        .unwrap()
        .push(config.map(<[u8]>::to_vec));
      config != Some(b"rejected".as_slice())
    }
  }

  #[test]
  fn update_preserves_metadata_payload_presence_and_rejection() {
    let module = Consumer::default();
    for (payload, accepted) in [
      (Some(b"{}".as_slice()), true),
      (Some(b"".as_slice()), true),
      (None, true),
      (Some(b"rejected".as_slice()), false),
    ] {
      assert_eq!(invoke(&module, payload, EcdsConfigEncoding::Json), accepted);
    }
    assert_eq!(
      *module.updates.lock().unwrap(),
      vec![
        Some(b"{}".to_vec()),
        Some(Vec::new()),
        None,
        Some(b"rejected".to_vec())
      ]
    );
  }

  #[test]
  fn payload_encoding_is_forwarded() {
    let module = Consumer::default();
    let encodings = [
      EcdsConfigEncoding::Protobuf,
      EcdsConfigEncoding::Json,
      EcdsConfigEncoding::Bytes,
    ];
    for encoding in encodings {
      assert!(invoke(&module, Some(b"{}"), encoding));
    }
    assert_eq!(*module.encodings.lock().unwrap(), encodings);
  }

  #[test]
  fn default_and_panicking_hooks_reject() {
    struct DefaultConfig;
    impl BootstrapExtensionConfig for DefaultConfig {
      fn new_bootstrap_extension(
        &self,
        _: &mut dyn EnvoyBootstrapExtension,
      ) -> Box<dyn BootstrapExtension> {
        unreachable!()
      }
    }
    assert!(!invoke(
      &DefaultConfig,
      Some(b"{}"),
      EcdsConfigEncoding::Json
    ));
    let panicking = Consumer {
      panic: true,
      ..Consumer::default()
    };
    assert!(!invoke(&panicking, Some(b"{}"), EcdsConfigEncoding::Json));
  }

  #[test]
  fn invalid_metadata_is_rejected_before_calling_the_hook() {
    let module = Consumer::default();
    let config: &dyn BootstrapExtensionConfig = &module;
    let valid = [
      buffer(b"test-config"),
      buffer(b"v1"),
      buffer(b"type.googleapis.com/test.Config"),
    ];
    for index in 0 .. valid.len() {
      let mut fields = valid;
      fields[index] = buffer(b"\xff");
      assert!(!unsafe {
        envoy_dynamic_module_on_bootstrap_extension_ecds_update(
          std::ptr::null_mut(),
          std::ptr::from_ref(&config).cast(),
          fields[0],
          fields[1],
          fields[2],
          EcdsConfigEncoding::Json,
          true,
          buffer(b"{}"),
        )
      });
    }
    assert!(module.updates.lock().unwrap().is_empty());
  }
}

#[cfg(test)]
mod snapshot_tests {
  use super::*;
  use crate::mod_test::config_snapshot_stubs::{TestHost, TestSnapshot};
  use std::sync::atomic::{AtomicUsize, Ordering};
  use std::sync::Arc;

  fn snapshot(
    json: Option<Vec<u8>>,
    drops: Arc<AtomicUsize>,
  ) -> Box<dyn EnvoyBootstrapExtensionConfigSnapshot> {
    let raw = Box::into_raw(Box::new(TestSnapshot { json, drops })).cast();
    Box::new(EnvoyBootstrapExtensionConfigSnapshotImpl {
      raw: NonNull::new(raw).unwrap(),
    })
  }

  #[test]
  fn config_snapshot_can_move_to_worker_and_releases_after_encoding() {
    let drops = Arc::new(AtomicUsize::new(0));
    let owned = snapshot(Some(b"{\"configs\":[]}".to_vec()), Arc::clone(&drops));
    let encoded = std::thread::spawn(move || owned.into_json())
      .join()
      .unwrap();
    assert_eq!(encoded.unwrap(), b"{\"configs\":[]}");
    assert_eq!(drops.load(Ordering::Relaxed), 1);
  }

  #[test]
  fn config_snapshot_releases_on_encoding_failure_and_without_encoding() {
    let drops = Arc::new(AtomicUsize::new(0));
    assert_eq!(
      snapshot(None, Arc::clone(&drops)).into_json(),
      Err(ConfigSnapshotError::EncodingFailed)
    );
    drop(snapshot(Some(Vec::new()), Arc::clone(&drops)));
    assert_eq!(drops.load(Ordering::Relaxed), 2);
  }

  #[test]
  fn config_snapshot_selection_crosses_abi() {
    let mut host = TestHost::default();
    let envoy = EnvoyBootstrapExtensionConfigImpl::new(std::ptr::from_mut(&mut host).cast());
    let cases = [
      (ConfigSnapshotProvider::Bootstrap, "bootstrap"),
      (ConfigSnapshotProvider::Clusters, "clusters"),
      (ConfigSnapshotProvider::Endpoints, "endpoint"),
      (ConfigSnapshotProvider::Listeners, "listeners"),
      (ConfigSnapshotProvider::Routes, "routes"),
      (ConfigSnapshotProvider::RouteScopes, "route_scopes"),
      (ConfigSnapshotProvider::Secrets, "secrets"),
      (ConfigSnapshotProvider::EcdsHttpFilters, "ecds_filter_http"),
      (
        ConfigSnapshotProvider::EcdsUpstreamHttpFilters,
        "ecds_filter_upstream_http",
      ),
      (
        ConfigSnapshotProvider::EcdsNetworkFilters,
        "ecds_filter_network",
      ),
      (
        ConfigSnapshotProvider::EcdsUpstreamNetworkFilters,
        "ecds_filter_upstream_network",
      ),
      (
        ConfigSnapshotProvider::EcdsTcpListenerFilters,
        "ecds_filter_tcp_listener",
      ),
      (
        ConfigSnapshotProvider::EcdsUdpListenerFilters,
        "ecds_filter_udp_listener",
      ),
      (
        ConfigSnapshotProvider::EcdsUdpSessionFilters,
        "ecds_filter_udp_session",
      ),
      (
        ConfigSnapshotProvider::EcdsQuicListenerFilters,
        "ecds_filter_quic_listener",
      ),
      (
        ConfigSnapshotProvider::Custom("extension-provider\0suffix"),
        "extension-provider\0suffix",
      ),
    ];
    let providers: Vec<_> = cases.iter().map(|(provider, _)| *provider).collect();
    assert!(matches!(
      envoy.get_config_snapshot(&providers, Some("cluster.*\0suffix")),
      Err(ConfigSnapshotError::Unavailable)
    ));
    assert!(host
      .providers
      .iter()
      .map(String::as_str)
      .eq(cases.iter().map(|(_, name)| *name)));
    assert_eq!(host.name_regex.as_deref(), Some("cluster.*\0suffix"));
    assert!(matches!(
      envoy.get_config_snapshot(&[], Some("")),
      Err(ConfigSnapshotError::Unavailable)
    ));
    assert_eq!(host.name_regex.as_deref(), Some(""));
    assert!(matches!(
      envoy.get_config_snapshot(&[], None),
      Err(ConfigSnapshotError::Unavailable)
    ));
    assert!(host.providers.is_empty());
    assert!(host.name_regex.is_none());
  }

  #[test]
  fn config_snapshot_collection_returns_an_encodable_handle() {
    let drops = Arc::new(AtomicUsize::new(0));
    let mut host = TestHost {
      snapshot: Some(TestSnapshot {
        json: Some(b"{\"configs\":[]}".to_vec()),
        drops: Arc::clone(&drops),
      }),
      ..TestHost::default()
    };
    let envoy = EnvoyBootstrapExtensionConfigImpl::new(std::ptr::from_mut(&mut host).cast());
    let snapshot = envoy
      .get_config_snapshot(&[ConfigSnapshotProvider::Clusters], None)
      .unwrap();
    assert_eq!(snapshot.into_json().unwrap(), b"{\"configs\":[]}");
    assert_eq!(drops.load(Ordering::Relaxed), 1);
  }

  #[test]
  fn config_snapshot_collection_preserves_host_errors() {
    for (result, error) in [
      (
        ConfigSnapshotResult::NotAllowed,
        ConfigSnapshotError::NotAllowed,
      ),
      (
        ConfigSnapshotResult::InvalidRegex,
        ConfigSnapshotError::InvalidRegex,
      ),
      (
        ConfigSnapshotResult::Unavailable,
        ConfigSnapshotError::Unavailable,
      ),
      (
        ConfigSnapshotResult::CollectionFailed,
        ConfigSnapshotError::CollectionFailed,
      ),
    ] {
      let mut host = TestHost {
        result: Some(result),
        ..TestHost::default()
      };
      let envoy = EnvoyBootstrapExtensionConfigImpl::new(std::ptr::from_mut(&mut host).cast());
      assert!(matches!(envoy.get_config_snapshot(&[], None), Err(actual) if actual == error));
    }
  }

  #[test]
  fn config_snapshot_rejects_success_without_a_handle() {
    let mut host = TestHost {
      result: Some(ConfigSnapshotResult::Success),
      ..TestHost::default()
    };
    let envoy = EnvoyBootstrapExtensionConfigImpl::new(std::ptr::from_mut(&mut host).cast());
    assert!(matches!(
      envoy.get_config_snapshot(&[], None),
      Err(ConfigSnapshotError::CollectionFailed)
    ));
  }

  #[test]
  fn config_snapshot_can_be_mocked() {
    let mut snapshot = MockEnvoyBootstrapExtensionConfigSnapshot::new();
    snapshot
      .expect_into_json()
      .once()
      .return_once(|| Ok(b"{}".to_vec()));
    let mut envoy = MockEnvoyBootstrapExtensionConfig::new();
    envoy
      .expect_get_config_snapshot()
      .once()
      .return_once(move |_, _| Ok(Box::new(snapshot)));
    assert_eq!(
      envoy
        .get_config_snapshot(&[], None)
        .unwrap()
        .into_json()
        .unwrap(),
      b"{}"
    );
  }
}
