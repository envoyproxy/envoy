#![deny(warnings)]
#![allow(non_upper_case_globals)]
#![allow(non_camel_case_types)]
#![allow(non_snake_case)]
#![allow(dead_code)]
#![allow(clippy::unnecessary_cast)]

include!(concat!(env!("OUT_DIR"), "/export_name.rs"));
#[doc(hidden)]
pub use __export_name_impl as __export_name;

pub mod access_log;
pub mod bootstrap;
pub mod buffer;
pub mod catch_unwind;
pub mod cert_validator;
pub mod cluster;
pub mod cluster_specifier;
pub mod config_validator;
pub mod dns_resolver;
pub mod early_header_mutation;
// Implementation detail. Public so SDK-provided macros (for example, `declare_matcher!`) that
// expand in user crates can reach the safe helpers; users should not depend on this module
// directly.
#[doc(hidden)]
pub mod ffi_helpers;
pub mod formatter;
pub mod header_formatter;
pub mod health_checker;
pub mod http;
pub mod listener;
pub mod load_balancer;
pub mod local_address_selector;
pub mod matcher;
pub mod matcher_data_input;
pub mod memory;
pub mod network;
pub mod resource_monitor;
pub mod route_specifier;
pub mod socket_interface;
pub mod stats_sink;
pub mod timing;
pub mod tls_certificate_selector;
pub mod tracer;
pub mod transport_socket;
pub mod udp_listener;
pub mod upstream_http_tcp_bridge;
pub mod utility;
#[cfg(envoy_dynamic_module_dll)]
mod windows_delay_load;
pub use bootstrap::*;
pub use buffer::*;
pub use catch_unwind::*;
pub use cert_validator::*;
pub use cluster::*;
pub use config_validator::*;
pub use dns_resolver::*;
pub use http::*;
pub use listener::*;
pub use load_balancer::*;
pub use network::*;
pub use timing::*;
pub use tracer::*;
pub use transport_socket::*;
pub use udp_listener::*;
pub use upstream_http_tcp_bridge::*;
pub use utility::*;

#[cfg(test)]
#[path = "./lib_test.rs"]
mod mod_test;

use crate::abi::envoy_dynamic_module_type_metrics_result;
use std::any::Any;
use std::sync::OnceLock;

/// Convert a panic payload (as captured by [`std::panic::catch_unwind`]) into a printable
/// string. Public so that [`declare_matcher!`] and other macros can format the payload from
/// the consuming crate.
#[doc(hidden)]
pub fn panic_payload_to_string(payload: Box<dyn Any + Send>) -> String {
  match payload.downcast::<String>() {
    Ok(s) => *s,
    Err(payload) => match payload.downcast::<&str>() {
      Ok(s) => s.to_string(),
      Err(_) => "<non-string panic payload>".to_string(),
    },
  }
}

/// Log a panic caught at an FFI boundary. Exposed via `#[doc(hidden)]` so SDK-provided macros
/// such as `declare_matcher!` and `declare_init_functions!` can call it from user crates after
/// expansion.
///
/// Logging runs after `catch_unwind` has already captured the original panic, so a secondary
/// panic inside `format!` or `envoy_log_error!` would unwind into `libc::abort` rather than
/// across the FFI boundary. That is intentional: a recursive panic in the log path indicates
/// the process is too broken to continue safely.
#[doc(hidden)]
pub fn log_ffi_panic(function_name: &str, payload: Box<dyn Any + Send>) {
  crate::envoy_log_error!(
    "{}: caught panic at FFI boundary: {}",
    function_name,
    crate::panic_payload_to_string(payload)
  );
}

/// This module contains the generated bindings for the envoy dynamic modules ABI.
///
/// This is not meant to be used directly.
///
/// `abi.rs` is generated from `abi/abi.h` by `//tools/dynamic_modules/bindgen` and checked in;
/// `bazel run //tools/dynamic_modules/bindgen:fix` regenerates it after a header change.
#[allow(unpredictable_function_pointer_comparisons)]
pub mod abi {
  include!("abi.rs");
}

/// Declare the init functions for the dynamic module.
///
/// The first argument has [`ProgramInitFunction`] type, and it is called when the dynamic module is
/// loaded.
///
/// The second argument has [`NewHttpFilterConfigFunction`] type, and it is called when the new HTTP
/// filter configuration is created.
///
/// # Example
///
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::*;
///
/// declare_init_functions!(my_program_init, my_new_http_filter_config_fn);
///
/// fn my_program_init() -> bool {
///   true
/// }
///
/// fn my_new_http_filter_config_fn<EC: EnvoyHttpFilterConfig, EHF: EnvoyHttpFilter>(
///   _envoy_filter_config: &mut EC,
///   _name: &str,
///   _config: &[u8],
/// ) -> Option<Box<dyn HttpFilterConfig<EHF>>> {
///   Some(Box::new(MyHttpFilterConfig {}))
/// }
///
/// struct MyHttpFilterConfig {}
///
/// impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for MyHttpFilterConfig {}
/// ```
#[macro_export]
macro_rules! declare_init_functions {
  ($f:ident, $new_http_filter_config_fn:expr, $new_http_filter_per_route_config_fn:expr) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_HTTP_FILTER_CONFIG_FUNCTION,
          $new_http_filter_config_fn,
          "NEW_HTTP_FILTER_CONFIG_FUNCTION"
        );
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_HTTP_FILTER_PER_ROUTE_CONFIG_FUNCTION,
          $new_http_filter_per_route_config_fn,
          "NEW_HTTP_FILTER_PER_ROUTE_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };
  ($f:ident, $new_http_filter_config_fn:expr) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_HTTP_FILTER_CONFIG_FUNCTION,
          $new_http_filter_config_fn,
          "NEW_HTTP_FILTER_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };
}

/// Get the concurrency from the server context options.
/// # Safety
///
/// This function must be called on the main thread.
pub unsafe fn get_server_concurrency() -> u32 {
  unsafe { abi::envoy_dynamic_module_callback_get_concurrency() }
}

/// Check if the server is running in config validation mode (`--mode validate`).
///
/// This allows modules to optimize by only parsing and validating their config without
/// performing expensive operations such as provider lookups or loading external resources.
///
/// # Safety
///
/// This function must be called on the main thread.
pub unsafe fn is_validation_mode() -> bool {
  unsafe { abi::envoy_dynamic_module_callback_is_validation_mode() }
}

/// Get the id of the server's node. The `--service-node` option overrides the bootstrap's node id.
///
/// Returns `None` if called off the main thread, before the server context is initialized, or
/// after it is cleared during shutdown. These invalid calls trigger an `ENVOY_BUG`, which aborts
/// in debug builds before returning `None`.
///
/// The result is an owned copy; invalid UTF-8 is converted lossily. A module that needs this value
/// on the data path should read it while its configuration is created (for example in
/// `on_http_filter_config_new`, which runs on the main thread) and cache it in its configuration.
///
/// # Safety
///
/// This function must be called on the main thread.
pub unsafe fn get_local_info_node_name() -> Option<String> {
  let mut buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: std::ptr::null(),
    length: 0,
  };
  if !unsafe { abi::envoy_dynamic_module_callback_get_local_info_node_name(&mut buf) } {
    return None;
  }
  Some(unsafe { ffi_helpers::str_lossy_from_raw(buf.ptr as *const u8, buf.length) }.into_owned())
}

/// Get the cluster of the server's node. The `--service-cluster` option overrides the bootstrap's
/// node cluster.
///
/// Returns `None` if called off the main thread, before the server context is initialized, or
/// after it is cleared during shutdown. These invalid calls trigger an `ENVOY_BUG`, which aborts
/// in debug builds before returning `None`.
///
/// The result is an owned copy; invalid UTF-8 is converted lossily. A module that needs this value
/// on the data path should read it while its configuration is created (for example in
/// `on_http_filter_config_new`, which runs on the main thread) and cache it in its configuration.
///
/// # Safety
///
/// This function must be called on the main thread.
pub unsafe fn get_local_info_node_cluster_name() -> Option<String> {
  let mut buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: std::ptr::null(),
    length: 0,
  };
  if !unsafe { abi::envoy_dynamic_module_callback_get_local_info_node_cluster_name(&mut buf) } {
    return None;
  }
  Some(unsafe { ffi_helpers::str_lossy_from_raw(buf.ptr as *const u8, buf.length) }.into_owned())
}

/// A borrowed runtime loader, acquired during configuration creation and retained for live reads
/// from the server's main and worker threads. It does not own or cache a runtime snapshot.
#[derive(Clone, Copy)]
pub struct Runtime {
  raw: abi::envoy_dynamic_module_type_runtime_envoy_ptr,
}

// Moving or sharing the handle does not access the loader. Reads require an Envoy event thread.
unsafe impl Send for Runtime {}
unsafe impl Sync for Runtime {}

impl Runtime {
  /// Acquire the current server's runtime on the main thread after runtime initialization.
  /// Returns `None` when this thread has no server context. Retain the result in the module config.
  pub fn get() -> Option<Self> {
    let raw = unsafe { abi::envoy_dynamic_module_callback_get_runtime() };
    if raw.is_null() {
      None
    } else {
      Some(Self { raw })
    }
  }

  /// Read a boolean, or the supplied default for an absent or invalid value.
  ///
  /// # Safety
  /// Call during an event on the owning server's main or worker thread, before server shutdown.
  /// Do not call from a module-created thread.
  pub unsafe fn get_bool(&self, key: &str, default_value: bool) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_get_runtime_bool_v2(
        self.raw,
        str_to_module_buffer(key),
        default_value,
      )
    }
  }

  /// Read an unsigned integer, with the conversions described by [`get_runtime_int`].
  ///
  /// # Safety
  /// The requirements of [`Runtime::get_bool`] apply.
  pub unsafe fn get_int(&self, key: &str, default_value: u64) -> u64 {
    unsafe {
      abi::envoy_dynamic_module_callback_get_runtime_int_v2(
        self.raw,
        str_to_module_buffer(key),
        default_value,
      )
    }
  }

  /// Read a number, with the conversions described by [`get_runtime_number`].
  ///
  /// # Safety
  /// The requirements of [`Runtime::get_bool`] apply.
  pub unsafe fn get_number(&self, key: &str, default_value: f64) -> f64 {
    unsafe {
      abi::envoy_dynamic_module_callback_get_runtime_number_v2(
        self.raw,
        str_to_module_buffer(key),
        default_value,
      )
    }
  }

  /// Read the text of a runtime value, returning an owned copy or `None` for an absent key.
  /// Invalid UTF-8 is converted lossily.
  ///
  /// # Safety
  /// The requirements of [`Runtime::get_bool`] apply.
  pub unsafe fn get_string(&self, key: &str) -> Option<String> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    if !unsafe {
      abi::envoy_dynamic_module_callback_get_runtime_string(
        self.raw,
        str_to_module_buffer(key),
        &mut result,
      )
    } {
      return None;
    }
    Some(
      unsafe { ffi_helpers::str_lossy_from_raw(result.ptr as *const u8, result.length) }
        .into_owned(),
    )
  }
}

/// Read a runtime value as a boolean.
///
/// The runtime is the layered key/value configuration described by the `layered_runtime` bootstrap
/// option, including RTDS layers and values set through the admin `/runtime_modify` endpoint.
/// [`get_runtime_int`] and [`get_runtime_number`] read the same configuration as other types.
///
/// `default_value` is returned whenever the key does not exist, the stored value cannot be read as
/// a boolean, or the runtime is not reachable from the calling thread.
///
/// This may be called from any thread. Note that the runtime is reached through the server context,
/// which is only installed on the main thread, so a call from a worker thread returns
/// `default_value`. A module that needs a runtime value on the data path should read it while its
/// configuration is created (for example in `on_http_filter_config_new`, which runs on the main
/// thread) and cache the result in its own configuration.
#[deprecated(note = "Use Runtime::get and Runtime::get_bool; retained until at least Envoy 1.45.0")]
pub fn get_runtime_bool(key: &str, default_value: bool) -> bool {
  unsafe {
    abi::envoy_dynamic_module_callback_get_runtime_bool(str_to_module_buffer(key), default_value)
  }
}

/// Read a runtime value as an unsigned integer. See [`get_runtime_bool`] for the description of the
/// runtime and the threading behavior, which are identical here.
///
/// Envoy stores every numeric runtime value as a double, so this conversion is lossy at both ends.
/// A value above 2^53 loses precision and is rounded to the nearest representable value, and a
/// fractional value is truncated toward zero; in both cases the converted value is returned rather
/// than `default_value`. Only a negative value, or one beyond the range of a `u64`, stores no
/// integer at all and therefore yields `default_value`. Use [`get_runtime_number`] to read the
/// value without either conversion.
///
/// Note that `key` must not name one of Envoy's own `envoy.reloadable_features.*` or
/// `envoy.restart_features.*` guards: those are boolean guards and Envoy asserts against reading
/// them as a number in debug builds, so read them with [`get_runtime_bool`] instead.
#[deprecated(note = "Use Runtime::get and Runtime::get_int; retained until at least Envoy 1.45.0")]
pub fn get_runtime_int(key: &str, default_value: u64) -> u64 {
  unsafe {
    abi::envoy_dynamic_module_callback_get_runtime_int(str_to_module_buffer(key), default_value)
  }
}

/// Read a runtime value as a double. See [`get_runtime_bool`] for the description of the runtime
/// and the threading behavior, which are identical here.
///
/// This is the lossless counterpart to [`get_runtime_int`]: it returns the value exactly as Envoy
/// stores it, so it neither rounds nor truncates, and it reads negative values, which
/// [`get_runtime_int`] answers with its default.
///
/// Note that, as with [`get_runtime_int`], `key` must not name one of Envoy's own
/// `envoy.reloadable_features.*` or `envoy.restart_features.*` guards; read those with
/// [`get_runtime_bool`] instead.
#[deprecated(
  note = "Use Runtime::get and Runtime::get_number; retained until at least Envoy 1.45.0"
)]
pub fn get_runtime_number(key: &str, default_value: f64) -> f64 {
  unsafe {
    abi::envoy_dynamic_module_callback_get_runtime_number(str_to_module_buffer(key), default_value)
  }
}

/// Register a function pointer under a name in the process-wide function registry.
///
/// This allows modules loaded in the same process to expose functions that other modules can
/// resolve by name and call directly, enabling zero-copy cross-module interactions. For example,
/// a bootstrap extension can register a function that returns a pointer to a tenant snapshot,
/// and HTTP filters can resolve and call it on every request.
///
/// Registration is typically done once during bootstrap (e.g., in `on_server_initialized`).
/// Duplicate registration under the same key returns `false`.
///
/// Callers are responsible for agreeing on the function signature out-of-band, since the
/// registry stores opaque pointers — analogous to `dlsym` semantics.
///
/// This is thread-safe and can be called from any thread.
///
/// # Safety
///
/// The `function_ptr` must point to a valid function that remains valid for the lifetime of the
/// process. A module that registers functions must be loaded with `do_not_close` set to `true` to
/// avoid being unloaded while the registry still hands out the pointer.
pub unsafe fn register_function(key: &str, function_ptr: *const std::ffi::c_void) -> bool {
  unsafe {
    abi::envoy_dynamic_module_callback_register_function(
      str_to_module_buffer(key),
      function_ptr as *mut std::ffi::c_void,
    )
  }
}

/// Retrieve a previously registered function pointer by name from the process-wide function
/// registry. The returned pointer can be cast to the expected function signature and called
/// directly.
///
/// Resolution is typically done once during configuration creation (e.g., in
/// `on_http_filter_config_new`) and the result cached for per-request use.
///
/// This is thread-safe and can be called from any thread.
pub fn get_function(key: &str) -> Option<*const std::ffi::c_void> {
  let mut ptr: *mut std::ffi::c_void = std::ptr::null_mut();
  let found =
    unsafe { abi::envoy_dynamic_module_callback_get_function(str_to_module_buffer(key), &mut ptr) };
  if found {
    Some(ptr as *const std::ffi::c_void)
  } else {
    None
  }
}

/// Register an opaque data pointer under a name in the process-wide shared data registry.
///
/// This allows modules loaded in the same process to share arbitrary state, such as runtime
/// handles, configuration snapshots, or shared caches without requiring direct access to
/// each other's globals. For example, a bootstrap extension can register a `Tokio` runtime handle
/// and HTTP filters or cluster extensions can retrieve and use it for async operations.
///
/// Unlike [`register_function`], the shared data registry allows overwriting an existing entry.
/// If the key already exists, the data pointer is updated and the function returns `true`. This
/// supports patterns where shared state is refreshed (e.g., after a configuration reload).
/// Callers are responsible for managing the lifetime of overwritten data pointers.
///
/// Registration is typically done once during bootstrap (e.g., in `on_server_initialized` or
/// `on_scheduled`).
///
/// This is thread-safe and can be called from any thread.
///
/// # Safety
///
/// The `data_ptr` must point to data that remains valid while reachable through the registry. A
/// module that registers a pointer into its own memory must either be loaded with `do_not_close`
/// set to `true` or overwrite the pointer on each reload before any consumer reads it. Callers
/// are responsible for agreeing on the data type out-of-band, since the registry stores opaque
/// pointers.
pub unsafe fn register_shared_data(key: &str, data_ptr: *const std::ffi::c_void) -> bool {
  unsafe {
    abi::envoy_dynamic_module_callback_register_shared_data(
      str_to_module_buffer(key),
      data_ptr as *mut std::ffi::c_void,
    )
  }
}

/// Retrieve a previously registered data pointer by name from the process-wide shared data
/// registry. The returned pointer can be cast to the expected data type and used directly.
///
/// Resolution is typically done once during configuration creation (e.g., in
/// `on_http_filter_config_new`) and the result cached for per-request use.
///
/// This is thread-safe and can be called from any thread.
pub fn get_shared_data(key: &str) -> Option<*const std::ffi::c_void> {
  let mut ptr: *mut std::ffi::c_void = std::ptr::null_mut();
  let found = unsafe {
    abi::envoy_dynamic_module_callback_get_shared_data(str_to_module_buffer(key), &mut ptr)
  };
  if found {
    Some(ptr as *const std::ffi::c_void)
  } else {
    None
  }
}

/// A load shed point of the overload manager, which a filter configuration returns from
/// `get_load_shed_point`, for example [`EnvoyHttpFilterConfig::get_load_shed_point`].
///
/// The module can check it in the event hooks of the filter configuration that returned it and of
/// its filters, but not while the configuration is dropped or on threads of its own, since Envoy
/// can destroy the overload manager before the configuration when it shuts down. A module typically
/// gets it once while its configuration is created and keeps it in its own configuration.
#[cfg_attr(any(test, feature = "mock"), mockall::automock)]
pub trait EnvoyLoadShedPoint: Send + Sync {
  /// Decides whether to shed one unit of load, such as one request.
  ///
  /// It returns true with the probability that the triggers of the load shed point give, and counts
  /// shed load in the `shed_load_count` statistic of the load shed point. It reads the pressure of
  /// the synchronous feedback resource monitors of the triggers and reports accepted load to them
  /// on the calling thread. Checking a load shed point that Envoy also checks counts the same load
  /// twice.
  fn should_shed_load(&self) -> bool;
}

struct EnvoyLoadShedPointImpl {
  raw_ptr: abi::envoy_dynamic_module_type_load_shed_point_envoy_ptr,
}

// SAFETY: Envoy allows the filters on all worker threads to check a load shed point concurrently.
unsafe impl Send for EnvoyLoadShedPointImpl {}
unsafe impl Sync for EnvoyLoadShedPointImpl {}

impl EnvoyLoadShedPoint for EnvoyLoadShedPointImpl {
  fn should_shed_load(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_load_shed_point_should_shed_load(self.raw_ptr) }
  }
}

/// Wraps a load shed point that a `get_load_shed_point` callback returned, which is null when
/// there is none.
pub(crate) fn new_load_shed_point(
  raw_ptr: abi::envoy_dynamic_module_type_load_shed_point_envoy_ptr,
) -> Option<Box<dyn EnvoyLoadShedPoint>> {
  if raw_ptr.is_null() {
    return None;
  }
  Some(Box::new(EnvoyLoadShedPointImpl { raw_ptr }))
}

/// Log a trace message to Envoy's logging system with [dynamic_modules] Id. Messages won't be
/// allocated if the log level is not enabled on the Envoy side.
///
/// This accepts the exact same arguments as the `format!` macro, so you can use it to log formatted
/// messages.
#[macro_export]
macro_rules! envoy_log_trace {
    ($($arg:tt)*) => {
        $crate::envoy_log!($crate::abi::envoy_dynamic_module_type_log_level::Trace, $($arg)*)
    };
}

/// Log a debug message to Envoy's logging system with [dynamic_modules] Id. Messages won't be
/// allocated if the log level is not enabled on the Envoy side.
///
/// This accepts the exact same arguments as the `format!` macro, so you can use it to log formatted
/// messages.
#[macro_export]
macro_rules! envoy_log_debug {
    ($($arg:tt)*) => {
        $crate::envoy_log!($crate::abi::envoy_dynamic_module_type_log_level::Debug, $($arg)*)
    };
}

/// Log an info message to Envoy's logging system with [dynamic_modules] Id. Messages won't be
/// allocated if the log level is not enabled on the Envoy side.
///
/// This accepts the exact same arguments as the `format!` macro, so you can use it to log formatted
/// messages.
#[macro_export]
macro_rules! envoy_log_info {
    ($($arg:tt)*) => {
        $crate::envoy_log!($crate::abi::envoy_dynamic_module_type_log_level::Info, $($arg)*)
    };
}

/// Log a warning message to Envoy's logging system with [dynamic_modules] Id. Messages won't be
/// allocated if the log level is not enabled on the Envoy side.
///
/// This accepts the exact same arguments as the `format!` macro, so you can use it to log formatted
/// messages.
#[macro_export]
macro_rules! envoy_log_warn {
    ($($arg:tt)*) => {
        $crate::envoy_log!($crate::abi::envoy_dynamic_module_type_log_level::Warn, $($arg)*)
    };
}

/// Log an error message to Envoy's logging system with [dynamic_modules] Id. Messages won't be
/// allocated if the log level is not enabled on the Envoy side.
///
/// This accepts the exact same arguments as the `format!` macro, so you can use it to log formatted
/// messages.
#[macro_export]
macro_rules! envoy_log_error {
    ($($arg:tt)*) => {
        $crate::envoy_log!($crate::abi::envoy_dynamic_module_type_log_level::Error, $($arg)*)
    };
}

/// Log a critical message to Envoy's logging system with [dynamic_modules] Id. Messages won't be
/// allocated if the log level is not enabled on the Envoy side.
///
/// This accepts the exact same arguments as the `format!` macro, so you can use it to log formatted
/// messages.
#[macro_export]
macro_rules! envoy_log_critical {
    ($($arg:tt)*) => {
        $crate::envoy_log!($crate::abi::envoy_dynamic_module_type_log_level::Critical, $($arg)*)
    };
}

/// Internal logging macro that handles the actual call to the Envoy logging callback
/// used by envoy_log_* macros.
#[macro_export]
macro_rules! envoy_log {
  ($level:expr, $($arg:tt)*) => {
    {
      #[cfg(not(test))]
      {
        let level = $level;
        // SAFETY: envoy_dynamic_module_callback_log_enabled and
        // envoy_dynamic_module_callback_log_v2 are FFI calls provided by the Envoy host.
        let enabled = unsafe { $crate::abi::envoy_dynamic_module_callback_log_enabled(level) };
        if enabled {
          let message = format!($($arg)*);
          let message_bytes = message.as_bytes();
          // file! and line! expand to the call site of the outer envoy_log_* macro so the host
          // reports the module location instead of a location inside Envoy.
          let source_file = file!();
          let source_file_bytes = source_file.as_bytes();
          unsafe {
            $crate::abi::envoy_dynamic_module_callback_log_v2(
              level,
              $crate::abi::envoy_dynamic_module_type_module_buffer {
                ptr: message_bytes.as_ptr() as *const ::std::os::raw::c_char,
                length: message_bytes.len(),
              },
              $crate::abi::envoy_dynamic_module_type_module_buffer {
                ptr: source_file_bytes.as_ptr() as *const ::std::os::raw::c_char,
                length: source_file_bytes.len(),
              },
              line!(),
            );
          }
        }
      }
      // In unit tests, just print to stderr since the Envoy symbols are not available.
      #[cfg(test)]
      {
        let message = format!($($arg)*);
        eprintln!("[{}] {}", stringify!($level), message);
      }
    }
  };
}

/// Get the current effective log level of the dynamic modules logging stream. This can be used to
/// align in-module verbosity with the level configured on the Envoy side, including changes applied
/// at runtime via the admin API.
pub fn get_log_level() -> abi::envoy_dynamic_module_type_log_level {
  unsafe { abi::envoy_dynamic_module_callback_get_log_level() }
}

/// Check whether the given log level is enabled for the dynamic modules logging stream. This can be
/// used to skip expensive work that is only needed when a message at the given level would actually
/// be logged.
pub fn is_log_enabled(level: abi::envoy_dynamic_module_type_log_level) -> bool {
  unsafe { abi::envoy_dynamic_module_callback_log_enabled(level) }
}

/// Guard macro that ensures each factory `OnceLock` is registered by exactly one module.
///
/// When the same module is re-initialized (for example, static modules loaded multiple times
/// via `newDynamicModuleByName`, or per-route config triggering a second init), the function
/// pointer will be identical and the re-registration is silently accepted (idempotent).
///
/// If a *different* module (standalone `.so` or consolidated `.so`) tries to register a
/// different factory function for the same slot, this macro logs a critical message via
/// `envoy_log_critical!` and returns `null` from the surrounding `on_program_init`, causing
/// Envoy to refuse to start — the correct behaviour for a data-correctness issue. The macro
/// is only invoked inside `envoy_dynamic_module_on_program_init` (signature
/// `-> *const c_char`), where the null return is the documented "init failed" sentinel.
#[macro_export]
macro_rules! set_factory_once {
  ($static:expr, $fn:expr, $name:literal) => {
    if let Err(new_val) = $static.set($fn) {
      if !::std::ptr::fn_addr_eq(*$static.get().unwrap(), new_val) {
        $crate::envoy_log_critical!(
          "Duplicate factory registration for {}. A different module already registered this \
           factory. Check dynamic_module_config for conflicting standalone and consolidated .so \
           loads.",
          $name,
        );
        // Return the "init failed" sentinel rather than panicking; unwinding across the
        // `extern "C"` boundary is undefined behavior on the default `panic="unwind"`.
        return ::std::ptr::null();
      }
    }
  };
}

/// The function signature for the program init function.
///
/// This is called when the dynamic module is loaded, and it must return true on success, and false
/// on failure. When it returns false, the dynamic module will not be loaded, and its next load
/// calls it again.
///
/// This is useful to perform any process-wide initialization that the dynamic module needs.
pub type ProgramInitFunction = fn() -> bool;

/// The function signature for the new HTTP filter configuration function.
///
/// This is called when a new HTTP filter configuration is created, and it must return a new
/// instance of the [`HttpFilterConfig`] object. Returning `None` will cause the HTTP filter
/// configuration to be rejected.
//
// TODO(@mathetake): I guess there would be a way to avoid the use of dyn in the first place.
// E.g. one idea is to accept all concrete type parameters for HttpFilterConfig and HttpFilter
// traits in declare_init_functions!, and generate the match statement based on that.
pub type NewHttpFilterConfigFunction<EC, EHF> = fn(
  envoy_filter_config: &mut EC,
  name: &str,
  config: &[u8],
) -> Option<Box<dyn HttpFilterConfig<EHF>>>;

/// The global init function for HTTP filter configurations. This is set via the
/// `declare_init_functions` macro, and is not intended to be set directly.
pub static NEW_HTTP_FILTER_CONFIG_FUNCTION: OnceLock<
  NewHttpFilterConfigFunction<http::EnvoyHttpFilterConfigImpl, http::EnvoyHttpFilterImpl>,
> = OnceLock::new();

/// The function signature for the new HTTP filter per-route configuration function.
///
/// This is called when a new HTTP filter per-route configuration is created. It must return an
/// object representing the filter's per-route configuration. Returning `None` will cause the HTTP
/// filter configuration to be rejected.
/// This config can be later retried by the filter via
/// [`EnvoyHttpFilter::get_most_specific_route_config`] method.
///
/// Envoy shares the one object across every worker thread, so it must be `Send + Sync`. Envoy drops
/// its own reference on the main thread, but a clone that a filter keeps can be the last one and
/// drop on a worker. State that changes per request, such as a counter, belongs behind a lock or an
/// atomic.
///
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::NewHttpFilterPerRouteConfigFunction;
/// use std::sync::atomic::AtomicU64;
///
/// struct PerRouteConfig {
///   hits: AtomicU64,
/// }
///
/// let new_config: NewHttpFilterPerRouteConfigFunction = |_name, _config| {
///   Some(Box::new(PerRouteConfig {
///     hits: AtomicU64::new(0),
///   }))
/// };
/// assert!(new_config("name", b"").is_some());
/// ```
///
/// A configuration that is not `Sync`, such as one holding a `Cell`, does not compile, since two
/// workers would race on it.
///
/// ```compile_fail,E0277
/// use envoy_proxy_dynamic_modules_rust_sdk::NewHttpFilterPerRouteConfigFunction;
/// use std::cell::Cell;
///
/// let new_config: NewHttpFilterPerRouteConfigFunction =
///   |_name, _config| Some(Box::new(Cell::new(0u64)));
/// ```
///
/// A configuration that is not `Send`, such as a held lock guard, does not compile either, since
/// a worker can drop the last clone.
///
/// ```compile_fail,E0277
/// use envoy_proxy_dynamic_modules_rust_sdk::NewHttpFilterPerRouteConfigFunction;
/// use std::sync::Mutex;
///
/// static LOCK: Mutex<()> = Mutex::new(());
///
/// let new_config: NewHttpFilterPerRouteConfigFunction =
///   |_name, _config| Some(Box::new(LOCK.lock().unwrap()));
/// ```
pub type NewHttpFilterPerRouteConfigFunction =
  fn(name: &str, config: &[u8]) -> Option<Box<dyn Any + Send + Sync>>;

/// The global init function for HTTP filter per-route configurations. This is set via the
/// `declare_init_functions` macro, and is not intended to be set directly.
pub static NEW_HTTP_FILTER_PER_ROUTE_CONFIG_FUNCTION: OnceLock<
  NewHttpFilterPerRouteConfigFunction,
> = OnceLock::new();

// HTTP filter types are in the http module and re-exported above.

pub(crate) fn str_to_module_buffer(s: &str) -> abi::envoy_dynamic_module_type_module_buffer {
  abi::envoy_dynamic_module_type_module_buffer {
    ptr: s.as_ptr() as *const _ as *mut _,
    length: s.len(),
  }
}

/// Converts label name or value strings to module buffers for a labeled metric call.
///
/// The result is a `SmallVec` inlined for the common case of a few labels, so the typical one to
/// four labels need no heap allocation. Callers must take `as_ptr` or `as_mut_ptr` on the bound
/// value and must not move it afterward, since moving an inline `SmallVec` invalidates that
/// pointer.
pub(crate) fn strs_to_module_buffers(
  strs: &[&str],
) -> smallvec::SmallVec<[abi::envoy_dynamic_module_type_module_buffer; 4]> {
  strs.iter().map(|s| str_to_module_buffer(s)).collect()
}

pub(crate) fn bytes_to_module_buffer(b: &[u8]) -> abi::envoy_dynamic_module_type_module_buffer {
  abi::envoy_dynamic_module_type_module_buffer {
    ptr: b.as_ptr() as *const _ as *mut _,
    length: b.len(),
  }
}

/// Host count information for a cluster at a specific priority level.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ClusterHostCount {
  /// Total number of hosts in the cluster at this priority level.
  pub total: usize,
  /// Number of healthy hosts in the cluster at this priority level.
  pub healthy: usize,
  /// Number of degraded hosts in the cluster at this priority level.
  pub degraded: usize,
}

/// The identifier for an EnvoyCounter.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[repr(transparent)]
pub struct EnvoyCounterId(pub usize);

/// The identifier for an EnvoyCounterVec.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[repr(transparent)]
pub struct EnvoyCounterVecId(pub usize);

/// The identifier for an EnvoyGauge.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[repr(transparent)]
pub struct EnvoyGaugeId(pub usize);

/// The identifier for an EnvoyGaugeVec.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[repr(transparent)]
pub struct EnvoyGaugeVecId(pub usize);

/// The identifier for an EnvoyHistogram.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[repr(transparent)]
pub struct EnvoyHistogramId(pub usize);

/// The identifier for an EnvoyHistogramVec.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[repr(transparent)]
pub struct EnvoyHistogramVecId(pub usize);

/// The identifier for a generic secret subscribed to by the module.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[repr(transparent)]
pub struct EnvoyGenericSecretId(pub usize);

impl From<envoy_dynamic_module_type_metrics_result>
  for Result<(), envoy_dynamic_module_type_metrics_result>
{
  fn from(result: envoy_dynamic_module_type_metrics_result) -> Self {
    if result == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(result)
    }
  }
}

/// NoopScheduler discards every commit. Useful as a test double when the
/// scheduler's side effects are irrelevant.
pub struct NoopScheduler;

impl bootstrap::EnvoyBootstrapExtensionConfigScheduler for NoopScheduler {
  fn commit(&self, _event_id: u64) {}
}

impl cluster::EnvoyClusterScheduler for NoopScheduler {
  fn commit(&self, _event_id: u64) {}
}

impl http::EnvoyHttpFilterConfigScheduler for NoopScheduler {
  fn commit(&self, _event_id: u64) {}
}

impl http::EnvoyHttpFilterScheduler for NoopScheduler {
  fn commit(&self, _event_id: u64) {}
}

impl listener::EnvoyListenerFilterConfigScheduler for NoopScheduler {
  fn commit(&self, _event_id: u64) {}
}

impl listener::EnvoyListenerFilterScheduler for NoopScheduler {
  fn commit(&self, _event_id: u64) {}
}

impl network::EnvoyNetworkFilterConfigScheduler for NoopScheduler {
  fn commit(&self, _event_id: u64) {}
}

impl network::EnvoyNetworkFilterScheduler for NoopScheduler {
  fn commit(&self, _event_id: u64) {}
}

impl stats_sink::EnvoyStatSinkConfigScheduler for NoopScheduler {
  fn commit(&self, _event_id: u64) {}
}

impl tls_certificate_selector::EnvoyTlsCertificateSelectorConfigScheduler for NoopScheduler {
  fn commit(&self, _event_id: u64) {}
}

/// We wrap the Box<dyn T> in another Box to be able to pass the address of the Box to C, and
/// retrieve it back when the C code calls the destroy function via [`drop_wrapped_c_void_ptr!`].
/// This is necessary because the Box<dyn T> is a fat pointer, and we can't pass it directly.
/// See https://users.rust-lang.org/t/sending-a-boxed-trait-over-ffi/21708 for the exact problem.
//
// Implementation note: this can be a simple function taking a type parameter, but we have it as
// a macro to align with the other macro drop_wrapped_c_void_ptr!.
#[macro_export]
macro_rules! wrap_into_c_void_ptr {
  ($t:expr) => {{
    let boxed = Box::new($t);
    Box::into_raw(boxed) as *const ::std::os::raw::c_void
  }};
}

/// This macro is used to drop the Box<dyn T> and the underlying object when the C code calls the
/// destroy function. This is a counterpart to [`wrap_into_c_void_ptr!`].
#[macro_export]
macro_rules! drop_wrapped_c_void_ptr {
  ($ptr:expr, $trait_:ident $(< $($args:ident),* >)?) => {{
    // `wrap_into_c_void_ptr!` made a `Box<Box<dyn T>>`, so dropping the outer box drops both.
    let outer = $ptr as *mut Box<dyn $trait_$(< $($args),* >)?>;
    unsafe { drop(Box::from_raw(outer)) }
  }};
}

/// Define an `extern "C"` FFI hook that fails closed on panic.
///
/// The body runs inside `std::panic::catch_unwind` so a panic never unwinds across the C boundary.
/// The value form requires an `on_panic` fallback that is returned when the body panics, which
/// keeps the fail-closed default explicit at every hook. The void form logs the panic and returns.
#[macro_export]
macro_rules! ffi_export {
  (
    $(#[$meta:meta])*
    fn $name:ident($($arg:ident: $arg_ty:ty),* $(,)?) -> $ret:ty $body:block
    on_panic = $default:expr $(;)?
  ) => {
    $(#[$meta])*
    #[export_name = $crate::__export_name!(stringify!($name))]
    pub extern "C" fn $name($($arg: $arg_ty),*) -> $ret {
      ::std::panic::catch_unwind(::std::panic::AssertUnwindSafe(|| $body)).unwrap_or_else(|panic| {
        $crate::log_ffi_panic(::std::stringify!($name), panic);
        $default
      })
    }
  };
  (
    $(#[$meta:meta])*
    unsafe fn $name:ident($($arg:ident: $arg_ty:ty),* $(,)?) -> $ret:ty $body:block
    on_panic = $default:expr $(;)?
  ) => {
    $(#[$meta])*
    #[export_name = $crate::__export_name!(stringify!($name))]
    pub unsafe extern "C" fn $name($($arg: $arg_ty),*) -> $ret {
      ::std::panic::catch_unwind(::std::panic::AssertUnwindSafe(|| $body)).unwrap_or_else(|panic| {
        $crate::log_ffi_panic(::std::stringify!($name), panic);
        $default
      })
    }
  };
  (
    $(#[$meta:meta])*
    fn $name:ident($($arg:ident: $arg_ty:ty),* $(,)?) $body:block
  ) => {
    $(#[$meta])*
    #[export_name = $crate::__export_name!(stringify!($name))]
    pub extern "C" fn $name($($arg: $arg_ty),*) {
      let _ = ::std::panic::catch_unwind(::std::panic::AssertUnwindSafe(|| $body)).map_err(|panic| {
        $crate::log_ffi_panic(::std::stringify!($name), panic);
      });
    }
  };
  (
    $(#[$meta:meta])*
    unsafe fn $name:ident($($arg:ident: $arg_ty:ty),* $(,)?) $body:block
  ) => {
    $(#[$meta])*
    #[export_name = $crate::__export_name!(stringify!($name))]
    pub unsafe extern "C" fn $name($($arg: $arg_ty),*) {
      let _ = ::std::panic::catch_unwind(::std::panic::AssertUnwindSafe(|| $body)).map_err(|panic| {
        $crate::log_ffi_panic(::std::stringify!($name), panic);
      });
    }
  };
}

// =============================================================================
// Network Filter Support
// =============================================================================

/// Declare the init functions for the dynamic module with network filter support only.
///
/// The first argument has [`ProgramInitFunction`] type, and it is called when the dynamic module is
/// loaded.
///
/// The second argument has [`NewNetworkFilterConfigFunction`] type, and it is called when the new
/// network filter configuration is created.
///
/// Note that if a module needs to support both HTTP and Network filters,
/// [`declare_all_init_functions`] should be used instead.
#[macro_export]
macro_rules! declare_network_filter_init_functions {
  ($f:ident, $new_network_filter_config_fn:expr) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_NETWORK_FILTER_CONFIG_FUNCTION,
          $new_network_filter_config_fn,
          "NEW_NETWORK_FILTER_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };
}

/// Declare the init functions for the dynamic module with any combination of filter types.
///
/// This macro allows a single module to provide any combination of HTTP, Network, Listener,
/// UDP Listener, Bootstrap filters, and Certificate Validators.
///
/// The first argument has [`ProgramInitFunction`] type, and it is called when the dynamic module is
/// loaded.
///
/// The remaining arguments are keyword-labeled filter config functions. Omitted filters won't be
/// registered.
/// Supported filters:
/// - `http:` — [`NewHttpFilterConfigFunction`] for HTTP filters
/// - `network:` — [`NewNetworkFilterConfigFunction`] for Network filters
/// - `listener:` — [`NewListenerFilterConfigFunction`] for Listener filters
/// - `udp_listener:` — [`NewUdpListenerFilterConfigFunction`] for UDP Listener filters
/// - `bootstrap:` — [`NewBootstrapExtensionConfigFunction`] for Bootstrap extensions
/// - `cert_validator:` — [`NewCertValidatorConfigFunction`] for TLS certificate validators
/// - `upstream_http_tcp_bridge:` — [`NewUpstreamHttpTcpBridgeConfigFunction`] for upstream HTTP TCP
///   bridges
/// - `http_per_route:` — [`NewHttpFilterPerRouteConfigFunction`] for HTTP per-route configs
/// - `load_balancer:` — [`NewLoadBalancerConfigFunction`] for load balancer policies
/// - `cluster:` — [`NewClusterConfigFunction`] for custom clusters
/// - `config_validator:` — [`NewConfigValidatorConfigFunction`] for xDS config validators
/// - `tracer:` — [`NewTracerConfigFunction`] for tracers
/// - `dns_resolver:` — [`NewDnsResolverConfigFunction`] for DNS resolvers
/// - `transport_socket:` — [`NewTransportSocketFactoryConfigFunction`] for transport sockets
/// - `access_logger:` — [`NewAccessLoggerConfigFunction`] for access loggers
/// - `formatter:` — [`NewFormatterConfigFunction`] for formatters
/// - `cluster_specifier:` — [`NewClusterSpecifierConfigFunction`] for cluster specifiers
/// - `route_specifier:` — [`NewRouteSpecifierConfigFunction`] for route specifiers
/// - `socket_interface:` — [`NewSocketInterfaceConfigFunction`] for socket interfaces
/// - `stat_sink:` — [`NewStatSinkConfigFunction`] for stats sinks
/// - `health_checker:` — [`NewHealthCheckerConfigFunction`] for health checkers
/// - `early_header_mutation:` — [`NewEarlyHeaderMutationConfigFunction`] for early header mutations
/// - `header_formatter:` — [`NewHeaderFormatterConfigFunction`] for HTTP/1 header formatters
/// - `tls_certificate_selector:` — [`NewTlsCertificateSelectorConfigFunction`] for TLS certificate
///   selectors
/// - `local_address_selector:` — [`NewLocalAddressSelectorConfigFunction`] for upstream local
///   address selectors
/// - `resource_monitor:` — [`NewResourceMonitorConfigFunction`] for resource monitors
/// - `synchronous_feedback_resource_monitor:` —
///   [`NewSynchronousFeedbackResourceMonitorConfigFunction`] for resource monitors with synchronous
///   feedback
///
/// # Examples
///
/// HTTP only:
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::*;
///
/// declare_all_init_functions!(my_program_init, http: my_new_http_filter_config_fn);
///
/// fn my_program_init() -> bool {
///   true
/// }
///
/// fn my_new_http_filter_config_fn<EC: EnvoyHttpFilterConfig, EHF: EnvoyHttpFilter>(
///   _envoy_filter_config: &mut EC,
///   _name: &str,
///   _config: &[u8],
/// ) -> Option<Box<dyn HttpFilterConfig<EHF>>> {
///   Some(Box::new(MyHttpFilterConfig {}))
/// }
///
/// struct MyHttpFilterConfig {}
///
/// impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for MyHttpFilterConfig {}
/// ```
///
/// Network + UDP Listener:
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::*;
///
/// declare_all_init_functions!(my_program_init,
///   network: my_new_network_filter_config_fn,
///   udp_listener: my_new_udp_listener_filter_config_fn,
/// );
///
/// fn my_program_init() -> bool {
///   true
/// }
///
/// fn my_new_network_filter_config_fn<EC: EnvoyNetworkFilterConfig, ENF: EnvoyNetworkFilter>(
///   _envoy_filter_config: &mut EC,
///   _name: &str,
///   _config: &[u8],
/// ) -> Option<Box<dyn NetworkFilterConfig<ENF>>> {
///   Some(Box::new(MyNetworkFilterConfig {}))
/// }
///
/// struct MyNetworkFilterConfig {}
///
/// impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for MyNetworkFilterConfig {
///   fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
///     Box::new(MyNetworkFilter {})
///   }
/// }
///
/// struct MyNetworkFilter {}
///
/// impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for MyNetworkFilter {}
///
/// fn my_new_udp_listener_filter_config_fn<
///   EC: EnvoyUdpListenerFilterConfig,
///   ELF: EnvoyUdpListenerFilter,
/// >(
///   _envoy_filter_config: &mut EC,
///   _name: &str,
///   _config: &[u8],
/// ) -> Option<Box<dyn UdpListenerFilterConfig<ELF>>> {
///   Some(Box::new(MyUdpListenerFilterConfig {}))
/// }
///
/// struct MyUdpListenerFilterConfig {}
///
/// impl<ELF: EnvoyUdpListenerFilter> UdpListenerFilterConfig<ELF> for MyUdpListenerFilterConfig {
///   fn new_udp_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn UdpListenerFilter<ELF>> {
///     Box::new(MyUdpListenerFilter {})
///   }
/// }
///
/// struct MyUdpListenerFilter {}
///
/// impl<ELF: EnvoyUdpListenerFilter> UdpListenerFilter<ELF> for MyUdpListenerFilter {}
/// ```
#[macro_export]
macro_rules! declare_all_init_functions {
  ($f:ident, $($filter_type:ident : $filter_fn:expr),+ $(,)?) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        $(
          declare_all_init_functions!(@register $filter_type : $filter_fn);
        )+
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };

  (@register http : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_HTTP_FILTER_CONFIG_FUNCTION,
      $fn,
      "NEW_HTTP_FILTER_CONFIG_FUNCTION"
    );
  };
  (@register http_per_route : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_HTTP_FILTER_PER_ROUTE_CONFIG_FUNCTION,
      $fn,
      "NEW_HTTP_FILTER_PER_ROUTE_CONFIG_FUNCTION"
    );
  };
  (@register network : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_NETWORK_FILTER_CONFIG_FUNCTION,
      $fn,
      "NEW_NETWORK_FILTER_CONFIG_FUNCTION"
    );
  };
  (@register listener : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_LISTENER_FILTER_CONFIG_FUNCTION,
      $fn,
      "NEW_LISTENER_FILTER_CONFIG_FUNCTION"
    );
  };
  (@register udp_listener : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_UDP_LISTENER_FILTER_CONFIG_FUNCTION,
      $fn,
      "NEW_UDP_LISTENER_FILTER_CONFIG_FUNCTION"
    );
  };
  (@register bootstrap : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_BOOTSTRAP_EXTENSION_CONFIG_FUNCTION,
      $fn,
      "NEW_BOOTSTRAP_EXTENSION_CONFIG_FUNCTION"
    );
  };
  (@register load_balancer : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_LOAD_BALANCER_CONFIG_FUNCTION,
      $fn,
      "NEW_LOAD_BALANCER_CONFIG_FUNCTION"
    );
  };
  (@register cluster : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_CLUSTER_CONFIG_FUNCTION,
      $fn,
      "NEW_CLUSTER_CONFIG_FUNCTION"
    );
  };
  (@register cert_validator : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_CERT_VALIDATOR_CONFIG_FUNCTION,
      $fn,
      "NEW_CERT_VALIDATOR_CONFIG_FUNCTION"
    );
  };
  (@register config_validator : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_CONFIG_VALIDATOR_CONFIG_FUNCTION,
      $fn,
      "NEW_CONFIG_VALIDATOR_CONFIG_FUNCTION"
    );
  };
  (@register upstream_http_tcp_bridge : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_UPSTREAM_HTTP_TCP_BRIDGE_CONFIG_FUNCTION,
      $fn,
      "NEW_UPSTREAM_HTTP_TCP_BRIDGE_CONFIG_FUNCTION"
    );
  };
  (@register tracer : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_TRACER_CONFIG_FUNCTION,
      $fn,
      "NEW_TRACER_CONFIG_FUNCTION"
    );
  };
  (@register dns_resolver : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_DNS_RESOLVER_CONFIG_FUNCTION,
      $fn,
      "NEW_DNS_RESOLVER_CONFIG_FUNCTION"
    );
  };
  (@register transport_socket : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_TRANSPORT_SOCKET_FACTORY_CONFIG_FUNCTION,
      $fn,
      "NEW_TRANSPORT_SOCKET_FACTORY_CONFIG_FUNCTION"
    );
  };
  (@register access_logger : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_ACCESS_LOGGER_CONFIG_FUNCTION,
      $fn,
      "NEW_ACCESS_LOGGER_CONFIG_FUNCTION"
    );
  };
  (@register formatter : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_FORMATTER_CONFIG_FUNCTION,
      $fn,
      "NEW_FORMATTER_CONFIG_FUNCTION"
    );
  };
  (@register cluster_specifier : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_CLUSTER_SPECIFIER_CONFIG_FUNCTION,
      $fn,
      "NEW_CLUSTER_SPECIFIER_CONFIG_FUNCTION"
    );
  };
  (@register route_specifier : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_ROUTE_SPECIFIER_CONFIG_FUNCTION,
      $fn,
      "NEW_ROUTE_SPECIFIER_CONFIG_FUNCTION"
    );
  };
  (@register socket_interface : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_SOCKET_INTERFACE_CONFIG_FUNCTION,
      $fn,
      "NEW_SOCKET_INTERFACE_CONFIG_FUNCTION"
    );
  };
  (@register stat_sink : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_STAT_SINK_CONFIG_FUNCTION,
      $fn,
      "NEW_STAT_SINK_CONFIG_FUNCTION"
    );
  };
  (@register health_checker : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_HEALTH_CHECKER_CONFIG_FUNCTION,
      $fn,
      "NEW_HEALTH_CHECKER_CONFIG_FUNCTION"
    );
  };
  (@register early_header_mutation : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_EARLY_HEADER_MUTATION_CONFIG_FUNCTION,
      $fn,
      "NEW_EARLY_HEADER_MUTATION_CONFIG_FUNCTION"
    );
  };
  (@register header_formatter : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_HEADER_FORMATTER_CONFIG_FUNCTION,
      $fn,
      "NEW_HEADER_FORMATTER_CONFIG_FUNCTION"
    );
  };
  (@register tls_certificate_selector : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_TLS_CERTIFICATE_SELECTOR_CONFIG_FUNCTION,
      $fn,
      "NEW_TLS_CERTIFICATE_SELECTOR_CONFIG_FUNCTION"
    );
  };
  (@register local_address_selector : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_LOCAL_ADDRESS_SELECTOR_CONFIG_FUNCTION,
      $fn,
      "NEW_LOCAL_ADDRESS_SELECTOR_CONFIG_FUNCTION"
    );
  };
  (@register resource_monitor : $fn:expr) => {
    envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
      envoy_proxy_dynamic_modules_rust_sdk::NEW_RESOURCE_MONITOR_CONFIG_FUNCTION,
      $fn,
      "NEW_RESOURCE_MONITOR_CONFIG_FUNCTION"
    );
  };
  (@register synchronous_feedback_resource_monitor : $fn:expr) => {
    $crate::set_factory_once!(
      $crate::NEW_SYNCHRONOUS_FEEDBACK_RESOURCE_MONITOR_CONFIG_FUNCTION,
      $fn,
      "NEW_SYNCHRONOUS_FEEDBACK_RESOURCE_MONITOR_CONFIG_FUNCTION"
    );
  };
}

/// The function signature for the new network filter configuration function.
///
/// This is called when a new network filter configuration is created, and it must return a new
/// [`NetworkFilterConfig`] object. Returning `None` will cause the network filter configuration to
/// be rejected.
///
/// The first argument `envoy_filter_config` is a mutable reference to an
/// [`EnvoyNetworkFilterConfig`] object that provides access to Envoy operations.
/// The second argument `name` is the name of the filter configuration as specified in the Envoy
/// config.
/// The third argument `config` is the raw configuration bytes.
pub type NewNetworkFilterConfigFunction<EC, ENF> = fn(
  envoy_filter_config: &mut EC,
  name: &str,
  config: &[u8],
) -> Option<Box<dyn NetworkFilterConfig<ENF>>>;

/// The global init function for network filter configurations. This is set via the
/// `declare_network_filter_init_functions` macro, and is not intended to be set directly.
pub static NEW_NETWORK_FILTER_CONFIG_FUNCTION: OnceLock<
  NewNetworkFilterConfigFunction<
    network::EnvoyNetworkFilterConfigImpl,
    network::EnvoyNetworkFilterImpl,
  >,
> = OnceLock::new();

// =============================================================================
// Listener Filter Support
// =============================================================================

/// Declare the init functions for the dynamic module with listener filter support only.
///
/// The first argument has [`ProgramInitFunction`] type, and it is called when the dynamic module is
/// loaded.
///
/// The second argument has [`NewListenerFilterConfigFunction`] type, and it is called when the new
/// listener filter configuration is created.
#[macro_export]
macro_rules! declare_listener_filter_init_functions {
  ($f:ident, $new_listener_filter_config_fn:expr) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_LISTENER_FILTER_CONFIG_FUNCTION,
          $new_listener_filter_config_fn,
          "NEW_LISTENER_FILTER_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };
}

/// The function signature for the new listener filter configuration function.
///
/// This is called when a new listener filter configuration is created, and it must return a new
/// [`ListenerFilterConfig`] object. Returning `None` will cause the listener filter configuration
/// to be rejected.
///
/// The first argument `envoy_filter_config` is a mutable reference to an
/// [`EnvoyListenerFilterConfig`] object that provides access to Envoy operations.
/// The second argument `name` is the name of the filter configuration as specified in the Envoy
/// config.
/// The third argument `config` is the raw configuration bytes.
pub type NewListenerFilterConfigFunction<EC, ELF> =
  fn(
    envoy_filter_config: &mut EC,
    name: &str,
    config: &[u8],
  ) -> Option<Box<dyn listener::ListenerFilterConfig<ELF>>>;

/// The global init function for listener filter configurations. This is set via the
/// `declare_listener_filter_init_functions` macro, and is not intended to be set directly.
pub static NEW_LISTENER_FILTER_CONFIG_FUNCTION: OnceLock<
  NewListenerFilterConfigFunction<
    listener::EnvoyListenerFilterConfigImpl,
    listener::EnvoyListenerFilterImpl,
  >,
> = OnceLock::new();

// =============================================================================
// UDP Listener Filter Support
// =============================================================================

/// Declare the init functions for the dynamic module with UDP listener filter support only.
///
/// The first argument has [`ProgramInitFunction`] type, and it is called when the dynamic module is
/// loaded.
///
/// The second argument has [`NewUdpListenerFilterConfigFunction`] type, and it is called when the
/// new UDP listener filter configuration is created.
#[macro_export]
macro_rules! declare_udp_listener_filter_init_functions {
  ($f:ident, $new_udp_listener_filter_config_fn:expr) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_UDP_LISTENER_FILTER_CONFIG_FUNCTION,
          $new_udp_listener_filter_config_fn,
          "NEW_UDP_LISTENER_FILTER_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };
}

/// The function signature for the new UDP listener filter configuration function.
///
/// This is called when a new UDP listener filter configuration is created, and it must return a new
/// [`UdpListenerFilterConfig`] object. Returning `None` will cause the filter configuration
/// to be rejected.
///
/// The first argument `envoy_filter_config` is a mutable reference to an
/// [`EnvoyUdpListenerFilterConfig`] object that provides access to Envoy operations.
/// The second argument `name` is the name of the filter configuration as specified in the Envoy
/// config.
/// The third argument `config` is the raw configuration bytes.
pub type NewUdpListenerFilterConfigFunction<EC, ELF> =
  fn(
    envoy_filter_config: &mut EC,
    name: &str,
    config: &[u8],
  ) -> Option<Box<dyn udp_listener::UdpListenerFilterConfig<ELF>>>;

/// The global init function for UDP listener filter configurations. This is set via the
/// `declare_udp_listener_filter_init_functions` macro, and is not intended to be set directly.
pub static NEW_UDP_LISTENER_FILTER_CONFIG_FUNCTION: OnceLock<
  NewUdpListenerFilterConfigFunction<
    udp_listener::EnvoyUdpListenerFilterConfigImpl,
    udp_listener::EnvoyUdpListenerFilterImpl,
  >,
> = OnceLock::new();

// ============================================================================
// Bootstrap Extension
// ============================================================================

/// A global variable that holds the factory function to create a new bootstrap extension config.
/// This is set by the [`declare_bootstrap_init_functions`] macro.
pub static NEW_BOOTSTRAP_EXTENSION_CONFIG_FUNCTION: OnceLock<NewBootstrapExtensionConfigFunction> =
  OnceLock::new();

/// The type of the factory function that creates a new bootstrap extension configuration.
pub type NewBootstrapExtensionConfigFunction = fn(
  &mut dyn EnvoyBootstrapExtensionConfig,
  &str,
  &[u8],
) -> Option<Box<dyn BootstrapExtensionConfig>>;

/// Declare the init functions for the bootstrap extension dynamic module.
///
/// The first argument is the program init function with [`ProgramInitFunction`] type.
/// The second argument is the factory function with [`NewBootstrapExtensionConfigFunction`] type.
///
/// # Example
///
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::*;
///
/// declare_bootstrap_init_functions!(my_program_init, my_new_bootstrap_extension_config_fn);
///
/// fn my_program_init() -> bool {
///   true
/// }
///
/// fn my_new_bootstrap_extension_config_fn(
///   _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
///   _name: &str,
///   _config: &[u8],
/// ) -> Option<Box<dyn BootstrapExtensionConfig>> {
///   Some(Box::new(MyBootstrapExtensionConfig {}))
/// }
///
/// struct MyBootstrapExtensionConfig {}
///
/// impl BootstrapExtensionConfig for MyBootstrapExtensionConfig {
///   fn new_bootstrap_extension(
///     &self,
///     _envoy_extension: &mut dyn EnvoyBootstrapExtension,
///   ) -> Box<dyn BootstrapExtension> {
///     Box::new(MyBootstrapExtension {})
///   }
/// }
///
/// struct MyBootstrapExtension {}
///
/// impl BootstrapExtension for MyBootstrapExtension {
///   fn on_server_initialized(&mut self, _envoy_extension: &mut dyn EnvoyBootstrapExtension) {
///     // Use envoy_log_info! macro for logging.
///     // envoy_log_info!("Bootstrap extension initialized!");
///   }
/// }
/// ```
#[macro_export]
macro_rules! declare_bootstrap_init_functions {
  ($f:ident, $new_bootstrap_extension_config_fn:expr) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_BOOTSTRAP_EXTENSION_CONFIG_FUNCTION,
          $new_bootstrap_extension_config_fn,
          "NEW_BOOTSTRAP_EXTENSION_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };
}

// =================================================================================================
// Access Logger Dynamic Module
// =================================================================================================

/// The function signature for creating a new access logger configuration.
///
/// The `ctx` provides access to the metrics-defining APIs that should be invoked at
/// configuration time. The `name` is the value of `logger_name` from the `dynamic_modules`
/// access-log configuration, allowing a single module to dispatch to different logger
/// implementations. Returning `None` causes Envoy to reject the access-log configuration.
pub type NewAccessLoggerConfigFunction = fn(
  ctx: &access_log::ConfigContext,
  name: &str,
  config: &[u8],
) -> Option<Box<dyn access_log::AccessLoggerConfig>>;

/// The global factory function for access logger configurations. This is set via the
/// `access_logger:` arm of [`declare_all_init_functions!`] (or the legacy
/// [`declare_access_logger!`] shim) and is not intended to be set directly.
pub static NEW_ACCESS_LOGGER_CONFIG_FUNCTION: OnceLock<NewAccessLoggerConfigFunction> =
  OnceLock::new();

// =================================================================================================
// Formatter Dynamic Module
// =================================================================================================

/// The function signature for creating a new formatter command parser configuration.
///
/// The `name` is the value of `formatter_name` from the `dynamic_modules` formatter
/// configuration, allowing a single module to dispatch to different command parser
/// implementations. The `config` is the raw bytes from the `formatter_config` field. Returning
/// `None` causes Envoy to reject the formatter configuration.
pub type NewFormatterConfigFunction =
  fn(name: &str, config: &[u8]) -> Option<Box<dyn formatter::FormatterConfig>>;

/// The global factory function for formatter command parsers. This is set via the `formatter:` arm
/// of [`declare_all_init_functions!`] (or the [`declare_formatter_init_functions!`] shim) and is
/// not intended to be set directly.
pub static NEW_FORMATTER_CONFIG_FUNCTION: OnceLock<NewFormatterConfigFunction> = OnceLock::new();

/// Declare the init functions for a formatter dynamic module.
///
/// The first argument is the program init function with [`ProgramInitFunction`] type.
/// The second argument is the factory function with [`NewFormatterConfigFunction`] type.
///
/// # Example
///
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::formatter::*;
/// use envoy_proxy_dynamic_modules_rust_sdk::*;
///
/// fn program_init() -> bool {
///   true
/// }
///
/// fn new_formatter_config(_name: &str, _config: &[u8]) -> Option<Box<dyn FormatterConfig>> {
///   None
/// }
///
/// declare_formatter_init_functions!(program_init, new_formatter_config);
/// ```
#[macro_export]
macro_rules! declare_formatter_init_functions {
  ($f:ident, $new_formatter_config_fn:expr) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_FORMATTER_CONFIG_FUNCTION,
          $new_formatter_config_fn,
          "NEW_FORMATTER_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };
}

// =================================================================================================
// Cluster Specifier Dynamic Module
// =================================================================================================

/// The function signature for creating a new cluster specifier configuration.
///
/// The `name` is the value of `specifier_name` from the `dynamic_modules` cluster specifier
/// configuration, allowing a single module to dispatch to different cluster specifier
/// implementations. The `config` is the raw bytes from the `specifier_config` field. Returning
/// `None` causes Envoy to reject the cluster specifier configuration.
pub type NewClusterSpecifierConfigFunction =
  fn(
    name: &str,
    config: &[u8],
    metrics: std::sync::Arc<dyn cluster_specifier::EnvoyClusterSpecifierMetrics>,
  ) -> Option<Box<dyn cluster_specifier::ClusterSpecifierConfig>>;

/// The global factory function for cluster specifiers. This is set via the `cluster_specifier:` arm
/// of [`declare_all_init_functions!`] (or the [`declare_cluster_specifier_init_functions!`] shim)
/// and is not intended to be set directly.
pub static NEW_CLUSTER_SPECIFIER_CONFIG_FUNCTION: OnceLock<NewClusterSpecifierConfigFunction> =
  OnceLock::new();

/// Declare the init functions for a cluster specifier dynamic module.
///
/// The first argument is the program init function with [`ProgramInitFunction`] type.
/// The second argument is the factory function with [`NewClusterSpecifierConfigFunction`] type.
///
/// # Example
///
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::cluster_specifier::*;
/// use envoy_proxy_dynamic_modules_rust_sdk::*;
///
/// fn program_init() -> bool {
///   true
/// }
///
/// fn new_cluster_specifier_config(
///   _name: &str,
///   _config: &[u8],
///   _metrics: std::sync::Arc<dyn EnvoyClusterSpecifierMetrics>,
/// ) -> Option<Box<dyn ClusterSpecifierConfig>> {
///   Some(Box::new(MyClusterSpecifierConfig {}))
/// }
///
/// struct MyClusterSpecifierConfig {}
///
/// impl ClusterSpecifierConfig for MyClusterSpecifierConfig {
///   fn on_select(&self, ctx: &mut ClusterSpecifierContext) -> bool {
///     ctx.set_cluster_name("my_cluster");
///     true
///   }
/// }
///
/// declare_cluster_specifier_init_functions!(program_init, new_cluster_specifier_config);
/// ```
#[macro_export]
macro_rules! declare_cluster_specifier_init_functions {
  ($f:ident, $new_cluster_specifier_config_fn:expr) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_CLUSTER_SPECIFIER_CONFIG_FUNCTION,
          $new_cluster_specifier_config_fn,
          "NEW_CLUSTER_SPECIFIER_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };
}

// =================================================================================================
// Route Specifier Dynamic Module
// =================================================================================================

/// The function signature for creating a new route specifier configuration.
///
/// The `name` is the value of `specifier_name` from the `dynamic_modules` route specifier
/// configuration, allowing a single module to dispatch to different route specifier
/// implementations. The `config` is the raw bytes from the `specifier_config` field. The
/// `envoy_config` handle reports what the route specifier configuration declares and defines
/// metrics. Returning `None` causes Envoy to reject the route specifier configuration.
pub type NewRouteSpecifierConfigFunction =
  fn(
    name: &str,
    config: &[u8],
    envoy_config: std::sync::Arc<dyn route_specifier::EnvoyRouteSpecifierConfig>,
  ) -> Option<Box<dyn route_specifier::RouteSpecifierConfig>>;

/// The global factory function for route specifiers. This is set via the `route_specifier:` arm of
/// [`declare_all_init_functions!`] (or the [`declare_route_specifier_init_functions!`] shim) and is
/// not intended to be set directly.
pub static NEW_ROUTE_SPECIFIER_CONFIG_FUNCTION: OnceLock<NewRouteSpecifierConfigFunction> =
  OnceLock::new();

/// Declare the init functions for a route specifier dynamic module.
///
/// The first argument is the program init function with [`ProgramInitFunction`] type.
/// The second argument is the factory function with [`NewRouteSpecifierConfigFunction`] type.
///
/// # Example
///
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::route_specifier::*;
/// use envoy_proxy_dynamic_modules_rust_sdk::*;
///
/// fn program_init() -> bool {
///   true
/// }
///
/// fn new_route_specifier_config(
///   _name: &str,
///   _config: &[u8],
///   _envoy_config: std::sync::Arc<dyn EnvoyRouteSpecifierConfig>,
/// ) -> Option<Box<dyn RouteSpecifierConfig>> {
///   Some(Box::new(MyRouteSpecifierConfig {}))
/// }
///
/// struct MyRouteSpecifierConfig {}
///
/// impl RouteSpecifierConfig for MyRouteSpecifierConfig {
///   fn on_route(&self, ctx: &mut RouteSpecifierContext) -> OnRouteStatus {
///     // With the decision left Unspecified, Envoy generates the final route from the selected
///     // template, or leaves the route the specifier was given unchanged when the identifier is
///     // not declared.
///     let _ = ctx.select_template("canary");
///     OnRouteStatus::StopIteration
///   }
/// }
///
/// declare_route_specifier_init_functions!(program_init, new_route_specifier_config);
/// ```
#[macro_export]
macro_rules! declare_route_specifier_init_functions {
  ($f:ident, $new_route_specifier_config_fn:expr) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_ROUTE_SPECIFIER_CONFIG_FUNCTION,
          $new_route_specifier_config_fn,
          "NEW_ROUTE_SPECIFIER_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };
}

/// Declare the init functions for a socket interface dynamic module.
///
/// The first argument is the program init function with [`ProgramInitFunction`] type.
/// The second argument is the factory function with [`NewSocketInterfaceConfigFunction`] type.
///
/// # Example
///
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::socket_interface::*;
/// use envoy_proxy_dynamic_modules_rust_sdk::*;
///
/// fn program_init() -> bool {
///   true
/// }
///
/// fn new_socket_interface_config(
///   _name: &str,
///   _config: &[u8],
/// ) -> Option<Box<dyn SocketInterfaceConfig>> {
///   Some(Box::new(MySocketInterfaceConfig {}))
/// }
///
/// struct MySocketInterfaceConfig {}
///
/// impl SocketInterfaceConfig for MySocketInterfaceConfig {
///   fn ip_family_supported(&self, _domain: i32) -> bool {
///     true
///   }
///   fn socket(&self, _creation: &SocketCreation) -> SocketCreationResult {
///     SocketCreationResult::Error
///   }
/// }
///
/// declare_socket_interface_init_functions!(program_init, new_socket_interface_config);
/// ```
#[macro_export]
macro_rules! declare_socket_interface_init_functions {
  ($f:ident, $new_socket_interface_config_fn:expr) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_SOCKET_INTERFACE_CONFIG_FUNCTION,
          $new_socket_interface_config_fn,
          "NEW_SOCKET_INTERFACE_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };
}

// =================================================================================================
// Socket Interface Dynamic Module
// =================================================================================================

/// The function signature for creating a new socket interface configuration.
///
/// The `name` is the value of `socket_interface_name` from the socket interface configuration,
/// allowing a single module to dispatch to different implementations. The `config` is the raw
/// bytes from the `socket_interface_config` field. Returning `None` causes Envoy to fail to
/// start.
pub type NewSocketInterfaceConfigFunction =
  fn(name: &str, config: &[u8]) -> Option<Box<dyn socket_interface::SocketInterfaceConfig>>;

/// The global factory function for socket interfaces. This is set via the `socket_interface:` arm
/// of [`declare_all_init_functions!`] and is not intended to be set directly.
pub static NEW_SOCKET_INTERFACE_CONFIG_FUNCTION: OnceLock<NewSocketInterfaceConfigFunction> =
  OnceLock::new();

// =================================================================================================
// Stats Sink Dynamic Module
// =================================================================================================

/// The function signature for creating a new stats sink.
///
/// The `name` is the value of `sink_name` from the `dynamic_modules` stats sink configuration,
/// allowing a single module to dispatch to different sink implementations. The `config` is the
/// raw bytes from the `sink_config` field. The `envoy_config` handle is used to define gauges and
/// create a [`stats_sink::EnvoyStatSinkConfigScheduler`] while the configuration is being created.
/// Returning `None` causes Envoy to reject the stats sink configuration.
pub type NewStatSinkConfigFunction = fn(
  name: &str,
  config: &[u8],
  envoy_config: &mut stats_sink::EnvoyStatSinkConfig,
) -> Option<Box<dyn stats_sink::StatSink>>;

/// The global factory function for stats sinks. This is set via the `stat_sink:` arm of
/// [`declare_all_init_functions!`] (or [`declare_stat_sink_init_functions!`]) and is not intended
/// to be set directly.
pub static NEW_STAT_SINK_CONFIG_FUNCTION: OnceLock<NewStatSinkConfigFunction> = OnceLock::new();

/// Declare the init functions for a stats sink dynamic module.
///
/// The first argument is the program init function with [`ProgramInitFunction`] type.
/// The second argument is the factory function with [`NewStatSinkConfigFunction`] type.
///
/// # Example
///
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::stats_sink::*;
/// use envoy_proxy_dynamic_modules_rust_sdk::*;
///
/// fn program_init() -> bool {
///   true
/// }
///
/// fn new_stat_sink(
///   _name: &str,
///   _config: &[u8],
///   _envoy_config: &mut EnvoyStatSinkConfig,
/// ) -> Option<Box<dyn StatSink>> {
///   Some(Box::new(MyStatSink {}))
/// }
///
/// struct MyStatSink {}
///
/// impl StatSink for MyStatSink {
///   fn on_flush(&self, _snapshot: &MetricSnapshot) {}
///   fn on_histogram_complete(&self, _name: EnvoyBuffer, _value: u64) {}
/// }
///
/// declare_stat_sink_init_functions!(program_init, new_stat_sink);
/// ```
#[macro_export]
macro_rules! declare_stat_sink_init_functions {
  ($f:ident, $new_stat_sink_config_fn:expr) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_STAT_SINK_CONFIG_FUNCTION,
          $new_stat_sink_config_fn,
          "NEW_STAT_SINK_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };
}

// =================================================================================================
// Health Checker Dynamic Module
// =================================================================================================

/// The function signature for creating a new health checker configuration.
///
/// The `name` is the value of `health_checker_name` from the `dynamic_modules` health-check
/// configuration, allowing a single module to dispatch to different health checker implementations.
/// The `config` is the raw configuration bytes. Returning `None` causes Envoy to reject the
/// health-check configuration.
pub type NewHealthCheckerConfigFunction =
  fn(name: &str, config: &[u8]) -> Option<Box<dyn health_checker::HealthCheckerConfig>>;

/// The global factory function for health checker configurations. This is set via the
/// `health_checker:` arm of [`declare_all_init_functions!`] and is not intended to be set directly.
pub static NEW_HEALTH_CHECKER_CONFIG_FUNCTION: OnceLock<NewHealthCheckerConfigFunction> =
  OnceLock::new();

// =================================================================================================
// Early Header Mutation Dynamic Module
// =================================================================================================

/// The function signature for creating a new early header mutation configuration.
///
/// The `name` is the value of `early_header_mutation_name` from the `dynamic_modules` early header
/// mutation configuration, allowing a single module to dispatch to different implementations. The
/// `config` is the raw configuration bytes. Returning `None` causes Envoy to reject the early
/// header mutation configuration.
pub type NewEarlyHeaderMutationConfigFunction =
  fn(
    name: &str,
    config: &[u8],
  ) -> Option<Box<dyn early_header_mutation::EarlyHeaderMutationConfig>>;

/// The global factory function for early header mutation configurations. This is set via the
/// `early_header_mutation:` arm of [`declare_all_init_functions!`] and is not intended to be set
/// directly.
pub static NEW_EARLY_HEADER_MUTATION_CONFIG_FUNCTION: OnceLock<
  NewEarlyHeaderMutationConfigFunction,
> = OnceLock::new();

// =================================================================================================
// Header Formatter Dynamic Module
// =================================================================================================

/// The function signature for creating a new HTTP/1 header formatter configuration.
///
/// The `name` is the value of `header_formatter_name` from the `dynamic_modules` header formatter
/// configuration, allowing a single module to dispatch to different implementations. The `config`
/// is the raw configuration bytes. Returning `None` causes Envoy to reject the header formatter
/// configuration.
pub type NewHeaderFormatterConfigFunction =
  fn(name: &str, config: &[u8]) -> Option<Box<dyn header_formatter::HeaderFormatterConfig>>;

/// The global factory function for header formatter configurations. This is set via the
/// `header_formatter:` arm of [`declare_all_init_functions!`] and is not intended to be set
/// directly.
pub static NEW_HEADER_FORMATTER_CONFIG_FUNCTION: OnceLock<NewHeaderFormatterConfigFunction> =
  OnceLock::new();

// =================================================================================================
// Cluster Dynamic Module
// =================================================================================================

/// The type of the factory function that creates a new cluster configuration.
///
/// The `envoy_cluster_metrics` parameter provides access to metric-defining and metric-recording
/// callbacks. The caller receives an `Arc` so it can be stored and used at runtime
/// (e.g., during cluster lifecycle events) for recording metrics.
pub type NewClusterConfigFunction = fn(
  name: &str,
  config: &[u8],
  envoy_cluster_metrics: std::sync::Arc<dyn cluster::EnvoyClusterMetrics>,
) -> Option<Box<dyn cluster::ClusterConfig>>;

/// Global storage for the cluster config factory function.
pub static NEW_CLUSTER_CONFIG_FUNCTION: OnceLock<NewClusterConfigFunction> = OnceLock::new();

/// Declare the init functions for the cluster dynamic module.
///
/// The first argument is the program init function with [`ProgramInitFunction`] type.
/// The second argument is the factory function with [`NewClusterConfigFunction`] type.
///
/// # Example
///
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::*;
/// use std::sync::Arc;
///
/// declare_cluster_init_functions!(my_program_init, my_new_cluster_config_fn);
///
/// fn my_program_init() -> bool {
///   true
/// }
///
/// fn my_new_cluster_config_fn(
///   _name: &str,
///   _config: &[u8],
///   envoy_cluster_metrics: Arc<dyn EnvoyClusterMetrics>,
/// ) -> Option<Box<dyn ClusterConfig>> {
///   let counter_id = envoy_cluster_metrics.define_counter("my_counter").ok()?;
///   Some(Box::new(MyClusterConfig {
///     counter_id,
///     envoy_cluster_metrics,
///   }))
/// }
///
/// struct MyClusterConfig {
///   counter_id: EnvoyCounterId,
///   envoy_cluster_metrics: Arc<dyn EnvoyClusterMetrics>,
/// }
///
/// impl ClusterConfig for MyClusterConfig {
///   fn new_cluster(&self, _envoy_cluster: &dyn EnvoyCluster) -> Box<dyn Cluster> {
///     Box::new(MyCluster {
///       counter_id: self.counter_id,
///       envoy_cluster_metrics: self.envoy_cluster_metrics.clone(),
///     })
///   }
/// }
///
/// struct MyCluster {
///   counter_id: EnvoyCounterId,
///   envoy_cluster_metrics: Arc<dyn EnvoyClusterMetrics>,
/// }
///
/// impl Cluster for MyCluster {
///   fn on_init(&mut self, envoy_cluster: &dyn EnvoyCluster) {
///     self
///       .envoy_cluster_metrics
///       .increment_counter(self.counter_id, 1)
///       .ok();
///     envoy_cluster.pre_init_complete();
///   }
///
///   fn new_load_balancer(
///     &self,
///     _envoy_lb: &dyn EnvoyClusterLoadBalancer,
///   ) -> Option<Box<dyn ClusterLb>> {
///     Some(Box::new(MyClusterLb {}))
///   }
/// }
///
/// struct MyClusterLb {}
///
/// impl ClusterLb for MyClusterLb {
///   fn choose_host(
///     &mut self,
///     _context: Option<&mut dyn ClusterLbContext>,
///     _async_completion: Box<dyn EnvoyAsyncHostSelectionComplete>,
///   ) -> HostSelectionResult {
///     HostSelectionResult::NoHost
///   }
/// }
/// ```
#[macro_export]
macro_rules! declare_cluster_init_functions {
  ($f:ident, $new_cluster_config_fn:expr) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_CLUSTER_CONFIG_FUNCTION,
          $new_cluster_config_fn,
          "NEW_CLUSTER_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };
}

// =================================================================================================
// Load Balancer Dynamic Module Support
// =================================================================================================

/// The function signature for creating a new load balancer configuration.
///
/// The `envoy_lb_config` parameter provides access to metric-defining and metric-recording
/// callbacks. The caller receives an `Arc` so it can be stored and used at runtime
/// (e.g., in `choose_host`) for recording metrics.
pub type NewLoadBalancerConfigFunction = fn(
  name: &str,
  config: &[u8],
  envoy_lb_config: std::sync::Arc<dyn load_balancer::EnvoyLbConfig>,
) -> Option<Box<dyn load_balancer::LoadBalancerConfig>>;

/// Global function for creating load balancer configurations.
pub static NEW_LOAD_BALANCER_CONFIG_FUNCTION: OnceLock<NewLoadBalancerConfigFunction> =
  OnceLock::new();

/// Declare the init functions for a load balancer dynamic module.
///
/// This macro generates the necessary `extern "C"` functions for the load balancer module.
///
/// # Example
///
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::*;
/// use std::sync::Arc;
///
/// fn program_init() -> bool {
///   true
/// }
///
/// fn new_lb_config(
///   name: &str,
///   config: &[u8],
///   envoy_lb_config: Arc<dyn EnvoyLbConfig>,
/// ) -> Option<Box<dyn LoadBalancerConfig>> {
///   let counter_id = envoy_lb_config.define_counter("my_counter").ok()?;
///   Some(Box::new(MyLbConfig {
///     counter_id,
///     envoy_lb_config,
///   }))
/// }
///
/// declare_load_balancer_init_functions!(program_init, new_lb_config);
///
/// struct MyLbConfig {
///   counter_id: EnvoyCounterId,
///   envoy_lb_config: Arc<dyn EnvoyLbConfig>,
/// }
///
/// impl LoadBalancerConfig for MyLbConfig {
///   fn new_load_balancer(&self, _envoy_lb: &dyn EnvoyLoadBalancer) -> Box<dyn LoadBalancer> {
///     Box::new(MyLoadBalancer {
///       next_index: 0,
///       counter_id: self.counter_id,
///       envoy_lb_config: self.envoy_lb_config.clone(),
///     })
///   }
/// }
///
/// struct MyLoadBalancer {
///   next_index: usize,
///   counter_id: EnvoyCounterId,
///   envoy_lb_config: Arc<dyn EnvoyLbConfig>,
/// }
///
/// impl LoadBalancer for MyLoadBalancer {
///   fn choose_host(&mut self, envoy_lb: &dyn EnvoyLoadBalancer) -> Option<HostSelection> {
///     let count = envoy_lb.get_healthy_hosts_count(0);
///     if count == 0 {
///       return None;
///     }
///     let index = self.next_index % count;
///     self.next_index += 1;
///     self
///       .envoy_lb_config
///       .increment_counter(self.counter_id, 1)
///       .ok();
///     Some(HostSelection::at_default_priority(index as u32))
///   }
/// }
/// ```
#[macro_export]
macro_rules! declare_load_balancer_init_functions {
  ($f:ident, $new_lb_config_fn:expr) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_LOAD_BALANCER_CONFIG_FUNCTION,
          $new_lb_config_fn,
          "NEW_LOAD_BALANCER_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };
}

// =============================================================================
// Certificate Validator
// =============================================================================

/// The function signature for creating a new cert validator configuration.
pub type NewCertValidatorConfigFunction =
  fn(name: &str, config: &[u8]) -> Option<Box<dyn cert_validator::CertValidatorConfig>>;

/// Global function for creating cert validator configurations.
pub static NEW_CERT_VALIDATOR_CONFIG_FUNCTION: OnceLock<NewCertValidatorConfigFunction> =
  OnceLock::new();

/// Declare the init functions for a cert validator dynamic module.
///
/// This macro generates the necessary `extern "C"` functions for the cert validator module.
///
/// # Example
///
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::cert_validator::*;
/// use envoy_proxy_dynamic_modules_rust_sdk::*;
///
/// fn program_init() -> bool {
///   true
/// }
///
/// fn new_cert_validator_config(name: &str, config: &[u8]) -> Option<Box<dyn CertValidatorConfig>> {
///   Some(Box::new(MyCertValidatorConfig {}))
/// }
///
/// declare_cert_validator_init_functions!(program_init, new_cert_validator_config);
///
/// struct MyCertValidatorConfig {}
///
/// impl CertValidatorConfig for MyCertValidatorConfig {
///   fn do_verify_cert_chain(
///     &self,
///     _envoy_cert_validator: &mut EnvoyCertValidator,
///     certs: &[&[u8]],
///     host_name: &str,
///     is_server: bool,
///   ) -> ValidationResult {
///     ValidationResult::successful()
///   }
///
///   fn get_ssl_verify_mode(&self, _handshaker_provides_certificates: bool) -> i32 {
///     0x03
///   }
///
///   fn update_digest(&self) -> &[u8] {
///     b"my_cert_validator"
///   }
/// }
/// ```
#[macro_export]
macro_rules! declare_cert_validator_init_functions {
  ($f:ident, $new_cert_validator_config_fn:expr) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_CERT_VALIDATOR_CONFIG_FUNCTION,
          $new_cert_validator_config_fn,
          "NEW_CERT_VALIDATOR_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };
}

// =============================================================================
// TLS Certificate Selector
// =============================================================================

/// The function signature for creating a new TLS certificate selector configuration.
///
/// The `name` is the value of `selector_name` from the `dynamic_modules` TLS certificate selector
/// configuration, allowing a single module to dispatch to different implementations. The `config`
/// is the raw bytes from the `selector_config` field. `is_upstream` is true when the configuration
/// is for upstream TLS contexts. The `envoy_config` handle defines and records metrics, provides
/// the dynamic certificates and signals the end of the initialization, which the listeners and
/// clusters that use the TLS context wait for. Dynamic certificates provided during this call, or
/// before `signal_init_complete`, are available to the first handshake, unless the TLS context
/// waits for its SDS validation context. Returning `None` causes Envoy to reject the TLS context
/// configuration.
pub type NewTlsCertificateSelectorConfigFunction =
  fn(
    name: &str,
    config: &[u8],
    is_upstream: bool,
    envoy_config: std::sync::Arc<dyn tls_certificate_selector::EnvoyTlsCertificateSelectorConfig>,
  ) -> Option<Box<dyn tls_certificate_selector::TlsCertificateSelectorConfig>>;

/// Global function for creating TLS certificate selector configurations.
pub static NEW_TLS_CERTIFICATE_SELECTOR_CONFIG_FUNCTION: OnceLock<
  NewTlsCertificateSelectorConfigFunction,
> = OnceLock::new();

// =================================================================================================
// Local Address Selector Dynamic Module
// =================================================================================================

/// The function signature for creating a new local address selector configuration.
///
/// The `name` is the value of `selector_name` from the `dynamic_modules` local address selector
/// configuration, allowing a single module to dispatch to different implementations. The `config`
/// is the raw bytes from the `selector_config` field. `cluster_name` is the name of the cluster
/// that the selector is created for. A selector set in the bootstrap bind config is created for
/// every cluster without its own bind config, including the xDS clusters, each with its own name.
/// Envoy calls this once per cluster on the main thread. Returning `None` causes Envoy to reject
/// the cluster.
pub type NewLocalAddressSelectorConfigFunction =
  fn(
    name: &str,
    config: &[u8],
    cluster_name: &str,
  ) -> Option<Box<dyn local_address_selector::LocalAddressSelectorConfig>>;

/// Global function for creating local address selector configurations.
pub static NEW_LOCAL_ADDRESS_SELECTOR_CONFIG_FUNCTION: OnceLock<
  NewLocalAddressSelectorConfigFunction,
> = OnceLock::new();

// =================================================================================================
// Resource Monitor Dynamic Module
// =================================================================================================

/// The function signature for creating a new resource monitor.
///
/// The `name` is the value of `resource_monitor_name` from the `dynamic_modules` resource monitor
/// configuration, allowing a single module to dispatch to different implementations. The `config`
/// is the raw bytes from the `resource_monitor_config` field. The `envoy_config` handle creates a
/// [`resource_monitor::EnvoyResourceMonitorConfigScheduler`] while the configuration is being
/// created. Returning `None` causes Envoy to fail to start.
pub type NewResourceMonitorConfigFunction =
  fn(
    name: &str,
    config: &[u8],
    envoy_config: &mut resource_monitor::EnvoyResourceMonitorConfig,
  ) -> Option<Box<dyn resource_monitor::ResourceMonitor>>;

/// The global factory function for resource monitors. This is set via the `resource_monitor:` arm
/// of [`declare_all_init_functions!`] and is not intended to be set directly.
pub static NEW_RESOURCE_MONITOR_CONFIG_FUNCTION: OnceLock<NewResourceMonitorConfigFunction> =
  OnceLock::new();

/// The function signature for creating a new resource monitor with synchronous feedback.
///
/// The `name` and `config` are the same as for [`NewResourceMonitorConfigFunction`]. The SDK calls
/// this factory first, and calls the `resource_monitor:` factory only when it returns `None`.
pub type NewSynchronousFeedbackResourceMonitorConfigFunction =
  fn(
    name: &str,
    config: &[u8],
  ) -> Option<Box<dyn resource_monitor::SynchronousFeedbackResourceMonitor>>;

/// The global factory function for resource monitors with synchronous feedback. This is set via
/// the `synchronous_feedback_resource_monitor:` arm of [`declare_all_init_functions!`] and is not
/// intended to be set directly.
pub static NEW_SYNCHRONOUS_FEEDBACK_RESOURCE_MONITOR_CONFIG_FUNCTION: OnceLock<
  NewSynchronousFeedbackResourceMonitorConfigFunction,
> = OnceLock::new();

// =============================================================================
// Config Validator
// =============================================================================

/// The function signature for creating a new xDS config validator configuration.
pub type NewConfigValidatorConfigFunction =
  fn(name: &str, config: &[u8]) -> Option<Box<dyn config_validator::ConfigValidatorConfig>>;

/// Global function for creating xDS config validator configurations.
pub static NEW_CONFIG_VALIDATOR_CONFIG_FUNCTION: OnceLock<NewConfigValidatorConfigFunction> =
  OnceLock::new();

/// Declare the init functions for a config validator dynamic module.
///
/// This macro generates the necessary `extern "C"` functions for the config validator module.
///
/// # Example
///
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::config_validator::*;
/// use envoy_proxy_dynamic_modules_rust_sdk::*;
///
/// fn program_init() -> bool {
///   true
/// }
///
/// fn new_config_validator_config(
///   name: &str,
///   config: &[u8],
/// ) -> Option<Box<dyn ConfigValidatorConfig>> {
///   Some(Box::new(MyConfigValidatorConfig {}))
/// }
///
/// declare_config_validator_init_functions!(program_init, new_config_validator_config);
///
/// struct MyConfigValidatorConfig {}
///
/// impl ConfigValidatorConfig for MyConfigValidatorConfig {
///   fn validate(
///     &self,
///     _context: &ConfigValidatorContext,
///     _type_url: &str,
///     _resources: &[ConfigValidatorResource],
///   ) -> Result<(), String> {
///     Ok(())
///   }
///
///   fn validate_delta(
///     &self,
///     _context: &ConfigValidatorContext,
///     _type_url: &str,
///     _added_resources: &[ConfigValidatorResource],
///     _removed_resources: &[&str],
///   ) -> Result<(), String> {
///     Ok(())
///   }
/// }
/// ```
#[macro_export]
macro_rules! declare_config_validator_init_functions {
  ($f:ident, $new_config_validator_config_fn:expr) => {
    #[export_name = $crate::__export_name!("envoy_dynamic_module_on_program_init")]
    pub extern "C" fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
      match ::std::panic::catch_unwind(::std::panic::AssertUnwindSafe(|| {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_CONFIG_VALIDATOR_CONFIG_FUNCTION,
          $new_config_validator_config_fn,
          "NEW_CONFIG_VALIDATOR_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      })) {
        ::std::result::Result::Ok(v) => v,
        ::std::result::Result::Err(payload) => {
          $crate::log_ffi_panic("envoy_dynamic_module_on_program_init", payload);
          ::std::ptr::null()
        },
      }
    }
  };
}

// =================================================================================================
// Upstream HTTP TCP Bridge Dynamic Module Support
// =================================================================================================

/// The type of the factory function that creates a new upstream HTTP TCP bridge configuration.
pub type NewUpstreamHttpTcpBridgeConfigFunction =
  fn(name: &str, config: &[u8]) -> Option<Box<dyn UpstreamHttpTcpBridgeConfig>>;

/// Global storage for the upstream HTTP TCP bridge config factory function.
pub static NEW_UPSTREAM_HTTP_TCP_BRIDGE_CONFIG_FUNCTION: OnceLock<
  NewUpstreamHttpTcpBridgeConfigFunction,
> = OnceLock::new();

// =================================================================================================
// Tracer Dynamic Module Support
// =================================================================================================

/// The type of the factory function that creates a new tracer configuration.
///
/// The `ctx` provides access to metrics definition and update APIs. Metrics should be defined
/// during configuration creation and the context stored for runtime metric updates.
pub type NewTracerConfigFunction =
  fn(ctx: TracerConfigContext, name: &str, config: &[u8]) -> Option<Box<dyn TracerConfig>>;

/// Global storage for the tracer config factory function.
pub static NEW_TRACER_CONFIG_FUNCTION: OnceLock<NewTracerConfigFunction> = OnceLock::new();

// =================================================================================================
// DNS Resolver Dynamic Module Support
// =================================================================================================

/// The type of the factory function that creates a new DNS resolver configuration.
///
/// The `envoy_dns_resolver_config` parameter provides access to the Envoy-side DNS resolver
/// configuration. The caller receives an `Arc` so it can be stored and used at runtime
/// (e.g., during resolution) for recording metrics.
pub type NewDnsResolverConfigFunction = fn(
  name: &str,
  config: &[u8],
  envoy_dns_resolver_config: std::sync::Arc<dyn dns_resolver::EnvoyDnsResolverConfig>,
) -> Option<Box<dyn dns_resolver::DnsResolverConfig>>;

/// Global storage for the DNS resolver config factory function.
pub static NEW_DNS_RESOLVER_CONFIG_FUNCTION: OnceLock<NewDnsResolverConfigFunction> =
  OnceLock::new();

/// Declare the init functions for a DNS resolver dynamic module.
///
/// The first argument is the program init function with [`ProgramInitFunction`] type.
/// The second argument is the factory function with [`NewDnsResolverConfigFunction`] type.
///
/// # Example
///
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::*;
/// use std::sync::Arc;
///
/// fn program_init() -> bool {
///   true
/// }
///
/// fn new_dns_resolver_config(
///   _name: &str,
///   _config: &[u8],
///   _envoy_dns_resolver_config: Arc<dyn EnvoyDnsResolverConfig>,
/// ) -> Option<Box<dyn DnsResolverConfig>> {
///   Some(Box::new(MyDnsResolverConfig {}))
/// }
///
/// declare_dns_resolver_init_functions!(program_init, new_dns_resolver_config);
///
/// struct MyDnsResolverConfig {}
///
/// impl DnsResolverConfig for MyDnsResolverConfig {
///   fn new_resolver(
///     &self,
///     envoy_callback: Arc<dyn EnvoyDnsResolverCallback>,
///   ) -> Option<Box<dyn DnsResolverInstance>> {
///     Some(Box::new(MyDnsResolver { envoy_callback }))
///   }
/// }
///
/// struct MyDnsResolver {
///   envoy_callback: Arc<dyn EnvoyDnsResolverCallback>,
/// }
///
/// impl DnsResolverInstance for MyDnsResolver {
///   fn resolve(
///     &self,
///     _dns_name: &str,
///     _lookup_family: DnsLookupFamily,
///     _query_id: u64,
///   ) -> Option<Box<dyn DnsActiveQuery>> {
///     None
///   }
/// }
/// ```
#[macro_export]
macro_rules! declare_dns_resolver_init_functions {
  ($f:ident, $new_dns_resolver_config_fn:expr) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_DNS_RESOLVER_CONFIG_FUNCTION,
          $new_dns_resolver_config_fn,
          "NEW_DNS_RESOLVER_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };
}

// =================================================================================================
// Transport Socket Dynamic Module Support
// =================================================================================================

/// The factory function signature for creating a new transport socket factory configuration.
pub type NewTransportSocketFactoryConfigFunction<ETS> =
  fn(
    name: &str,
    config: &[u8],
    is_upstream: bool,
  ) -> Option<Box<dyn transport_socket::TransportSocketFactoryConfig<ETS>>>;

/// Global storage for the transport socket factory configuration function.
pub static NEW_TRANSPORT_SOCKET_FACTORY_CONFIG_FUNCTION: OnceLock<
  NewTransportSocketFactoryConfigFunction<EnvoyTransportSocketImpl>,
> = OnceLock::new();

/// Declare the init functions for a transport socket dynamic module.
///
/// The first argument is the program init function with [`ProgramInitFunction`] type.
/// The second argument is the factory function with
/// [`NewTransportSocketFactoryConfigFunction`] type.
///
/// # Example
///
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::*;
///
/// fn program_init() -> bool {
///   true
/// }
///
/// fn new_transport_socket_factory_config(
///   _name: &str,
///   _config: &[u8],
///   _is_upstream: bool,
/// ) -> Option<Box<dyn TransportSocketFactoryConfig<EnvoyTransportSocketImpl>>> {
///   None
/// }
///
/// declare_transport_socket_init_functions!(program_init, new_transport_socket_factory_config);
/// ```
#[macro_export]
macro_rules! declare_transport_socket_init_functions {
  ($f:ident, $new_transport_socket_factory_config_fn:expr) => {
    $crate::ffi_export! {
      fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
        envoy_proxy_dynamic_modules_rust_sdk::set_factory_once!(
          envoy_proxy_dynamic_modules_rust_sdk::NEW_TRANSPORT_SOCKET_FACTORY_CONFIG_FUNCTION,
          $new_transport_socket_factory_config_fn,
          "NEW_TRANSPORT_SOCKET_FACTORY_CONFIG_FUNCTION"
        );
        if ($f()) {
          envoy_proxy_dynamic_modules_rust_sdk::abi::envoy_dynamic_modules_abi_version.as_ptr()
            as *const ::std::os::raw::c_char
        } else {
          ::std::ptr::null()
        }
      }
      on_panic = ::std::ptr::null()
    }
  };
}
