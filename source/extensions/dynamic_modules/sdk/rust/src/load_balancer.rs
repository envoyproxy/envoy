use crate::{
  abi,
  bytes_to_module_buffer,
  drop_wrapped_c_void_ptr,
  ffi_export,
  str_to_module_buffer,
  strs_to_module_buffers,
  wrap_into_c_void_ptr,
  EnvoyBuffer,
  EnvoyCounterId,
  EnvoyCounterVecId,
  EnvoyGaugeId,
  EnvoyGaugeVecId,
  EnvoyHistogramId,
  EnvoyHistogramVecId,
  NEW_LOAD_BALANCER_CONFIG_FUNCTION,
};
#[cfg(any(test, feature = "mock"))]
use mockall::*;
use std::sync::Arc;

/// Trait for interacting with the Envoy load balancer and its context.
///
/// This trait provides access to both cluster/host information and request context.
/// The cluster/host methods are always available, while the context methods are only
/// valid during the [`LoadBalancer::choose_host`] callback.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyLoadBalancer {
  /// Returns the cluster name, or `None` if the name is empty.
  fn get_cluster_name<'a>(&'a self) -> Option<EnvoyBuffer<'a>>;

  /// Returns the number of all hosts at a given priority.
  fn get_hosts_count(&self, priority: u32) -> usize;

  /// Returns the number of healthy hosts at a given priority.
  fn get_healthy_hosts_count(&self, priority: u32) -> usize;

  /// Returns the number of degraded hosts at a given priority.
  fn get_degraded_hosts_count(&self, priority: u32) -> usize;

  /// Returns the number of priority levels.
  fn get_priority_set_size(&self) -> usize;

  /// Returns the address of a healthy host by index at a given priority.
  fn get_healthy_host_address<'a>(&'a self, priority: u32, index: usize)
    -> Option<EnvoyBuffer<'a>>;

  /// Returns the weight of a healthy host by index at a given priority.
  fn get_healthy_host_weight(&self, priority: u32, index: usize) -> u32;

  /// Returns the value of a per-host stat for a host by index within the healthy hosts at a given
  /// priority, the index space of `HostSelection::index`. Returns 0 when the priority or index is
  /// out of range, which reads the same as a stat of 0.
  fn get_healthy_host_stat(
    &self,
    priority: u32,
    index: usize,
    stat: abi::envoy_dynamic_module_type_host_stat,
  ) -> u64;

  /// Returns the health status of a host by index within all hosts at a given priority.
  fn get_host_health(
    &self,
    priority: u32,
    index: usize,
  ) -> abi::envoy_dynamic_module_type_host_health;

  /// Looks up a host by its address string across all priorities and returns its health status.
  /// This uses the cross-priority host map internally instead of requiring iteration through all
  /// hosts by index.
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

  // -------------------------------------------------------------------------
  // Member update methods are only valid during on_host_membership_update callback.
  // -------------------------------------------------------------------------

  /// Returns the address of an added or removed host during on_host_membership_update.
  /// If `is_added` is true, returns the address of the added host at the given index.
  /// If `is_added` is false, returns the address of the removed host at the given index.
  /// Only valid during on_host_membership_update callback.
  fn get_member_update_host_address(&self, index: usize, is_added: bool) -> Option<String>;

  // -------------------------------------------------------------------------
  // Context methods are only valid during choose_host callback.
  // -------------------------------------------------------------------------

  /// Returns whether the context is available.
  /// Context methods will return default values if this returns false.
  fn has_context(&self) -> bool;

  /// Computes a hash key for consistent hashing from the request context.
  /// Only valid during choose_host callback.
  fn context_compute_hash_key(&self) -> Option<u64>;

  /// Returns the number of downstream request headers.
  /// Only valid during choose_host callback.
  fn context_get_downstream_headers_size(&self) -> usize;

  /// Returns all downstream request headers as a vector of borrowed (key, value) pairs.
  ///
  /// Returns an empty vector if no headers are available.
  /// Only valid during choose_host callback.
  fn context_get_downstream_headers<'a>(&'a self) -> Vec<(EnvoyBuffer<'a>, EnvoyBuffer<'a>)>;

  /// Returns a downstream request header value by key and index.
  ///
  /// Since a header key can have multiple values, the `index` parameter selects a specific value.
  /// Returns `Some((value, total_count))` where `total_count` is the number of values for the key,
  /// or `None` if the header was not found at the given index.
  /// Only valid during choose_host callback.
  fn context_get_downstream_header<'a>(
    &'a self,
    key: &str,
    index: usize,
  ) -> Option<(EnvoyBuffer<'a>, usize)>;

  /// Returns the maximum number of times host selection should be retried if the chosen host
  /// is rejected by [`context_should_select_another_healthy_host`] or
  /// [`context_should_select_another_host`]. Built-in load balancers use this value as the upper
  /// bound of a retry loop during host selection.
  /// Only valid during choose_host callback.
  fn context_get_host_selection_retry_count(&self) -> u32;

  /// Checks whether the load balancer should reject the given host and retry selection.
  /// This is used during retries to avoid selecting hosts that were already attempted.
  /// The host is identified by priority and index within all hosts at that priority, which is
  /// not the index `choose_host` returns. Use [`context_should_select_another_healthy_host`] to
  /// check the host `choose_host` is about to return.
  /// Only valid during choose_host callback.
  fn context_should_select_another_host(&self, priority: u32, index: usize) -> bool;

  /// Checks whether the load balancer should reject the given host and retry selection, for a
  /// host identified by priority and index within the healthy hosts at that priority, the index
  /// `choose_host` returns. Returns false if the priority or index is out of range.
  /// Only valid during choose_host callback.
  fn context_should_select_another_healthy_host(&self, priority: u32, index: usize) -> bool;

  /// Returns the override host address and strict mode flag from the context. Override host
  /// allows upstream filters to direct the load balancer to prefer a specific host by address.
  /// Returns `Some((address, strict))` if an override host is set, `None` otherwise. When
  /// `strict` is true, the load balancer should return no host if the override is not valid.
  /// Only valid during choose_host callback.
  fn context_get_override_host<'a>(&'a self) -> Option<(EnvoyBuffer<'a>, bool)>;
}

/// Implementation of EnvoyLoadBalancer that calls into the Envoy ABI.
pub struct EnvoyLoadBalancerImpl {
  lb_ptr: abi::envoy_dynamic_module_type_lb_envoy_ptr,
  context_ptr: abi::envoy_dynamic_module_type_lb_context_envoy_ptr,
}

impl EnvoyLoadBalancerImpl {
  /// Creates a new EnvoyLoadBalancerImpl with both LB and context pointers.
  pub fn new(
    lb_ptr: abi::envoy_dynamic_module_type_lb_envoy_ptr,
    context_ptr: abi::envoy_dynamic_module_type_lb_context_envoy_ptr,
  ) -> Self {
    Self {
      lb_ptr,
      context_ptr,
    }
  }
}

impl EnvoyLoadBalancer for EnvoyLoadBalancerImpl {
  fn get_cluster_name(&self) -> Option<EnvoyBuffer<'_>> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    unsafe {
      abi::envoy_dynamic_module_callback_lb_get_cluster_name(self.lb_ptr, &mut result);
      if !result.ptr.is_null() && result.length > 0 {
        Some(EnvoyBuffer::new_from_raw(
          result.ptr as *const u8,
          result.length,
        ))
      } else {
        None
      }
    }
  }

  fn get_hosts_count(&self, priority: u32) -> usize {
    unsafe { abi::envoy_dynamic_module_callback_lb_get_hosts_count(self.lb_ptr, priority) }
  }

  fn get_healthy_hosts_count(&self, priority: u32) -> usize {
    unsafe { abi::envoy_dynamic_module_callback_lb_get_healthy_hosts_count(self.lb_ptr, priority) }
  }

  fn get_degraded_hosts_count(&self, priority: u32) -> usize {
    unsafe { abi::envoy_dynamic_module_callback_lb_get_degraded_hosts_count(self.lb_ptr, priority) }
  }

  fn get_priority_set_size(&self) -> usize {
    unsafe { abi::envoy_dynamic_module_callback_lb_get_priority_set_size(self.lb_ptr) }
  }

  fn get_healthy_host_address(&self, priority: u32, index: usize) -> Option<EnvoyBuffer<'_>> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let found = unsafe {
      abi::envoy_dynamic_module_callback_lb_get_healthy_host_address(
        self.lb_ptr,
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
      abi::envoy_dynamic_module_callback_lb_get_healthy_host_weight(self.lb_ptr, priority, index)
    }
  }

  fn get_healthy_host_stat(
    &self,
    priority: u32,
    index: usize,
    stat: abi::envoy_dynamic_module_type_host_stat,
  ) -> u64 {
    unsafe {
      abi::envoy_dynamic_module_callback_lb_get_healthy_host_stat(
        self.lb_ptr,
        priority,
        index,
        stat,
      )
    }
  }

  fn get_host_health(
    &self,
    priority: u32,
    index: usize,
  ) -> abi::envoy_dynamic_module_type_host_health {
    unsafe { abi::envoy_dynamic_module_callback_lb_get_host_health(self.lb_ptr, priority, index) }
  }

  fn get_host_health_by_address(
    &self,
    address: &str,
  ) -> Option<abi::envoy_dynamic_module_type_host_health> {
    let address_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: address.as_ptr() as *const _,
      length: address.len(),
    };
    let mut health: abi::envoy_dynamic_module_type_host_health =
      abi::envoy_dynamic_module_type_host_health::Unhealthy;
    let found = unsafe {
      abi::envoy_dynamic_module_callback_lb_get_host_health_by_address(
        self.lb_ptr,
        address_buf,
        &mut health,
      )
    };
    if found {
      Some(health)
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
      abi::envoy_dynamic_module_callback_lb_get_host_address(
        self.lb_ptr,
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
    unsafe { abi::envoy_dynamic_module_callback_lb_get_host_weight(self.lb_ptr, priority, index) }
  }

  fn get_host_stat(
    &self,
    priority: u32,
    index: usize,
    stat: abi::envoy_dynamic_module_type_host_stat,
  ) -> u64 {
    unsafe {
      abi::envoy_dynamic_module_callback_lb_get_host_stat(self.lb_ptr, priority, index, stat)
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
      abi::envoy_dynamic_module_callback_lb_get_host_locality(
        self.lb_ptr,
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
      abi::envoy_dynamic_module_callback_lb_set_host_data(self.lb_ptr, priority, index, data)
    }
  }

  fn get_host_data(&self, priority: u32, index: usize) -> Option<usize> {
    let mut data: usize = 0;
    let found = unsafe {
      abi::envoy_dynamic_module_callback_lb_get_host_data(self.lb_ptr, priority, index, &mut data)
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
    let filter_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: filter_name.as_ptr() as *const _,
      length: filter_name.len(),
    };
    let key_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: key.as_ptr() as *const _,
      length: key.len(),
    };
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let found = unsafe {
      abi::envoy_dynamic_module_callback_lb_get_host_metadata_string(
        self.lb_ptr,
        priority,
        index,
        filter_buf,
        key_buf,
        &mut result,
      )
    };
    if found && !result.ptr.is_null() && result.length > 0 {
      unsafe {
        Some(
          crate::ffi_helpers::str_lossy_from_raw(result.ptr as *const u8, result.length)
            .into_owned(),
        )
      }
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
    let filter_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: filter_name.as_ptr() as *const _,
      length: filter_name.len(),
    };
    let key_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: key.as_ptr() as *const _,
      length: key.len(),
    };
    let mut result: f64 = 0.0;
    let found = unsafe {
      abi::envoy_dynamic_module_callback_lb_get_host_metadata_number(
        self.lb_ptr,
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
    let filter_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: filter_name.as_ptr() as *const _,
      length: filter_name.len(),
    };
    let key_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: key.as_ptr() as *const _,
      length: key.len(),
    };
    let mut result: bool = false;
    let found = unsafe {
      abi::envoy_dynamic_module_callback_lb_get_host_metadata_bool(
        self.lb_ptr,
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
    unsafe { abi::envoy_dynamic_module_callback_lb_get_locality_count(self.lb_ptr, priority) }
  }

  fn get_locality_host_count(&self, priority: u32, locality_index: usize) -> usize {
    unsafe {
      abi::envoy_dynamic_module_callback_lb_get_locality_host_count(
        self.lb_ptr,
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
      abi::envoy_dynamic_module_callback_lb_get_locality_host_address(
        self.lb_ptr,
        priority,
        locality_index,
        host_index,
        &mut result,
      )
    };
    if found && !result.ptr.is_null() && result.length > 0 {
      unsafe {
        Some(
          crate::ffi_helpers::str_lossy_from_raw(result.ptr as *const u8, result.length)
            .into_owned(),
        )
      }
    } else {
      None
    }
  }

  fn get_locality_weight(&self, priority: u32, locality_index: usize) -> u32 {
    unsafe {
      abi::envoy_dynamic_module_callback_lb_get_locality_weight(
        self.lb_ptr,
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
      abi::envoy_dynamic_module_callback_lb_get_member_update_host_address(
        self.lb_ptr,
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

  fn has_context(&self) -> bool {
    !self.context_ptr.is_null()
  }

  fn context_compute_hash_key(&self) -> Option<u64> {
    if self.context_ptr.is_null() {
      return None;
    }
    let mut hash: u64 = 0;
    let found = unsafe {
      abi::envoy_dynamic_module_callback_lb_context_compute_hash_key(self.context_ptr, &mut hash)
    };
    if found {
      Some(hash)
    } else {
      None
    }
  }

  fn context_get_downstream_headers_size(&self) -> usize {
    if self.context_ptr.is_null() {
      return 0;
    }
    unsafe {
      abi::envoy_dynamic_module_callback_lb_context_get_downstream_headers_size(self.context_ptr)
    }
  }

  fn context_get_downstream_headers(&self) -> Vec<(EnvoyBuffer<'_>, EnvoyBuffer<'_>)> {
    if self.context_ptr.is_null() {
      return Vec::default();
    }
    crate::utility::collect_headers(
      || self.context_get_downstream_headers_size(),
      |headers| unsafe {
        abi::envoy_dynamic_module_callback_lb_context_get_downstream_headers(
          self.context_ptr,
          headers,
        )
      },
    )
  }

  fn context_get_downstream_header(
    &self,
    key: &str,
    index: usize,
  ) -> Option<(EnvoyBuffer<'_>, usize)> {
    if self.context_ptr.is_null() {
      return None;
    }
    let key_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: key.as_ptr() as *const _,
      length: key.len(),
    };
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let mut count: usize = 0;
    let found = unsafe {
      abi::envoy_dynamic_module_callback_lb_context_get_downstream_header(
        self.context_ptr,
        key_buf,
        &mut result,
        index,
        &mut count,
      )
    };
    if found {
      Some((
        unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const u8, result.length) },
        count,
      ))
    } else {
      None
    }
  }

  fn context_get_host_selection_retry_count(&self) -> u32 {
    if self.context_ptr.is_null() {
      return 0;
    }
    unsafe {
      abi::envoy_dynamic_module_callback_lb_context_get_host_selection_retry_count(self.context_ptr)
    }
  }

  fn context_should_select_another_host(&self, priority: u32, index: usize) -> bool {
    if self.context_ptr.is_null() || self.lb_ptr.is_null() {
      return false;
    }
    unsafe {
      abi::envoy_dynamic_module_callback_lb_context_should_select_another_host(
        self.lb_ptr,
        self.context_ptr,
        priority,
        index,
      )
    }
  }

  fn context_should_select_another_healthy_host(&self, priority: u32, index: usize) -> bool {
    if self.context_ptr.is_null() || self.lb_ptr.is_null() {
      return false;
    }
    unsafe {
      abi::envoy_dynamic_module_callback_lb_context_should_select_another_healthy_host(
        self.lb_ptr,
        self.context_ptr,
        priority,
        index,
      )
    }
  }

  fn context_get_override_host(&self) -> Option<(EnvoyBuffer<'_>, bool)> {
    if self.context_ptr.is_null() {
      return None;
    }
    let mut address = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let mut strict = false;
    let found = unsafe {
      abi::envoy_dynamic_module_callback_lb_context_get_override_host(
        self.context_ptr,
        &mut address,
        &mut strict,
      )
    };
    if found {
      Some((
        unsafe { EnvoyBuffer::new_from_raw(address.ptr as *const u8, address.length) },
        strict,
      ))
    } else {
      None
    }
  }
}

/// The initialization mode for [`EnvoyLbConfig::schedule_on_server_initialized`].
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum InitMode {
  /// Initialization finishes synchronously inline with on_server_initialized.
  /// Dynamic clusters unblock warming immediately when the hook returns.
  Inline,
  /// Initialization is pending asynchronous completion. Dynamic clusters hold warming
  /// (`warming_state = 1`) until [`EnvoyLbConfig::signal_init_complete`] is called.
  AsyncPending,
}

impl From<InitMode> for abi::envoy_dynamic_module_type_lb_config_init_mode {
  fn from(mode: InitMode) -> Self {
    match mode {
      InitMode::Inline => abi::envoy_dynamic_module_type_lb_config_init_mode::Inline,
      InitMode::AsyncPending => abi::envoy_dynamic_module_type_lb_config_init_mode::AsyncPending,
    }
  }
}

/// Trait for defining and recording custom metrics for load balancer modules.
///
/// An implementation of this trait is passed to the user's config creation function for defining
/// metrics. It can also be stored by the user and used at runtime, such as during host
/// selection, to record metric values from any thread, since the underlying C++
/// `DynamicModuleLbConfig` is thread-safe for metric operations. The callout, timer,
/// `schedule_on_server_initialized`, `signal_init_complete`, and
/// `enable_upstream_request_results` methods must run on the main thread. Elsewhere a debug
/// build aborts and other builds refuse the call. Load balancer configs do not provide a
/// worker-to-main thread scheduler yet.
#[cfg_attr(any(test, feature = "mock"), automock)]
#[allow(clippy::needless_lifetimes)]
pub trait EnvoyLbConfig: Send + Sync {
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
  // Record metrics (call at runtime, e.g., during choose_host).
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

  /// Main-thread HTTP callout. Requires `:method`, `:path`, and `host`.
  /// The callout id is valid only on `Success`; otherwise it is `0`.
  /// Delivers the response even when `on_http_callout_done` keeps its empty default.
  /// Off the main thread a debug build aborts, and other builds return `CannotCreateRequest`.
  /// Returns `ClusterNotFound` before the server init manager starts after initial cluster warm-up.
  /// Setting `timeout_milliseconds: 0` sets no timeout of its own. Callouts in flight when the
  /// configuration is destroyed are cancelled without calling `on_http_callout_done`.
  /// A callout to a cluster that uses this load balancer can run its `choose_host` before
  /// returning, so locks must not be held across this call that `choose_host` takes. A callout
  /// to a new cluster's own name before it is active returns `ClusterNotFound`, and on an
  /// in-place update reaches the version it replaces, which can reset the callout when the update
  /// lands.
  fn send_http_callout<'a>(
    &self,
    cluster_name: &'a str,
    headers: &[(&'a str, &'a [u8])],
    body: Option<&'a [u8]>,
    timeout_milliseconds: u64,
  ) -> (abi::envoy_dynamic_module_type_http_callout_init_result, u64);

  /// Arms a main-thread timer that calls [`LoadBalancerConfig::on_timer_fired`] and re-arms until
  /// [`EnvoyLbConfig::disable_timer`]. Must be called on the main thread.
  /// Off the main thread a debug build aborts, and other builds do nothing.
  /// An interval of 0 re-arms at zero, firing on every main loop iteration.
  /// Timers outlive a cluster update until all in-flight connections and requests on that cluster
  /// version end. Fires even when `on_timer_fired` keeps its default empty implementation.
  fn enable_timer(&self, interval_milliseconds: u64);

  /// Stops the timer. Main thread. Off the main thread a debug build aborts, and other builds do
  /// nothing.
  fn disable_timer(&self);

  /// Opts in to [`LoadBalancerConfig::on_server_initialized`]. Call from config creation.
  ///
  /// Only a cluster's own direct load balancing policy holds cluster warming. Configurations
  /// built before the server init manager starts (including the initial CDS response) never hold
  /// cluster warming, and nested policies (such as under subset) run inline without holding
  /// warming.
  ///
  /// In [`InitMode::Inline`] mode, dynamic clusters unblock warming when the hook returns.
  /// In [`InitMode::AsyncPending`] mode, dynamic clusters hold warming until
  /// [`EnvoyLbConfig::signal_init_complete`] is called. Envoy does not time out the wait.
  ///
  /// Must be called on the main thread; off the main thread a debug build aborts. Returns
  /// `true` if scheduled, or `false` if called after config creation, off the main thread in
  /// release builds, for an unknown mode, or when the hook is not implemented.
  fn schedule_on_server_initialized(&self, mode: InitMode) -> bool;

  /// Signals that the module's initial routing state is ready.
  ///
  /// For dynamic clusters in [`InitMode::AsyncPending`], this unblocks cluster warming in a
  /// posted event. Envoy never times the hold out, and under ADS it also pauses CDS; a module
  /// should bound the wait with its own timer and decide whether to signal or keep warming.
  ///
  /// Calling this before the hook runs returns `true` and records the signal for when it runs,
  /// even where warming is not held. Calling this on configurations built before the server init
  /// manager starts, or when mode is Inline, returns `false`.
  ///
  /// Must be called on the main thread; off the main thread a debug build aborts, and other
  /// builds return `false`.
  fn signal_init_complete(&self) -> bool;

  /// Opts in to [`LoadBalancerConfig::on_upstream_request_result`]. Call from config creation.
  /// The opt-in spares a configuration that leaves the hook at its default a call per request
  /// attempt, since the SDK always exports it.
  ///
  /// Must be called on the main thread; off the main thread a debug build aborts. Returns `true`
  /// if enabled, or `false` if called after config creation, off the main thread in release
  /// builds, or when the configuration is the child of another policy, which gets no calls.
  fn enable_upstream_request_results(&self) -> bool;
}

/// Implementation of [`EnvoyLbConfig`] that calls into the Envoy ABI.
pub struct EnvoyLbConfigImpl {
  raw: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
}

impl EnvoyLbConfigImpl {
  pub(crate) fn new(raw: abi::envoy_dynamic_module_type_lb_config_envoy_ptr) -> Self {
    Self { raw }
  }
}

// The raw pointer references C++ DynamicModuleLbConfig which is safe for metric operations
// from any thread.
unsafe impl Send for EnvoyLbConfigImpl {}
unsafe impl Sync for EnvoyLbConfigImpl {}

/// Converts an ABI metrics result to a Rust Result for recording operations.
fn metric_result_to_rust(
  res: abi::envoy_dynamic_module_type_metrics_result,
) -> Result<(), abi::envoy_dynamic_module_type_metrics_result> {
  if res == abi::envoy_dynamic_module_type_metrics_result::Success {
    Ok(())
  } else {
    Err(res)
  }
}

impl EnvoyLbConfig for EnvoyLbConfigImpl {
  fn define_counter(
    &self,
    name: &str,
  ) -> Result<EnvoyCounterId, abi::envoy_dynamic_module_type_metrics_result> {
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_lb_config_define_counter(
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
      abi::envoy_dynamic_module_callback_lb_config_define_counter(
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
    &self,
    name: &str,
  ) -> Result<EnvoyGaugeId, abi::envoy_dynamic_module_type_metrics_result> {
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_lb_config_define_gauge(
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
      abi::envoy_dynamic_module_callback_lb_config_define_gauge(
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
      abi::envoy_dynamic_module_callback_lb_config_define_histogram(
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
      abi::envoy_dynamic_module_callback_lb_config_define_histogram(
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
    metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_lb_config_increment_counter(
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
    metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_lb_config_increment_counter(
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
    metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_lb_config_set_gauge(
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
    metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_lb_config_set_gauge(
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
    metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_lb_config_increment_gauge(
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
    metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_lb_config_increment_gauge(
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
    metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_lb_config_decrement_gauge(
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
    metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_lb_config_decrement_gauge(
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
    metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_lb_config_record_histogram_value(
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
    metric_result_to_rust(unsafe {
      abi::envoy_dynamic_module_callback_lb_config_record_histogram_value(
        self.raw,
        id,
        label_values.as_mut_ptr(),
        label_values.len(),
        value,
      )
    })
  }

  fn send_http_callout<'a>(
    &self,
    cluster_name: &'a str,
    headers: &[(&'a str, &'a [u8])],
    body: Option<&'a [u8]>,
    timeout_milliseconds: u64,
  ) -> (abi::envoy_dynamic_module_type_http_callout_init_result, u64) {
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
      abi::envoy_dynamic_module_callback_lb_config_http_callout(
        self.raw,
        &mut callout_id as *mut u64,
        str_to_module_buffer(cluster_name),
        module_headers.as_ptr() as *mut _,
        module_headers.len(),
        body.map_or(
          abi::envoy_dynamic_module_type_module_buffer {
            ptr: std::ptr::null(),
            length: 0,
          },
          bytes_to_module_buffer,
        ),
        timeout_milliseconds,
      )
    };
    (result, callout_id)
  }

  fn enable_timer(&self, interval_milliseconds: u64) {
    unsafe {
      abi::envoy_dynamic_module_callback_lb_config_timer_enable(self.raw, interval_milliseconds);
    }
  }

  fn disable_timer(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_lb_config_timer_disable(self.raw);
    }
  }

  fn schedule_on_server_initialized(&self, mode: InitMode) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_lb_config_schedule_on_server_initialized(
        self.raw,
        mode.into(),
      )
    }
  }

  fn signal_init_complete(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_lb_config_signal_init_complete(self.raw) }
  }

  fn enable_upstream_request_results(&self) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_lb_config_enable_upstream_request_results(self.raw)
    }
  }
}

/// Trait for the load balancer configuration.
///
/// This is created once when the load balancer policy is configured and shared across all
/// worker threads. Implementations must be `Sync` since they are accessed from worker threads.
pub trait LoadBalancerConfig: Sync {
  /// Creates a new load balancer instance for each worker thread.
  ///
  /// This is called once per worker thread when the thread is initialized.
  /// The `envoy_lb` provides access to cluster information (context methods are not available).
  fn new_load_balancer(&self, envoy_lb: &dyn EnvoyLoadBalancer) -> Box<dyn LoadBalancer>;

  /// Main-thread HTTP callout result. Default is a no-op.
  /// If a timeout or connection failure occurs before upstream response headers arrive, Envoy
  /// generates a local reply: `result` is `Success` with an HTTP status indicating the error
  /// (504 for request timeout, 503 for connection failure or no healthy hosts).
  fn on_http_callout_done(
    &self,
    _envoy_config: &dyn EnvoyLbConfig,
    _callout_id: u64,
    _result: abi::envoy_dynamic_module_type_http_callout_result,
    _response_headers: Option<&[(EnvoyBuffer, EnvoyBuffer)]>,
    _response_body: Option<&[EnvoyBuffer]>,
  ) {
  }

  /// Main-thread timer fire. Default is a no-op.
  fn on_timer_fired(&self, _envoy_config: &dyn EnvoyLbConfig) {}

  /// Called at most once on the main thread, and only if
  /// [`EnvoyLbConfig::schedule_on_server_initialized`] ran during config creation.
  ///
  /// When configured directly as a cluster's own policy added after startup, this runs once the
  /// cluster's init manager starts (for EDS, after the first endpoint assignment or fetch timeout).
  /// In [`InitMode::AsyncPending`] mode, cluster warming is held until
  /// [`EnvoyLbConfig::signal_init_complete`] is called.
  ///
  /// Warming is never held for configurations built before the server's init manager starts
  /// (including initial CDS responses) or for nested policies (such as under subset), which run
  /// inline during configuration. Default is a no-op.
  fn on_server_initialized(&self, _envoy_config: &dyn EnvoyLbConfig) {}

  /// Called at most once for each attempt of an HTTP request that Envoy sent to a host of the
  /// cluster through an upstream HTTP filter chain, as the router and a TCP proxy tunnel with
  /// upstream HTTP filters do, and only if [`EnvoyLbConfig::enable_upstream_request_results`] ran
  /// during config creation. It is called when the host's final response headers arrive, before
  /// upstream HTTP filters and the router see them, or when the attempt ends without final response
  /// headers after the whole request was sent, such as on a timeout, a reset, a cancelled hedge, a
  /// downstream disconnect or an upstream HTTP filter local reply. Retried attempts are reported
  /// too. An attempt that ends without final response headers before the whole request was sent,
  /// such as on an upstream HTTP filter local reply, a client disconnect or a host reset during the
  /// upload, is not reported, and neither is a response that Envoy synthesizes before the request
  /// headers are sent, as the TCP and UDP upstreams do. A response that an upstream extension
  /// makes after that, as a dynamic module HTTP-TCP bridge can, is reported as the host's.
  ///
  /// `host_address` is the host's current address, in the form
  /// [`EnvoyLoadBalancer::get_host_address`] returns, so for a logical DNS host, whose connections
  /// outlive a re-resolution, it can differ from the address the attempt's connection used. It is
  /// valid only during the call.
  /// `response_code` is the status of the final response headers the host sent, as the codec
  /// decoded them, so the 200 of a successful HTTP/2 or HTTP/3 upgrade arrives as 101, or `None`
  /// when the attempt ended before final response headers arrived, which by itself does not say
  /// the host failed, since a downstream disconnect or a cancelled hedge ends an attempt the same
  /// way. `latency` runs from when the codec took the whole request, or its headers if the
  /// response headers arrived first, until the host's response headers arrived. When no final
  /// response headers arrived, it runs from when the codec took the whole request until the
  /// attempt ended, which says how long Envoy waited, not how fast the host answered. For a
  /// CONNECT or upgrade request whose body Envoy holds until the host answers, the request headers
  /// count as the whole request.
  ///
  /// Only a cluster's own load balancing policy gets calls. A configuration that is the child of
  /// another policy, such as subset, override host, host allowlist or load-aware locality, gets
  /// none. Attempts in flight when a host leaves the cluster, or when the cluster is updated or
  /// removed, can still be reported until the host is destroyed, so `host_address` can name a
  /// host the load balancer no longer has.
  ///
  /// Runs inline on the thread that runs the request, which can be the main thread, and
  /// concurrently on multiple threads, so it should be cheap and must not block. A call can come
  /// after every load balancer of the configuration was dropped, but never after the configuration
  /// is. Call only the methods of `envoy_config` that update metrics from it. The define methods
  /// return `Err(Frozen)` once the configuration is created, and the others are for the main
  /// thread, so called on a worker they abort a debug build and fail in other builds.
  /// Default is a no-op.
  fn on_upstream_request_result(
    &self,
    _envoy_config: &dyn EnvoyLbConfig,
    _host_address: EnvoyBuffer,
    _response_code: Option<u32>,
    _latency: std::time::Duration,
  ) {
  }
}

/// Represents the result of a host selection decision, containing the priority level
/// and the host index within the healthy hosts at that priority.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct HostSelection {
  /// The priority level of the selected host.
  pub priority: u32,
  /// The index of the selected host within the healthy hosts at the given priority.
  pub index: u32,
}

impl HostSelection {
  /// Creates a new host selection at the given priority and index.
  pub fn new(priority: u32, index: u32) -> Self {
    Self { priority, index }
  }

  /// Creates a new host selection at priority 0 with the given index.
  /// This is a convenience for the common case of single-priority clusters.
  pub fn at_default_priority(index: u32) -> Self {
    Self { priority: 0, index }
  }
}

/// Trait for a load balancer instance.
///
/// All the event hooks are called on the same thread as the one that the [`LoadBalancer`] is
/// created via the [`LoadBalancerConfig::new_load_balancer`] method. In other words, the
/// [`LoadBalancer`] object is thread-local.
pub trait LoadBalancer {
  /// Chooses a host for an upstream request.
  ///
  /// The `envoy_lb` provides access to both cluster/host information and request context.
  /// Context methods (those starting with `context_`) are only valid during this callback.
  ///
  /// Returns a [`HostSelection`] containing the priority and index of the selected host
  /// in the healthy hosts list at that priority, or `None` if no host should be selected
  /// (which will result in no upstream connection).
  fn choose_host(&mut self, envoy_lb: &dyn EnvoyLoadBalancer) -> Option<HostSelection>;

  /// Called when the set of hosts in the cluster changes (hosts added or removed).
  ///
  /// The `envoy_lb` provides access to cluster/host information. During this callback,
  /// [`EnvoyLoadBalancer::get_member_update_host_address`] can be used to get the addresses
  /// of the added or removed hosts.
  ///
  /// The default implementation is a no-op.
  fn on_host_membership_update(
    &mut self,
    _envoy_lb: &dyn EnvoyLoadBalancer,
    _num_hosts_added: usize,
    _num_hosts_removed: usize,
  ) {
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_lb_config_new(
    lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
    name: abi::envoy_dynamic_module_type_envoy_buffer,
    config: abi::envoy_dynamic_module_type_envoy_buffer,
  ) -> abi::envoy_dynamic_module_type_lb_config_module_ptr {
    let name_str =
      unsafe { crate::ffi_helpers::str_lossy_from_raw(name.ptr as *const u8, name.length) };
    let config_slice = unsafe {
      crate::ffi_helpers::slice_from_raw_or_empty(config.ptr as *const u8, config.length)
    };
    let new_config_fn = NEW_LOAD_BALANCER_CONFIG_FUNCTION
      .get()
      .expect("NEW_LOAD_BALANCER_CONFIG_FUNCTION must be set");
    let envoy_lb_config: Arc<dyn EnvoyLbConfig> =
      Arc::new(EnvoyLbConfigImpl::new(lb_config_envoy_ptr));
    match new_config_fn(name_str.as_ref(), config_slice, envoy_lb_config) {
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
  unsafe fn envoy_dynamic_module_on_lb_config_destroy(
    config_ptr: abi::envoy_dynamic_module_type_lb_config_module_ptr,
  ) {
    drop_wrapped_c_void_ptr!(config_ptr, LoadBalancerConfig);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_lb_new(
    config_ptr: abi::envoy_dynamic_module_type_lb_config_module_ptr,
    lb_envoy_ptr: abi::envoy_dynamic_module_type_lb_envoy_ptr,
  ) -> abi::envoy_dynamic_module_type_lb_module_ptr {
    // During new_load_balancer, context is not available.
    let envoy_lb = EnvoyLoadBalancerImpl::new(lb_envoy_ptr, std::ptr::null_mut());
    let lb_config = {
      let raw = config_ptr as *const *const dyn LoadBalancerConfig;
      &**raw
    };
    let lb = lb_config.new_load_balancer(&envoy_lb);
    wrap_into_c_void_ptr!(lb)
  }
  on_panic = std::ptr::null()
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_lb_choose_host(
    lb_envoy_ptr: abi::envoy_dynamic_module_type_lb_envoy_ptr,
    lb_module_ptr: abi::envoy_dynamic_module_type_lb_module_ptr,
    context_envoy_ptr: abi::envoy_dynamic_module_type_lb_context_envoy_ptr,
    result_priority: *mut u32,
    result_index: *mut u32,
  ) -> bool {
    let envoy_lb = EnvoyLoadBalancerImpl::new(lb_envoy_ptr, context_envoy_ptr);
    let lb = {
      let raw = lb_module_ptr as *mut *mut dyn LoadBalancer;
      &mut **raw
    };
    match lb.choose_host(&envoy_lb) {
      Some(selection) => {
        *result_priority = selection.priority;
        *result_index = selection.index;
        true
      },
      None => false,
    }
  }
  // Fail-closed: return `false` so Envoy treats this as "no host selected"
  // rather than reading the (uninitialised) out parameters.
  on_panic = false
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_lb_on_host_membership_update(
    lb_envoy_ptr: abi::envoy_dynamic_module_type_lb_envoy_ptr,
    lb_module_ptr: abi::envoy_dynamic_module_type_lb_module_ptr,
    num_hosts_added: usize,
    num_hosts_removed: usize,
  ) {
    let envoy_lb = EnvoyLoadBalancerImpl::new(lb_envoy_ptr, std::ptr::null_mut());
    let lb = {
      let raw = lb_module_ptr as *mut *mut dyn LoadBalancer;
      &mut **raw
    };
    lb.on_host_membership_update(&envoy_lb, num_hosts_added, num_hosts_removed);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_lb_destroy(
    lb_module_ptr: abi::envoy_dynamic_module_type_lb_module_ptr,
  ) {
    drop_wrapped_c_void_ptr!(lb_module_ptr, LoadBalancer);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_lb_config_http_callout_done(
    lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
    lb_config_module_ptr: abi::envoy_dynamic_module_type_lb_config_module_ptr,
    callout_id: u64,
    result: abi::envoy_dynamic_module_type_http_callout_result,
    headers: *const abi::envoy_dynamic_module_type_envoy_http_header,
    headers_size: usize,
    body_chunks: *const abi::envoy_dynamic_module_type_envoy_buffer,
    body_chunks_size: usize,
  ) {
    let lb_config = {
      let raw = lb_config_module_ptr as *const *const dyn LoadBalancerConfig;
      &**raw
    };
    let envoy_config = EnvoyLbConfigImpl::new(lb_config_envoy_ptr);

    let response_headers = if headers_size > 0 {
      Some(crate::ffi_helpers::slice_from_raw_or_empty(
        headers as *const (EnvoyBuffer, EnvoyBuffer),
        headers_size,
      ))
    } else {
      None
    };
    let response_body = if body_chunks_size > 0 {
      Some(crate::ffi_helpers::slice_from_raw_or_empty(
        body_chunks as *const EnvoyBuffer,
        body_chunks_size,
      ))
    } else {
      None
    };

    lb_config.on_http_callout_done(
      &envoy_config,
      callout_id,
      result,
      response_headers,
      response_body,
    );
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_lb_config_timer_fired(
    lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
    lb_config_module_ptr: abi::envoy_dynamic_module_type_lb_config_module_ptr,
  ) {
    let lb_config = {
      let raw = lb_config_module_ptr as *const *const dyn LoadBalancerConfig;
      &**raw
    };
    let envoy_config = EnvoyLbConfigImpl::new(lb_config_envoy_ptr);
    lb_config.on_timer_fired(&envoy_config);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_lb_config_server_initialized(
    lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
    lb_config_module_ptr: abi::envoy_dynamic_module_type_lb_config_module_ptr,
  ) {
    let lb_config = {
      let raw = lb_config_module_ptr as *const *const dyn LoadBalancerConfig;
      &**raw
    };
    let envoy_config = EnvoyLbConfigImpl::new(lb_config_envoy_ptr);
    lb_config.on_server_initialized(&envoy_config);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_lb_config_upstream_request_result(
    lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
    lb_config_module_ptr: abi::envoy_dynamic_module_type_lb_config_module_ptr,
    host_address: abi::envoy_dynamic_module_type_envoy_buffer,
    response_code: u32,
    latency_ns: u64,
  ) {
    let lb_config = {
      let raw = lb_config_module_ptr as *const *const dyn LoadBalancerConfig;
      &**raw
    };
    let envoy_config = EnvoyLbConfigImpl::new(lb_config_envoy_ptr);
    let host_address = unsafe {
      EnvoyBuffer::new_from_raw(host_address.ptr as *const u8, host_address.length)
    };
    let response_code = if response_code == 0 {
      None
    } else {
      Some(response_code)
    };
    lb_config.on_upstream_request_result(
      &envoy_config,
      host_address,
      response_code,
      std::time::Duration::from_nanos(latency_ns),
    );
  }
}
