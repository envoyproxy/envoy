//! Resource monitor support for dynamic modules.
//!
//! A resource monitor reports to the overload manager the pressure of a resource, which is the
//! ratio of its usage to its limit. Register a factory through the `resource_monitor:` arm of
//! [`crate::declare_all_init_functions!`] and return a [`ResourceMonitor`] from it. A factory
//! registered through the `synchronous_feedback_resource_monitor:` arm returns a
//! [`SynchronousFeedbackResourceMonitor`] instead.

use crate::{
  abi,
  ffi_export,
  EnvoyBuffer,
  NewResourceMonitorConfigFunction,
  NewSynchronousFeedbackResourceMonitorConfigFunction,
};
#[cfg(any(test, feature = "mock"))]
use mockall::*;
use std::cell::Cell;
use std::ffi::c_void;
use std::ptr;
use std::sync::atomic::{AtomicU64, Ordering};

thread_local! {
  // Set on the thread that creates the monitors, which is Envoy's main thread. Has no destructor,
  // so that reading it never registers one.
  static ON_MONITOR_CONFIG_THREAD: Cell<bool> = const { Cell::new(false) };
}

/// The outcome of [`ResourceMonitor::update_resource_usage`].
#[derive(Debug, Clone, Copy, PartialEq)]
pub enum ResourceMonitorUpdate {
  /// The pressure of the resource, which is the ratio of its usage to its limit. Envoy treats a
  /// value above 1 as 1, and a negative or non-finite value as a failed update.
  Pressure(f64),
  /// The update failed. The overload manager counts it in the `failed_updates` statistic of the
  /// resource and keeps acting on the last reported pressure.
  Failure,
  /// The module reports the outcome later with
  /// [`EnvoyResourceMonitorConfigScheduler::report_resource_usage`] or
  /// [`EnvoyResourceMonitorConfigScheduler::report_failure`]. Envoy does not time out a pending
  /// update.
  Pending,
}

/// A resource monitor implemented by a dynamic module.
///
/// A single instance is created per resource monitor configuration. Its methods run on the main
/// thread, so they must not block. Resource cleanup belongs in a [`Drop`] implementation, which
/// must stop the threads that the monitor started, since the module may be unloaded once it
/// returns. In validation mode, its [`Drop`] must not call [`crate::get_server_concurrency`] or
/// [`crate::is_validation_mode`].
pub trait ResourceMonitor: Send + Sync {
  /// Called at each refresh interval of the overload manager to get the pressure of the resource.
  ///
  /// While an update is pending, the overload manager skips the following refreshes of the
  /// resource and counts them in the `skipped_updates` statistic of the resource.
  fn update_resource_usage(&self) -> ResourceMonitorUpdate;
}

/// A resource monitor that the load shed points with a trigger on the resource ask for the
/// pressure each time they decide whether to shed load.
///
/// A single instance is created per resource monitor configuration. Its methods run concurrently on
/// any thread, so they must be thread-safe and must not block. The overload manager also gets the
/// pressure from [`SynchronousFeedbackResourceMonitor::resource_usage`] at each refresh interval.
///
/// Resource cleanup belongs in a [`Drop`] implementation, which must stop the threads that the
/// monitor started, since the module may be unloaded once it returns. At shutdown, a load shed
/// point with a trigger on the resource keeps the monitor alive until after the worker threads
/// have stopped and the bootstrap extensions have been destroyed. In that case and in validation
/// mode, its [`Drop`] must not call [`crate::get_server_concurrency`] or
/// [`crate::is_validation_mode`].
pub trait SynchronousFeedbackResourceMonitor: Send + Sync {
  /// Returns the pressure of the resource, which is the ratio of its usage to its limit. Envoy
  /// treats a negative or NaN pressure as 0, and a pressure above 1 as 1.
  ///
  /// When this method panics, Envoy gets the pressure that the most recent call on Envoy's main
  /// thread returned, which Envoy makes at each refresh of the overload manager, or 0 before such
  /// a call returns. That pressure stays in effect until a call returns again.
  fn resource_usage(&self) -> f64;

  /// Called when a load shed point with a trigger on the resource decides not to shed load, with
  /// the name of the load shed point. The default implementation does nothing.
  fn on_load_accepted(&self, _load_shed_point_name: EnvoyBuffer<'_>) {}
}

/// The resource monitor that a module configuration holds.
pub(crate) enum ModuleResourceMonitor {
  Refresh(Box<dyn ResourceMonitor>),
  SynchronousFeedback {
    monitor: Box<dyn SynchronousFeedbackResourceMonitor>,
    /// The bits of the `f64` pressure that `monitor` last returned on the main thread, which a
    /// panic reports again.
    last_resource_pressure_bits: AtomicU64,
  },
}

impl ModuleResourceMonitor {
  pub(crate) fn new_synchronous_feedback(
    monitor: Box<dyn SynchronousFeedbackResourceMonitor>,
  ) -> Self {
    ON_MONITOR_CONFIG_THREAD.with(|on_config_thread| on_config_thread.set(true));
    Self::SynchronousFeedback {
      monitor,
      last_resource_pressure_bits: AtomicU64::new(0.0f64.to_bits()),
    }
  }
}

/// The Envoy-side resource monitor configuration handle backed by an opaque Envoy pointer.
///
/// It is passed to the `resource_monitor:` factory of [`crate::declare_all_init_functions!`], which
/// runs on the main thread.
pub struct EnvoyResourceMonitorConfig {
  raw_ptr: abi::envoy_dynamic_module_type_resource_monitor_config_envoy_ptr,
}

impl EnvoyResourceMonitorConfig {
  /// Wraps the opaque configuration handle passed by Envoy. Used internally by the SDK.
  ///
  /// # Safety
  ///
  /// `raw_ptr` must be the configuration pointer that Envoy passed to the running event hook, and
  /// the returned value must not outlive that hook.
  #[doc(hidden)]
  pub unsafe fn new(
    raw_ptr: abi::envoy_dynamic_module_type_resource_monitor_config_envoy_ptr,
  ) -> Self {
    Self { raw_ptr }
  }

  /// Creates a scheduler that reports the outcome of a pending update from any thread.
  ///
  /// This must only be called on the main thread, e.g. during the resource monitor config creation
  /// or from the main thread hooks. Only the returned scheduler can be used from any thread.
  #[must_use]
  pub fn new_config_scheduler(&self) -> impl EnvoyResourceMonitorConfigScheduler + 'static {
    let scheduler_ptr = unsafe {
      abi::envoy_dynamic_module_callback_resource_monitor_config_scheduler_new(self.raw_ptr)
    };
    EnvoyResourceMonitorConfigSchedulerImpl {
      raw_ptr: scheduler_ptr,
    }
  }

  fn enable_synchronous_feedback(&mut self) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_resource_monitor_config_enable_synchronous_feedback(
        self.raw_ptr,
      )
    }
  }
}

/// This represents a thread-safe object that reports the outcome of a pending update from any
/// thread.
///
/// Envoy applies each report on the main thread to the update that is pending then, and drops it
/// if no update is pending or the resource monitor is destroyed or the server shuts down first. It
/// is created by [`EnvoyResourceMonitorConfig::new_config_scheduler`] and releases the Envoy-side
/// resource when dropped.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyResourceMonitorConfigScheduler: Send + Sync {
  /// Reports the pressure of the resource for the pending update. Envoy treats a value above 1 as
  /// 1, and a negative or non-finite value as a failed update.
  fn report_resource_usage(&self, resource_pressure: f64);

  /// Reports that the pending update failed.
  fn report_failure(&self);
}

/// This implements the [`EnvoyResourceMonitorConfigScheduler`] trait with the given raw pointer to
/// the Envoy resource monitor configuration scheduler object.
struct EnvoyResourceMonitorConfigSchedulerImpl {
  raw_ptr: abi::envoy_dynamic_module_type_resource_monitor_config_scheduler_module_ptr,
}

// SAFETY: the scheduler wraps an opaque handle to the Envoy-side scheduler. Its reports and its
// delete() are safe to call from any thread, and concurrent reports are data-race-free, by ABI
// contract.
unsafe impl Send for EnvoyResourceMonitorConfigSchedulerImpl {}
unsafe impl Sync for EnvoyResourceMonitorConfigSchedulerImpl {}

impl Drop for EnvoyResourceMonitorConfigSchedulerImpl {
  fn drop(&mut self) {
    unsafe {
      abi::envoy_dynamic_module_callback_resource_monitor_config_scheduler_delete(self.raw_ptr);
    }
  }
}

impl EnvoyResourceMonitorConfigScheduler for EnvoyResourceMonitorConfigSchedulerImpl {
  fn report_resource_usage(&self, resource_pressure: f64) {
    unsafe {
      abi::envoy_dynamic_module_callback_resource_monitor_config_scheduler_report_resource_usage(
        self.raw_ptr,
        resource_pressure,
      );
    }
  }

  fn report_failure(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_resource_monitor_config_scheduler_report_failure(
        self.raw_ptr,
      );
    }
  }
}

// Implement the trait for the boxed form too so a boxed scheduler can be used where the trait is
// expected.
impl EnvoyResourceMonitorConfigScheduler for Box<dyn EnvoyResourceMonitorConfigScheduler> {
  fn report_resource_usage(&self, resource_pressure: f64) {
    (**self).report_resource_usage(resource_pressure);
  }

  fn report_failure(&self) {
    (**self).report_failure();
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_resource_monitor_config_new(
    config_envoy_ptr: abi::envoy_dynamic_module_type_resource_monitor_config_envoy_ptr,
    name: abi::envoy_dynamic_module_type_envoy_buffer,
    config: abi::envoy_dynamic_module_type_envoy_buffer,
  ) -> *const c_void {
    // SAFETY: `name` is a protobuf string (UTF-8 by contract) and `config` is opaque bytes. The
    // helpers tolerate `(nullptr, 0)` empty inputs and substitute `U+FFFD` for malformed UTF-8.
    let name_str =
      unsafe { crate::ffi_helpers::str_lossy_from_raw(name.ptr as *const u8, name.length) };
    let config_bytes = unsafe {
      crate::ffi_helpers::slice_from_raw_or_empty(config.ptr as *const u8, config.length)
    };
    // SAFETY: `config_envoy_ptr` is the pointer Envoy passed to this hook, and the handle is only
    // lent to the factory for the duration of the hook.
    let mut envoy_config = unsafe { EnvoyResourceMonitorConfig::new(config_envoy_ptr) };
    envoy_dynamic_module_on_resource_monitor_config_new_impl(
      name_str.as_ref(),
      config_bytes,
      &mut envoy_config,
      crate::NEW_RESOURCE_MONITOR_CONFIG_FUNCTION.get(),
      crate::NEW_SYNCHRONOUS_FEEDBACK_RESOURCE_MONITOR_CONFIG_FUNCTION.get(),
    )
  }
  on_panic = ptr::null()
}

/// Testable wrapper for [`envoy_dynamic_module_on_resource_monitor_config_new`].
///
/// The FFI entry point extracts the inputs and resolves the registered factories. This function
/// asks the synchronous feedback factory first, and performs the `Option`-to-pointer conversion
/// that unit tests can drive directly.
pub fn envoy_dynamic_module_on_resource_monitor_config_new_impl(
  name: &str,
  config: &[u8],
  envoy_config: &mut EnvoyResourceMonitorConfig,
  new_fn: Option<&NewResourceMonitorConfigFunction>,
  new_synchronous_feedback_fn: Option<&NewSynchronousFeedbackResourceMonitorConfigFunction>,
) -> *const c_void {
  if let Some(monitor) = new_synchronous_feedback_fn.and_then(|factory| factory(name, config)) {
    if !envoy_config.enable_synchronous_feedback() {
      return ptr::null();
    }
    return crate::wrap_into_c_void_ptr!(ModuleResourceMonitor::new_synchronous_feedback(monitor));
  }
  match new_fn.and_then(|factory| factory(name, config, envoy_config)) {
    Some(monitor) => crate::wrap_into_c_void_ptr!(ModuleResourceMonitor::Refresh(monitor)),
    None => ptr::null(),
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_resource_monitor_config_destroy(
    config_ptr: *const c_void,
  ) {
    drop(Box::from_raw(config_ptr as *mut ModuleResourceMonitor));
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_resource_monitor_update_resource_usage(
    _config_envoy_ptr: abi::envoy_dynamic_module_type_resource_monitor_config_envoy_ptr,
    config_ptr: *const c_void,
    resource_pressure: *mut f64,
  ) -> abi::envoy_dynamic_module_type_resource_monitor_update_status {
    // Envoy does not call this hook for a monitor with synchronous feedback.
    let ModuleResourceMonitor::Refresh(monitor) = &*(config_ptr as *const ModuleResourceMonitor)
    else {
      return abi::envoy_dynamic_module_type_resource_monitor_update_status::Failure;
    };
    match monitor.update_resource_usage() {
      ResourceMonitorUpdate::Pressure(pressure) => {
        *resource_pressure = pressure;
        abi::envoy_dynamic_module_type_resource_monitor_update_status::Success
      },
      ResourceMonitorUpdate::Failure => {
        abi::envoy_dynamic_module_type_resource_monitor_update_status::Failure
      },
      ResourceMonitorUpdate::Pending => {
        abi::envoy_dynamic_module_type_resource_monitor_update_status::Pending
      },
    }
  }
  on_panic = abi::envoy_dynamic_module_type_resource_monitor_update_status::Failure
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_resource_monitor_get_resource_usage(
    config_ptr: *const c_void,
  ) -> f64 {
    // Envoy only calls this hook for a monitor with synchronous feedback.
    match &*(config_ptr as *const ModuleResourceMonitor) {
      ModuleResourceMonitor::SynchronousFeedback {
        monitor,
        last_resource_pressure_bits,
      } => {
        let resource_pressure = monitor.resource_usage();
        // Every worker calls this on each load shed decision, so only the main thread, which calls
        // it at each refresh, writes the shared value.
        if ON_MONITOR_CONFIG_THREAD.with(Cell::get) {
          last_resource_pressure_bits.store(resource_pressure.to_bits(), Ordering::Relaxed);
        }
        resource_pressure
      },
      ModuleResourceMonitor::Refresh(_) => 0.0,
    }
  }
  // Envoy reads 0 as no pressure, which would release every trigger and overload action on the
  // resource, so a panic keeps the last pressure, as a failed refresh does, though Envoy cannot
  // count it as a failed update.
  on_panic = match &*(config_ptr as *const ModuleResourceMonitor) {
    ModuleResourceMonitor::SynchronousFeedback {
      last_resource_pressure_bits,
      ..
    } => f64::from_bits(last_resource_pressure_bits.load(Ordering::Relaxed)),
    ModuleResourceMonitor::Refresh(_) => 0.0,
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_resource_monitor_load_accepted(
    config_ptr: *const c_void,
    load_shed_point_name: abi::envoy_dynamic_module_type_envoy_buffer,
  ) {
    // Envoy only calls this hook for a monitor with synchronous feedback.
    if let ModuleResourceMonitor::SynchronousFeedback { monitor, .. } =
      &*(config_ptr as *const ModuleResourceMonitor)
    {
      monitor.on_load_accepted(EnvoyBuffer::new_from_raw(
        load_shed_point_name.ptr as *const u8,
        load_shed_point_name.length,
      ));
    }
  }
}
