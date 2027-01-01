//! Access logger support for dynamic modules.
//!
//! This module provides traits and types for implementing access loggers as dynamic modules.
//! The recommended entry point is the `access_logger:` arm of
//! [`crate::declare_all_init_functions!`], which registers a factory through
//! [`crate::NEW_ACCESS_LOGGER_CONFIG_FUNCTION`] and lets a single module dispatch by
//! `logger_name`. The legacy [`crate::declare_access_logger!`] macro is preserved as a
//! single-config shim over the same factory.

pub use crate::timing::TimingInfo;
use crate::{abi, ffi_export, EnvoyBuffer};
use std::ffi::c_void;
use std::num::NonZero;
use std::ptr;

// -----------------------------------------------------------------------------
// Metrics Support
// -----------------------------------------------------------------------------

/// Handle for a counter metric. Counters can only be incremented.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct CounterHandle {
  id: usize,
}

/// Handle for a gauge metric. Gauges can be set, incremented, or decremented.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct GaugeHandle {
  id: usize,
}

/// Handle for a histogram metric. Histograms record value distributions.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct HistogramHandle {
  id: usize,
}

/// Provides access to metrics operations during configuration.
///
/// This is passed to `AccessLoggerConfig::new` to allow defining metrics.
pub struct ConfigContext {
  envoy_ptr: *mut c_void,
}

impl ConfigContext {
  /// Create a new ConfigContext. Used internally by the macro.
  #[doc(hidden)]
  pub fn new(envoy_ptr: *mut c_void) -> Self {
    Self { envoy_ptr }
  }

  /// Define a counter metric.
  ///
  /// Counters are cumulative metrics that can only increase. They are reset on restart.
  /// Returns a handle that can be used to increment the counter.
  pub fn define_counter(&self, name: &str) -> Option<CounterHandle> {
    let name_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: name.as_ptr() as *const _,
      length: name.len(),
    };
    let mut id: usize = 0;
    let result = unsafe {
      abi::envoy_dynamic_module_callback_access_logger_config_define_counter(
        self.envoy_ptr,
        name_buf,
        &mut id,
      )
    };
    if result == abi::envoy_dynamic_module_type_metrics_result::Success {
      Some(CounterHandle { id })
    } else {
      None
    }
  }

  /// Define a gauge metric.
  ///
  /// Gauges are metrics that can go up and down. They represent a current value.
  /// Returns a handle that can be used to set/increment/decrement the gauge.
  pub fn define_gauge(&self, name: &str) -> Option<GaugeHandle> {
    let name_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: name.as_ptr() as *const _,
      length: name.len(),
    };
    let mut id: usize = 0;
    let result = unsafe {
      abi::envoy_dynamic_module_callback_access_logger_config_define_gauge(
        self.envoy_ptr,
        name_buf,
        &mut id,
      )
    };
    if result == abi::envoy_dynamic_module_type_metrics_result::Success {
      Some(GaugeHandle { id })
    } else {
      None
    }
  }

  /// Define a histogram metric.
  ///
  /// Histograms track the distribution of values. They are useful for measuring latencies.
  /// Returns a handle that can be used to record values in the histogram.
  pub fn define_histogram(&self, name: &str) -> Option<HistogramHandle> {
    let name_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: name.as_ptr() as *const _,
      length: name.len(),
    };
    let mut id: usize = 0;
    let result = unsafe {
      abi::envoy_dynamic_module_callback_access_logger_config_define_histogram(
        self.envoy_ptr,
        name_buf,
        &mut id,
      )
    };
    if result == abi::envoy_dynamic_module_type_metrics_result::Success {
      Some(HistogramHandle { id })
    } else {
      None
    }
  }

  /// Increment a counter by the given value from the config context.
  ///
  /// Unlike [`MetricsContext::increment_counter`], this can be called outside of a log event, for
  /// example from a scheduled background task.
  pub fn increment_counter(&self, handle: CounterHandle, value: u64) -> bool {
    let result = unsafe {
      abi::envoy_dynamic_module_callback_access_logger_increment_counter(
        self.envoy_ptr,
        handle.id,
        value,
      )
    };
    result == abi::envoy_dynamic_module_type_metrics_result::Success
  }

  /// Set a gauge to the given value from the config context.
  pub fn set_gauge(&self, handle: GaugeHandle, value: u64) -> bool {
    let result = unsafe {
      abi::envoy_dynamic_module_callback_access_logger_set_gauge(self.envoy_ptr, handle.id, value)
    };
    result == abi::envoy_dynamic_module_type_metrics_result::Success
  }

  /// Increment a gauge by the given value from the config context.
  pub fn increment_gauge(&self, handle: GaugeHandle, value: u64) -> bool {
    let result = unsafe {
      abi::envoy_dynamic_module_callback_access_logger_increment_gauge(
        self.envoy_ptr,
        handle.id,
        value,
      )
    };
    result == abi::envoy_dynamic_module_type_metrics_result::Success
  }

  /// Decrement a gauge by the given value from the config context.
  pub fn decrement_gauge(&self, handle: GaugeHandle, value: u64) -> bool {
    let result = unsafe {
      abi::envoy_dynamic_module_callback_access_logger_decrement_gauge(
        self.envoy_ptr,
        handle.id,
        value,
      )
    };
    result == abi::envoy_dynamic_module_type_metrics_result::Success
  }

  /// Record a value in a histogram from the config context.
  pub fn record_histogram(&self, handle: HistogramHandle, value: u64) -> bool {
    let result = unsafe {
      abi::envoy_dynamic_module_callback_access_logger_record_histogram_value(
        self.envoy_ptr,
        handle.id,
        value,
      )
    };
    result == abi::envoy_dynamic_module_type_metrics_result::Success
  }

  /// Get the raw Envoy pointer. Used internally.
  #[doc(hidden)]
  pub fn envoy_ptr(&self) -> *mut c_void {
    self.envoy_ptr
  }
}

/// Provides access to metrics operations at runtime.
///
/// This is stored in the logger and used to update metric values during log events.
pub struct MetricsContext {
  envoy_ptr: *mut c_void,
}

// SAFETY: The envoy_ptr points to Envoy's DynamicModuleAccessLogConfig which is thread-safe.
// The metrics callbacks are designed to be called from any thread.
unsafe impl Send for MetricsContext {}

impl MetricsContext {
  /// Create a new MetricsContext. Used internally by the macro.
  #[doc(hidden)]
  pub fn new(envoy_ptr: *mut c_void) -> Self {
    Self { envoy_ptr }
  }

  /// Increment a counter by the given value.
  pub fn increment_counter(&self, handle: CounterHandle, value: u64) -> bool {
    let result = unsafe {
      abi::envoy_dynamic_module_callback_access_logger_increment_counter(
        self.envoy_ptr,
        handle.id,
        value,
      )
    };
    result == abi::envoy_dynamic_module_type_metrics_result::Success
  }

  /// Set a gauge to the given value.
  pub fn set_gauge(&self, handle: GaugeHandle, value: u64) -> bool {
    let result = unsafe {
      abi::envoy_dynamic_module_callback_access_logger_set_gauge(self.envoy_ptr, handle.id, value)
    };
    result == abi::envoy_dynamic_module_type_metrics_result::Success
  }

  /// Increment a gauge by the given value.
  pub fn increment_gauge(&self, handle: GaugeHandle, value: u64) -> bool {
    let result = unsafe {
      abi::envoy_dynamic_module_callback_access_logger_increment_gauge(
        self.envoy_ptr,
        handle.id,
        value,
      )
    };
    result == abi::envoy_dynamic_module_type_metrics_result::Success
  }

  /// Decrement a gauge by the given value.
  pub fn decrement_gauge(&self, handle: GaugeHandle, value: u64) -> bool {
    let result = unsafe {
      abi::envoy_dynamic_module_callback_access_logger_decrement_gauge(
        self.envoy_ptr,
        handle.id,
        value,
      )
    };
    result == abi::envoy_dynamic_module_type_metrics_result::Success
  }

  /// Record a value in a histogram.
  pub fn record_histogram(&self, handle: HistogramHandle, value: u64) -> bool {
    let result = unsafe {
      abi::envoy_dynamic_module_callback_access_logger_record_histogram_value(
        self.envoy_ptr,
        handle.id,
        value,
      )
    };
    result == abi::envoy_dynamic_module_type_metrics_result::Success
  }
}

/// Trait that the dynamic module must implement to provide the access logger configuration.
///
/// The trait is dyn-safe: the
/// [`NewAccessLoggerConfigFunction`](crate::NewAccessLoggerConfigFunction) factory returns `Box<dyn
/// AccessLoggerConfig>`, which lets a single module host multiple logger implementations and
/// dispatch between them by `name`. Methods bounded by `Self: Sized` are excluded from the vtable,
/// so [`AccessLoggerConfig::new`] remains callable from `impl` blocks via the legacy
/// [`crate::declare_access_logger!`] shim.
pub trait AccessLoggerConfig: Send + Sync {
  /// Create a new configuration from the provided name and config bytes.
  ///
  /// The `ctx` provides access to metrics definition APIs. Metrics should be defined
  /// during configuration creation and the handles stored in the config for later use.
  ///
  /// Only invoked by the legacy [`crate::declare_access_logger!`] shim. Callers using
  /// [`crate::declare_all_init_functions!`]'s `access_logger:` arm provide a free factory
  /// function instead and do not need to implement this method.
  fn new(ctx: &ConfigContext, name: &str, config: &[u8]) -> Result<Self, String>
  where
    Self: Sized;

  /// Create a logger instance. Called per-thread for thread-local loggers.
  ///
  /// The `metrics` context is stored and can be used to update metrics during log events.
  fn create_logger(
    &self,
    metrics: MetricsContext,
    logger_envoy_ptr: *mut ::std::ffi::c_void,
  ) -> Box<dyn AccessLogger>;
}

/// Logger trait that handles individual log events.
pub trait AccessLogger: Send {
  /// Called when a log event occurs.
  fn log(&mut self, ctx: &LogContext);

  /// Called to flush buffered logs before the logger is destroyed.
  ///
  /// This is called during shutdown when the thread-local logger is being destroyed.
  /// Modules that buffer log entries should implement this to ensure no logs are lost.
  ///
  /// This is optional. The default implementation does nothing.
  fn flush(&mut self) {}
}

/// Byte count information from the stream info.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct BytesInfo {
  /// Total bytes received from downstream.
  pub bytes_received: u64,
  /// Total bytes sent to downstream.
  pub bytes_sent: u64,
  /// Wire bytes received from upstream.
  pub wire_bytes_received: u64,
  /// Wire bytes sent to upstream.
  pub wire_bytes_sent: u64,
}

/// Cumulative wire byte counts from the stream's downstream bytes meter.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct DownstreamWireBytes {
  /// Wire bytes received from downstream.
  pub bytes_received: u64,
  /// Wire bytes sent to downstream.
  pub bytes_sent: u64,
}

/// Access log type indicating when the log was recorded.
///
/// This corresponds to `envoy::data::accesslog::v3::AccessLogType`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u32)]
pub enum AccessLogType {
  NotSet               = 0,
  TcpUpstreamConnected = 1,
  TcpPeriodic          = 2,
  TcpConnectionEnd     = 3,
  DownstreamStart      = 4,
  DownstreamPeriodic   = 5,
  DownstreamEnd        = 6,
  UpstreamPoolReady    = 7,
  UpstreamPeriodic     = 8,
  UpstreamEnd          = 9,
  DownstreamTunnelSuccessfullyEstablished = 10,
  UdpTunnelUpstreamConnected = 11,
  UdpPeriodic          = 12,
  UdpSessionEnd        = 13,
}

impl AccessLogType {
  /// Convert from the ABI enum value. Used internally by the macro.
  #[doc(hidden)]
  pub fn from_abi(value: abi::envoy_dynamic_module_type_access_log_type) -> Self {
    match value {
      abi::envoy_dynamic_module_type_access_log_type::TcpUpstreamConnected => {
        AccessLogType::TcpUpstreamConnected
      },
      abi::envoy_dynamic_module_type_access_log_type::TcpPeriodic => AccessLogType::TcpPeriodic,
      abi::envoy_dynamic_module_type_access_log_type::TcpConnectionEnd => {
        AccessLogType::TcpConnectionEnd
      },
      abi::envoy_dynamic_module_type_access_log_type::DownstreamStart => {
        AccessLogType::DownstreamStart
      },
      abi::envoy_dynamic_module_type_access_log_type::DownstreamPeriodic => {
        AccessLogType::DownstreamPeriodic
      },
      abi::envoy_dynamic_module_type_access_log_type::DownstreamEnd => AccessLogType::DownstreamEnd,
      abi::envoy_dynamic_module_type_access_log_type::UpstreamPoolReady => {
        AccessLogType::UpstreamPoolReady
      },
      abi::envoy_dynamic_module_type_access_log_type::UpstreamPeriodic => {
        AccessLogType::UpstreamPeriodic
      },
      abi::envoy_dynamic_module_type_access_log_type::UpstreamEnd => AccessLogType::UpstreamEnd,
      abi::envoy_dynamic_module_type_access_log_type::DownstreamTunnelSuccessfullyEstablished => {
        AccessLogType::DownstreamTunnelSuccessfullyEstablished
      },
      abi::envoy_dynamic_module_type_access_log_type::UdpTunnelUpstreamConnected => {
        AccessLogType::UdpTunnelUpstreamConnected
      },
      abi::envoy_dynamic_module_type_access_log_type::UdpPeriodic => AccessLogType::UdpPeriodic,
      abi::envoy_dynamic_module_type_access_log_type::UdpSessionEnd => AccessLogType::UdpSessionEnd,
      _ => AccessLogType::NotSet,
    }
  }

  /// Get the string representation matching Envoy's `AccessLogType_Name`.
  pub fn as_str(&self) -> &'static str {
    match self {
      AccessLogType::NotSet => "NotSet",
      AccessLogType::TcpUpstreamConnected => "TcpUpstreamConnected",
      AccessLogType::TcpPeriodic => "TcpPeriodic",
      AccessLogType::TcpConnectionEnd => "TcpConnectionEnd",
      AccessLogType::DownstreamStart => "DownstreamStart",
      AccessLogType::DownstreamPeriodic => "DownstreamPeriodic",
      AccessLogType::DownstreamEnd => "DownstreamEnd",
      AccessLogType::UpstreamPoolReady => "UpstreamPoolReady",
      AccessLogType::UpstreamPeriodic => "UpstreamPeriodic",
      AccessLogType::UpstreamEnd => "UpstreamEnd",
      AccessLogType::DownstreamTunnelSuccessfullyEstablished => {
        "DownstreamTunnelSuccessfullyEstablished"
      },
      AccessLogType::UdpTunnelUpstreamConnected => "UdpTunnelUpstreamConnected",
      AccessLogType::UdpPeriodic => "UdpPeriodic",
      AccessLogType::UdpSessionEnd => "UdpSessionEnd",
    }
  }
}

/// Read-only context for accessing log event data.
pub struct LogContext {
  // Private field - only accessible within this crate.
  pub(crate) envoy_ptr: *mut c_void,
  /// The type of access log event.
  pub(crate) log_type: AccessLogType,
}

impl LogContext {
  /// Create a new LogContext. Used internally by the macro.
  #[doc(hidden)]
  pub fn new(envoy_ptr: *mut c_void, log_type: AccessLogType) -> Self {
    Self {
      envoy_ptr,
      log_type,
    }
  }

  /// Get the access log type indicating when this log event was recorded.
  pub fn log_type(&self) -> AccessLogType {
    self.log_type
  }

  // ---------------------------------------------------------------------------
  // Generic Attribute Accessors
  // ---------------------------------------------------------------------------

  /// Get the value of the attribute with the given ID as a string.
  ///
  /// If the attribute is not found, not supported or is the wrong type, this returns `None`.
  pub fn get_attribute_string(
    &self,
    attribute_id: abi::envoy_dynamic_module_type_attribute_id,
  ) -> Option<EnvoyBuffer<'_>> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: ptr::null_mut(),
      length: 0,
    };
    if unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_attribute_string(
        self.envoy_ptr,
        attribute_id,
        &mut result,
      )
    } {
      Some(unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const u8, result.length) })
    } else {
      None
    }
  }

  /// Get the value of the attribute with the given ID as an integer.
  ///
  /// If the attribute is not found, not supported or is the wrong type, this returns `None`.
  pub fn get_attribute_int(
    &self,
    attribute_id: abi::envoy_dynamic_module_type_attribute_id,
  ) -> Option<u64> {
    let mut result: u64 = 0;
    if unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_attribute_int(
        self.envoy_ptr,
        attribute_id,
        &mut result,
      )
    } {
      Some(result)
    } else {
      None
    }
  }

  /// Get the value of the attribute with the given ID as a boolean.
  ///
  /// If the attribute is not found, not supported or is the wrong type, this returns `None`.
  pub fn get_attribute_bool(
    &self,
    attribute_id: abi::envoy_dynamic_module_type_attribute_id,
  ) -> Option<bool> {
    let mut result: bool = false;
    if unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_attribute_bool(
        self.envoy_ptr,
        attribute_id,
        &mut result,
      )
    } {
      Some(result)
    } else {
      None
    }
  }

  // ---------------------------------------------------------------------------
  // Convenience Accessors
  // ---------------------------------------------------------------------------

  /// Get the HTTP response code.
  pub fn response_code(&self) -> Option<u32> {
    self
      .get_attribute_int(abi::envoy_dynamic_module_type_attribute_id::ResponseCode)
      .map(|v| v as u32)
  }

  /// Get the response code details string.
  pub fn response_code_details(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(abi::envoy_dynamic_module_type_attribute_id::ResponseCodeDetails)
  }

  /// Get the request protocol (e.g., "HTTP/1.1", "HTTP/2").
  pub fn protocol(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(abi::envoy_dynamic_module_type_attribute_id::RequestProtocol)
  }

  /// Get timing information.
  pub fn timing_info(&self) -> TimingInfo {
    let mut info = crate::timing::unavailable_timing_info();
    unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_timing_info_v2(
        self.envoy_ptr,
        &mut info,
      );
    }
    info.into()
  }

  /// Get byte count information.
  pub fn bytes_info(&self) -> BytesInfo {
    let mut info = abi::envoy_dynamic_module_type_bytes_info {
      bytes_received: 0,
      bytes_sent: 0,
      wire_bytes_received: 0,
      wire_bytes_sent: 0,
    };
    unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_bytes_info(self.envoy_ptr, &mut info);
    }
    BytesInfo {
      bytes_received: info.bytes_received,
      bytes_sent: info.bytes_sent,
      wire_bytes_received: info.wire_bytes_received,
      wire_bytes_sent: info.wire_bytes_sent,
    }
  }

  /// Get cumulative downstream wire byte counts.
  ///
  /// These correspond to `DOWNSTREAM_WIRE_BYTES_RECEIVED` and `DOWNSTREAM_WIRE_BYTES_SENT` in
  /// access logs. For HTTP streams, they include protocol overhead accounted for by the codec,
  /// not just body bytes. They can be nonzero for locally generated responses with no upstream
  /// connection. Both fields are zero if the downstream bytes meter is unavailable.
  pub fn downstream_wire_bytes(&self) -> DownstreamWireBytes {
    let mut info = abi::envoy_dynamic_module_type_downstream_wire_bytes {
      bytes_received: 0,
      bytes_sent: 0,
    };
    unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_wire_bytes(
        self.envoy_ptr,
        &mut info,
      );
    }
    DownstreamWireBytes {
      bytes_received: info.bytes_received,
      bytes_sent: info.bytes_sent,
    }
  }

  /// Get the route name.
  pub fn route_name(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(abi::envoy_dynamic_module_type_attribute_id::XdsRouteName)
  }

  /// Get the virtual cluster name.
  pub fn virtual_cluster_name(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(abi::envoy_dynamic_module_type_attribute_id::XdsVirtualClusterName)
  }

  /// Check if this is a health check request.
  pub fn is_health_check(&self) -> bool {
    self
      .get_attribute_bool(abi::envoy_dynamic_module_type_attribute_id::HealthCheck)
      .unwrap_or(false)
  }

  /// Get the upstream cluster name.
  pub fn upstream_cluster(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_envoy_buffer(abi::envoy_dynamic_module_callback_access_logger_get_upstream_cluster)
  }

  /// Get the upstream host hostname.
  pub fn upstream_host(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_envoy_buffer(abi::envoy_dynamic_module_callback_access_logger_get_upstream_host)
  }

  /// Get the connection ID, or `None` if not available.
  pub fn connection_id(&self) -> Option<NonZero<u64>> {
    self
      .get_attribute_int(abi::envoy_dynamic_module_type_attribute_id::ConnectionId)
      .and_then(NonZero::new)
  }

  /// Check if mTLS was used for the connection.
  pub fn is_mtls(&self) -> bool {
    self
      .get_attribute_bool(abi::envoy_dynamic_module_type_attribute_id::ConnectionMtls)
      .unwrap_or(false)
  }

  /// Get the requested server name (SNI).
  pub fn requested_server_name(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(
      abi::envoy_dynamic_module_type_attribute_id::ConnectionRequestedServerName,
    )
  }

  /// Check if the request was sampled for tracing.
  pub fn is_trace_sampled(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_access_logger_is_trace_sampled(self.envoy_ptr) }
  }

  /// Get a request header value by key.
  ///
  /// For headers with multiple values, use `index` to access subsequent values.
  /// Returns the total count of values in `total_count` if provided.
  pub fn get_request_header(&self, key: &str) -> Option<EnvoyBuffer<'_>> {
    self.get_header_value(
      abi::envoy_dynamic_module_type_http_header_type::RequestHeader,
      key,
      0,
    )
  }

  /// Get a response header value by key.
  pub fn get_response_header(&self, key: &str) -> Option<EnvoyBuffer<'_>> {
    self.get_header_value(
      abi::envoy_dynamic_module_type_http_header_type::ResponseHeader,
      key,
      0,
    )
  }

  /// Get a header value by type and key.
  fn get_header_value(
    &self,
    header_type: abi::envoy_dynamic_module_type_http_header_type,
    key: &str,
    index: usize,
  ) -> Option<EnvoyBuffer<'_>> {
    let key_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: key.as_ptr() as *const _,
      length: key.len(),
    };
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: ptr::null_mut(),
      length: 0,
    };
    if unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_header_value(
        self.envoy_ptr,
        header_type,
        key_buf,
        &mut result,
        index,
        ptr::null_mut(),
      )
    } {
      Some(unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const u8, result.length) })
    } else {
      None
    }
  }

  /// Get a value from dynamic metadata.
  ///
  /// # Arguments
  /// * `filter_name` - The filter namespace (e.g., "envoy.filters.http.dynamic_module").
  /// * `key` - The key within the filter namespace (e.g., "rbac_policy").
  ///
  /// # Returns
  /// The string value if it exists and is string-typed, None otherwise. Use
  /// [`get_dynamic_metadata_number`](Self::get_dynamic_metadata_number) or
  /// [`get_dynamic_metadata_bool`](Self::get_dynamic_metadata_bool) for number- and bool-typed
  /// values.
  pub fn get_dynamic_metadata(&self, filter_name: &str, key: &str) -> Option<EnvoyBuffer<'_>> {
    let filter_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: filter_name.as_ptr() as *const _,
      length: filter_name.len(),
    };
    let key_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: key.as_ptr() as *const _,
      length: key.len(),
    };
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: ptr::null_mut(),
      length: 0,
    };
    if unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_dynamic_metadata(
        self.envoy_ptr,
        filter_buf,
        key_buf,
        &mut result,
      )
    } {
      Some(unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const u8, result.length) })
    } else {
      None
    }
  }

  /// Get a number value from dynamic metadata.
  ///
  /// # Arguments
  /// * `filter_name` - The filter namespace (e.g., "envoy.filters.http.dynamic_module").
  /// * `key` - The key within the filter namespace (e.g., "handshake_state").
  ///
  /// # Returns
  /// The number value if it exists and is number-typed, None otherwise.
  pub fn get_dynamic_metadata_number(&self, filter_name: &str, key: &str) -> Option<f64> {
    let filter_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: filter_name.as_ptr() as *const _,
      length: filter_name.len(),
    };
    let key_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: key.as_ptr() as *const _,
      length: key.len(),
    };
    let mut result: f64 = 0.0;
    if unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_dynamic_metadata_number(
        self.envoy_ptr,
        filter_buf,
        key_buf,
        &mut result,
      )
    } {
      Some(result)
    } else {
      None
    }
  }

  /// Get a bool value from dynamic metadata.
  ///
  /// # Arguments
  /// * `filter_name` - The filter namespace (e.g., "envoy.filters.http.dynamic_module").
  /// * `key` - The key within the filter namespace (e.g., "tls_enabled").
  ///
  /// # Returns
  /// The bool value if it exists and is bool-typed, None otherwise.
  pub fn get_dynamic_metadata_bool(&self, filter_name: &str, key: &str) -> Option<bool> {
    let filter_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: filter_name.as_ptr() as *const _,
      length: filter_name.len(),
    };
    let key_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: key.as_ptr() as *const _,
      length: key.len(),
    };
    let mut result: bool = false;
    if unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_dynamic_metadata_bool(
        self.envoy_ptr,
        filter_buf,
        key_buf,
        &mut result,
      )
    } {
      Some(result)
    } else {
      None
    }
  }

  /// Get the local reply body (if this was a local response).
  pub fn local_reply_body(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_envoy_buffer(abi::envoy_dynamic_module_callback_access_logger_get_local_reply_body)
  }

  /// Get the index of the current worker thread.
  pub fn get_worker_index(&self) -> u32 {
    unsafe { abi::envoy_dynamic_module_callback_access_logger_get_worker_index(self.envoy_ptr) }
  }

  /// Check if a specific response flag is set.
  ///
  /// Response flags indicate various error conditions or special processing that occurred
  /// during request handling (e.g., upstream connection failure, rate limiting).
  pub fn has_response_flag(&self, flag: abi::envoy_dynamic_module_type_response_flag) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_access_logger_has_response_flag(self.envoy_ptr, flag)
    }
  }

  /// Get all response flags as a bitmask.
  ///
  /// Each bit corresponds to a response flag value. Use bitwise operations to check
  /// individual flags, or use [`has_response_flag`](Self::has_response_flag) for single flag
  /// checks.
  pub fn response_flags(&self) -> u64 {
    unsafe { abi::envoy_dynamic_module_callback_access_logger_get_response_flags(self.envoy_ptr) }
  }

  /// Get the upstream request attempt count, or 0 if not available.
  pub fn attempt_count(&self) -> u32 {
    self
      .get_attribute_int(abi::envoy_dynamic_module_type_attribute_id::UpstreamRequestAttemptCount)
      .unwrap_or(0) as u32
  }

  /// Get the connection termination details.
  pub fn connection_termination_details(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(
      abi::envoy_dynamic_module_type_attribute_id::ConnectionTerminationDetails,
    )
  }

  /// Get the downstream remote address (client) as an IP address buffer and port.
  ///
  /// Returns `None` if the address is not available or is not an IP address.
  pub fn downstream_remote_address(&self) -> Option<(EnvoyBuffer<'_>, u32)> {
    self.get_address(abi::envoy_dynamic_module_callback_access_logger_get_downstream_remote_address)
  }

  /// Get the downstream local address (Envoy listener) as an IP address buffer and port.
  ///
  /// Returns `None` if the address is not available or is not an IP address.
  pub fn downstream_local_address(&self) -> Option<(EnvoyBuffer<'_>, u32)> {
    self.get_address(abi::envoy_dynamic_module_callback_access_logger_get_downstream_local_address)
  }

  /// Get the upstream remote address (backend) as an IP address buffer and port.
  ///
  /// This is the remote address the upstream connection reached, which can differ from the
  /// selected host's address. Returns `None` if none was recorded, as after a failed connect, or
  /// the address is not an IP address.
  pub fn upstream_remote_address(&self) -> Option<(EnvoyBuffer<'_>, u32)> {
    self.get_address(abi::envoy_dynamic_module_callback_access_logger_get_upstream_remote_address)
  }

  /// Get the upstream local address (Envoy outbound) as an IP address buffer and port.
  ///
  /// Returns `None` if the address is not available or is not an IP address.
  pub fn upstream_local_address(&self) -> Option<(EnvoyBuffer<'_>, u32)> {
    self.get_address(abi::envoy_dynamic_module_callback_access_logger_get_upstream_local_address)
  }

  /// Get the downstream direct remote address (physical peer address before XFF processing).
  ///
  /// Returns `None` if the address is not available or is not an IP address.
  pub fn downstream_direct_remote_address(&self) -> Option<(EnvoyBuffer<'_>, u32)> {
    self.get_address(
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_direct_remote_address,
    )
  }

  /// Get the downstream direct local address (physical listener address).
  ///
  /// Returns `None` if the address is not available or is not an IP address.
  pub fn downstream_direct_local_address(&self) -> Option<(EnvoyBuffer<'_>, u32)> {
    self.get_address(
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_direct_local_address,
    )
  }

  /// Helper to retrieve an address (IP buffer + port) from an ABI callback.
  fn get_address(
    &self,
    callback: unsafe extern "C" fn(
      *mut c_void,
      *mut abi::envoy_dynamic_module_type_envoy_buffer,
      *mut u32,
    ) -> bool,
  ) -> Option<(EnvoyBuffer<'_>, u32)> {
    let mut address = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: ptr::null_mut(),
      length: 0,
    };
    let mut port: u32 = 0;
    if unsafe { callback(self.envoy_ptr, &mut address, &mut port) } {
      Some((
        unsafe { EnvoyBuffer::new_from_raw(address.ptr as *const u8, address.length) },
        port,
      ))
    } else {
      None
    }
  }

  /// Get the upstream transport failure reason.
  pub fn upstream_transport_failure_reason(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(
      abi::envoy_dynamic_module_type_attribute_id::UpstreamTransportFailureReason,
    )
  }

  /// Get the JA3 fingerprint hash from the downstream connection.
  pub fn ja3_hash(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_envoy_buffer(abi::envoy_dynamic_module_callback_access_logger_get_ja3_hash)
  }

  /// Get the JA4 fingerprint hash from the downstream connection.
  pub fn ja4_hash(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_envoy_buffer(abi::envoy_dynamic_module_callback_access_logger_get_ja4_hash)
  }

  /// Get the downstream transport failure reason.
  pub fn downstream_transport_failure_reason(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(
      abi::envoy_dynamic_module_type_attribute_id::ConnectionTransportFailureReason,
    )
  }

  /// Get the byte size of request headers (uncompressed).
  pub fn request_headers_bytes(&self) -> u64 {
    unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_request_headers_bytes(self.envoy_ptr)
    }
  }

  /// Get the byte size of response headers (uncompressed).
  pub fn response_headers_bytes(&self) -> u64 {
    unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_response_headers_bytes(self.envoy_ptr)
    }
  }

  /// Get the byte size of response trailers (uncompressed).
  pub fn response_trailers_bytes(&self) -> u64 {
    unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_response_trailers_bytes(self.envoy_ptr)
    }
  }

  /// Get the upstream protocol (e.g., "HTTP/1.1", "HTTP/2").
  pub fn upstream_protocol(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_envoy_buffer(abi::envoy_dynamic_module_callback_access_logger_get_upstream_protocol)
  }

  /// Get the upstream connection pool ready duration in nanoseconds, or -1 if not available.
  pub fn upstream_connection_pool_ready_duration_ns(&self) -> i64 {
    unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_upstream_pool_ready_duration_ns(
        self.envoy_ptr,
      )
    }
  }

  /// Get the downstream TLS version (e.g., "TLSv1.2", "TLSv1.3").
  pub fn downstream_tls_version(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(abi::envoy_dynamic_module_type_attribute_id::ConnectionTlsVersion)
  }

  /// Get the downstream peer certificate subject (e.g., "CN=client").
  pub fn downstream_peer_subject(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(
      abi::envoy_dynamic_module_type_attribute_id::ConnectionSubjectPeerCertificate,
    )
  }

  /// Get the downstream peer certificate SHA-256 digest.
  pub fn downstream_peer_cert_digest(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(
      abi::envoy_dynamic_module_type_attribute_id::ConnectionSha256PeerCertificateDigest,
    )
  }

  /// Get the downstream TLS cipher suite.
  ///
  /// The returned buffer uses thread-local storage and is valid until the next call to
  /// this method or [`upstream_tls_cipher`](Self::upstream_tls_cipher) on the same thread.
  pub fn downstream_tls_cipher(&self) -> Option<EnvoyBuffer<'_>> {
    self
      .get_envoy_buffer(abi::envoy_dynamic_module_callback_access_logger_get_downstream_tls_cipher)
  }

  /// Get the downstream TLS session ID.
  pub fn downstream_tls_session_id(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_envoy_buffer(
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_tls_session_id,
    )
  }

  /// Get the downstream peer certificate issuer.
  pub fn downstream_peer_issuer(&self) -> Option<EnvoyBuffer<'_>> {
    self
      .get_envoy_buffer(abi::envoy_dynamic_module_callback_access_logger_get_downstream_peer_issuer)
  }

  /// Get the downstream peer certificate serial number.
  pub fn downstream_peer_serial(&self) -> Option<EnvoyBuffer<'_>> {
    self
      .get_envoy_buffer(abi::envoy_dynamic_module_callback_access_logger_get_downstream_peer_serial)
  }

  /// Get the downstream peer certificate SHA-1 fingerprint.
  pub fn downstream_peer_fingerprint_1(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_envoy_buffer(
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_peer_fingerprint_1,
    )
  }

  /// Get the downstream local certificate subject (Envoy's own certificate).
  pub fn downstream_local_subject(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(
      abi::envoy_dynamic_module_type_attribute_id::ConnectionSubjectLocalCertificate,
    )
  }

  /// Check if the downstream peer certificate was presented.
  pub fn downstream_peer_cert_presented(&self) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_presented(
        self.envoy_ptr,
      )
    }
  }

  /// Check if the downstream peer certificate was validated.
  pub fn downstream_peer_cert_validated(&self) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_validated(
        self.envoy_ptr,
      )
    }
  }

  /// Get the downstream peer certificate validity start time as epoch seconds.
  ///
  /// Returns 0 if the certificate or validity time is not available.
  pub fn downstream_peer_cert_v_start(&self) -> i64 {
    unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_v_start(
        self.envoy_ptr,
      )
    }
  }

  /// Get the downstream peer certificate validity end time as epoch seconds.
  ///
  /// Returns 0 if the certificate or validity time is not available.
  pub fn downstream_peer_cert_v_end(&self) -> i64 {
    unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_peer_cert_v_end(
        self.envoy_ptr,
      )
    }
  }

  /// Get the URI Subject Alternative Names from the downstream peer certificate.
  pub fn downstream_peer_uri_san(&self) -> Vec<EnvoyBuffer<'_>> {
    self.get_san_list(
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_peer_uri_san_size,
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_peer_uri_san,
    )
  }

  /// Get the URI Subject Alternative Names from the downstream local certificate.
  pub fn downstream_local_uri_san(&self) -> Vec<EnvoyBuffer<'_>> {
    self.get_san_list(
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_local_uri_san_size,
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_local_uri_san,
    )
  }

  /// Get the DNS Subject Alternative Names from the downstream peer certificate.
  pub fn downstream_peer_dns_san(&self) -> Vec<EnvoyBuffer<'_>> {
    self.get_san_list(
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_peer_dns_san_size,
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_peer_dns_san,
    )
  }

  /// Get the DNS Subject Alternative Names from the downstream local certificate.
  pub fn downstream_local_dns_san(&self) -> Vec<EnvoyBuffer<'_>> {
    self.get_san_list(
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_local_dns_san_size,
      abi::envoy_dynamic_module_callback_access_logger_get_downstream_local_dns_san,
    )
  }

  /// Get the upstream connection ID, or `None` if not available.
  pub fn upstream_connection_id(&self) -> Option<NonZero<u64>> {
    NonZero::new(unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_upstream_connection_id(self.envoy_ptr)
    })
  }

  /// Get the upstream TLS version (e.g., "TLSv1.2", "TLSv1.3").
  pub fn upstream_tls_version(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(abi::envoy_dynamic_module_type_attribute_id::UpstreamTlsVersion)
  }

  /// Get the upstream TLS cipher suite.
  ///
  /// The returned buffer uses thread-local storage and is valid until the next call to
  /// this method or [`downstream_tls_cipher`](Self::downstream_tls_cipher) on the same thread.
  pub fn upstream_tls_cipher(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_envoy_buffer(abi::envoy_dynamic_module_callback_access_logger_get_upstream_tls_cipher)
  }

  /// Get the upstream TLS session ID.
  pub fn upstream_tls_session_id(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_envoy_buffer(
      abi::envoy_dynamic_module_callback_access_logger_get_upstream_tls_session_id,
    )
  }

  /// Get the upstream peer certificate subject.
  pub fn upstream_peer_subject(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(
      abi::envoy_dynamic_module_type_attribute_id::UpstreamSubjectPeerCertificate,
    )
  }

  /// Get the upstream peer certificate issuer.
  pub fn upstream_peer_issuer(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_envoy_buffer(abi::envoy_dynamic_module_callback_access_logger_get_upstream_peer_issuer)
  }

  /// Get the upstream local certificate subject (Envoy's own certificate for the upstream
  /// connection).
  pub fn upstream_local_subject(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(
      abi::envoy_dynamic_module_type_attribute_id::UpstreamSubjectLocalCertificate,
    )
  }

  /// Get the upstream peer certificate SHA-256 digest.
  pub fn upstream_peer_cert_digest(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(
      abi::envoy_dynamic_module_type_attribute_id::UpstreamSha256PeerCertificateDigest,
    )
  }

  /// Get the upstream peer certificate validity start time as epoch seconds.
  ///
  /// Returns 0 if the certificate or validity time is not available.
  pub fn upstream_peer_cert_v_start(&self) -> i64 {
    unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_v_start(
        self.envoy_ptr,
      )
    }
  }

  /// Get the upstream peer certificate validity end time as epoch seconds.
  ///
  /// Returns 0 if the certificate or validity time is not available.
  pub fn upstream_peer_cert_v_end(&self) -> i64 {
    unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_upstream_peer_cert_v_end(self.envoy_ptr)
    }
  }

  /// Get the URI Subject Alternative Names from the upstream peer certificate.
  pub fn upstream_peer_uri_san(&self) -> Vec<EnvoyBuffer<'_>> {
    self.get_san_list(
      abi::envoy_dynamic_module_callback_access_logger_get_upstream_peer_uri_san_size,
      abi::envoy_dynamic_module_callback_access_logger_get_upstream_peer_uri_san,
    )
  }

  /// Get the URI Subject Alternative Names from the upstream local certificate.
  pub fn upstream_local_uri_san(&self) -> Vec<EnvoyBuffer<'_>> {
    self.get_san_list(
      abi::envoy_dynamic_module_callback_access_logger_get_upstream_local_uri_san_size,
      abi::envoy_dynamic_module_callback_access_logger_get_upstream_local_uri_san,
    )
  }

  /// Get the DNS Subject Alternative Names from the upstream peer certificate.
  pub fn upstream_peer_dns_san(&self) -> Vec<EnvoyBuffer<'_>> {
    self.get_san_list(
      abi::envoy_dynamic_module_callback_access_logger_get_upstream_peer_dns_san_size,
      abi::envoy_dynamic_module_callback_access_logger_get_upstream_peer_dns_san,
    )
  }

  /// Get the DNS Subject Alternative Names from the upstream local certificate.
  pub fn upstream_local_dns_san(&self) -> Vec<EnvoyBuffer<'_>> {
    self.get_san_list(
      abi::envoy_dynamic_module_callback_access_logger_get_upstream_local_dns_san_size,
      abi::envoy_dynamic_module_callback_access_logger_get_upstream_local_dns_san,
    )
  }

  /// Get the request ID (stream ID).
  pub fn request_id(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_attribute_string(abi::envoy_dynamic_module_type_attribute_id::RequestId)
  }

  /// Get a response trailer value by key.
  pub fn get_response_trailer(&self, key: &str) -> Option<EnvoyBuffer<'_>> {
    self.get_header_value(
      abi::envoy_dynamic_module_type_http_header_type::ResponseTrailer,
      key,
      0,
    )
  }

  /// Get a value from the filter state. A bytes value, such as one an HTTP filter set with
  /// `set_filter_state_bytes`, is returned as stored, and any other object as its serialized
  /// string.
  ///
  /// Returns `None` if the key is absent or its object cannot be serialized.
  pub fn get_filter_state(&self, key: &str) -> Option<EnvoyBuffer<'_>> {
    let key_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: key.as_ptr() as *const _,
      length: key.len(),
    };
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: ptr::null_mut(),
      length: 0,
    };
    if unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_filter_state(
        self.envoy_ptr,
        key_buf,
        &mut result,
      )
    } {
      Some(unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const u8, result.length) })
    } else {
      None
    }
  }

  /// Read a string field of a filter state object without serializing the object.
  ///
  /// `source` selects the logged stream's filter state or the filter state of the connection used
  /// by its selected upstream attempt. Returns `None` if the source has no filter state, if no
  /// object is stored under `key`, if the object has no field access or no value for `field`, or
  /// if the field holds an integer. The value is borrowed for this log callback; copy it before
  /// retaining it asynchronously.
  pub fn get_filter_state_field_string(
    &self,
    source: abi::envoy_dynamic_module_type_filter_state_source,
    key: &str,
    field: &str,
  ) -> Option<EnvoyBuffer<'_>> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: ptr::null_mut(),
      length: 0,
    };
    if unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_filter_state_field_string(
        self.envoy_ptr,
        source,
        abi::envoy_dynamic_module_type_module_buffer {
          ptr: key.as_ptr() as *const _,
          length: key.len(),
        },
        abi::envoy_dynamic_module_type_module_buffer {
          ptr: field.as_ptr() as *const _,
          length: field.len(),
        },
        &mut result,
      )
    } {
      Some(unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const u8, result.length) })
    } else {
      None
    }
  }

  /// Read an integer field of a filter state object without serializing the object.
  ///
  /// Returns `None` in the same cases as [`Self::get_filter_state_field_string`], except that a
  /// string field returns `None` and an integer field returns its value.
  pub fn get_filter_state_field_int(
    &self,
    source: abi::envoy_dynamic_module_type_filter_state_source,
    key: &str,
    field: &str,
  ) -> Option<i64> {
    let mut result: i64 = 0;
    if unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_filter_state_field_int(
        self.envoy_ptr,
        source,
        abi::envoy_dynamic_module_type_module_buffer {
          ptr: key.as_ptr() as *const _,
          length: key.len(),
        },
        abi::envoy_dynamic_module_type_module_buffer {
          ptr: field.as_ptr() as *const _,
          length: field.len(),
        },
        &mut result,
      )
    } {
      Some(result)
    } else {
      None
    }
  }

  /// Get the trace ID of the active span.
  ///
  /// Returns `None` if the log has no active span or its trace ID is empty.
  pub fn get_trace_id(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_envoy_buffer(abi::envoy_dynamic_module_callback_access_logger_get_trace_id)
  }

  /// Get the span ID of the active span.
  ///
  /// Returns `None` if the log has no active span or its span ID is empty.
  pub fn get_span_id(&self) -> Option<EnvoyBuffer<'_>> {
    self.get_envoy_buffer(abi::envoy_dynamic_module_callback_access_logger_get_span_id)
  }

  /// Get the number of headers of the specified type.
  ///
  /// The supported header types are `RequestHeader`, `ResponseHeader`, and `ResponseTrailer`.
  pub fn get_headers_count(
    &self,
    header_type: abi::envoy_dynamic_module_type_http_header_type,
  ) -> usize {
    unsafe {
      abi::envoy_dynamic_module_callback_access_logger_get_headers_size(self.envoy_ptr, header_type)
    }
  }

  /// Get all headers of the specified type as key-value `EnvoyBuffer` pairs.
  ///
  /// The supported header types are `RequestHeader`, `ResponseHeader`, and `ResponseTrailer`.
  /// Returns an empty vector if the header map is not available.
  pub fn get_all_headers(
    &self,
    header_type: abi::envoy_dynamic_module_type_http_header_type,
  ) -> Vec<(EnvoyBuffer<'_>, EnvoyBuffer<'_>)> {
    crate::utility::collect_headers(
      || self.get_headers_count(header_type),
      |headers| unsafe {
        abi::envoy_dynamic_module_callback_access_logger_get_headers(
          self.envoy_ptr,
          header_type,
          headers,
        )
      },
    )
  }

  /// Helper to retrieve an `EnvoyBuffer` from an ABI callback.
  fn get_envoy_buffer(
    &self,
    callback: unsafe extern "C" fn(
      *mut c_void,
      *mut abi::envoy_dynamic_module_type_envoy_buffer,
    ) -> bool,
  ) -> Option<EnvoyBuffer<'_>> {
    let mut buffer = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: ptr::null_mut(),
      length: 0,
    };
    if unsafe { callback(self.envoy_ptr, &mut buffer) } {
      Some(unsafe { EnvoyBuffer::new_from_raw(buffer.ptr as *const u8, buffer.length) })
    } else {
      None
    }
  }

  /// Helper to retrieve a list of SAN buffers from size + data ABI callbacks.
  fn get_san_list(
    &self,
    size_cb: unsafe extern "C" fn(*mut c_void) -> usize,
    data_cb: unsafe extern "C" fn(
      *mut c_void,
      *mut abi::envoy_dynamic_module_type_envoy_buffer,
    ) -> bool,
  ) -> Vec<EnvoyBuffer<'_>> {
    let count = unsafe { size_cb(self.envoy_ptr) };
    if count == 0 {
      return Vec::new();
    }

    let mut buffers: Vec<EnvoyBuffer> = Vec::with_capacity(count);
    if !unsafe {
      data_cb(
        self.envoy_ptr,
        buffers.as_mut_ptr() as *mut abi::envoy_dynamic_module_type_envoy_buffer,
      )
    } {
      return Vec::new();
    }
    unsafe {
      buffers.set_len(count);
    }
    buffers.retain(|buf| !buf.as_slice().is_empty());
    buffers
  }
}

impl abi::envoy_dynamic_module_type_response_flag {
  /// Returns the single bit this flag occupies in a response-flag bitmask.
  //
  /// Returns `u64` to match [`LogContext::response_flags`].
  pub const fn to_bitmask(self) -> u64 {
    1u64 << (self as u32)
  }

  /// Returns an iterator over every known flag set in `bitmask`, lowest bit first.
  pub fn iter_from_bitmask(bitmask: u64) -> ResponseFlagBitmaskIter {
    ResponseFlagBitmaskIter {
      remaining: bitmask & Self::VALID_RESPONSE_FLAG_MASK,
    }
  }

  const VALID_RESPONSE_FLAG_MASK: u64 = {
    let variants = <Self as strum::VariantArray>::VARIANTS;
    let mut mask = 0u64;
    let mut i = 0;
    while i < variants.len() {
      mask |= variants[i].to_bitmask();
      i += 1;
    }
    mask
  };
}

/// [Iterator] over the known response flags set in a bitmask.
#[derive(Copy, Clone, Debug)]
pub struct ResponseFlagBitmaskIter {
  remaining: u64,
}

impl Iterator for ResponseFlagBitmaskIter {
  type Item = abi::envoy_dynamic_module_type_response_flag;

  fn next(&mut self) -> Option<Self::Item> {
    if self.remaining == 0 {
      return None;
    }
    let bit = self.remaining.trailing_zeros(); // Always < 64, so fits in a u32 bit index.
    self.remaining &= self.remaining - 1; // Clear the lowest set bit.
    abi::envoy_dynamic_module_type_response_flag::from_repr(bit)
  }

  fn size_hint(&self) -> (usize, Option<usize>) {
    let len = self.len();
    (len, Some(len))
  }
}

impl ExactSizeIterator for ResponseFlagBitmaskIter {
  fn len(&self) -> usize {
    self.remaining.count_ones() as usize
  }
}

/// Wrapper that stores the trait object together with the config-scope Envoy pointer.
///
/// Envoy does not re-pass the config-scope pointer to the per-worker logger callback, so the
/// SDK captures it at config creation and reuses it to build a [`MetricsContext`] in
/// [`envoy_dynamic_module_on_access_logger_new`].
struct AccessLoggerConfigHandle {
  inner: Box<dyn AccessLoggerConfig>,
  config_envoy_ptr: *mut c_void,
}

// SAFETY: `inner` is `Send + Sync` via the `AccessLoggerConfig` bound. `config_envoy_ptr`
// addresses Envoy's `DynamicModuleAccessLogConfig`, which is thread-safe for the operations
// invoked through `MetricsContext`.
unsafe impl Send for AccessLoggerConfigHandle {}
unsafe impl Sync for AccessLoggerConfigHandle {}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_access_logger_config_new(
    config_envoy_ptr: *mut c_void,
    name: abi::envoy_dynamic_module_type_envoy_buffer,
    config: abi::envoy_dynamic_module_type_envoy_buffer,
  ) -> *const c_void {
    // SAFETY: `name` is a protobuf string (UTF-8 by contract) and `config` is opaque bytes.
    // The helpers additionally tolerate `(nullptr, 0)` empty inputs, and `str_lossy_from_raw`
    // substitutes `U+FFFD` for any malformed UTF-8 rather than triggering UB.
    let name_str =
      unsafe { crate::ffi_helpers::str_lossy_from_raw(name.ptr as *const u8, name.length) };
    let config_bytes = unsafe {
      crate::ffi_helpers::slice_from_raw_or_empty(config.ptr as *const u8, config.length)
    };
    let ctx = ConfigContext::new(config_envoy_ptr);

    envoy_dynamic_module_on_access_logger_config_new_impl(
      &ctx,
      name_str.as_ref(),
      config_bytes,
      crate::NEW_ACCESS_LOGGER_CONFIG_FUNCTION
        .get()
        .expect("NEW_ACCESS_LOGGER_CONFIG_FUNCTION must be set"),
      config_envoy_ptr,
    )
  }
  on_panic = ptr::null()
}

/// Testable wrapper for [`envoy_dynamic_module_on_access_logger_config_new`].
///
/// Mirrors `http::envoy_dynamic_module_on_http_filter_config_new_impl`: the FFI entry point
/// extracts the inputs and resolves the registered factory; this function performs the
/// `Option`-to-pointer conversion that unit tests can drive directly.
pub fn envoy_dynamic_module_on_access_logger_config_new_impl(
  ctx: &ConfigContext,
  name: &str,
  config: &[u8],
  new_fn: &crate::NewAccessLoggerConfigFunction,
  config_envoy_ptr: *mut c_void,
) -> *const c_void {
  match new_fn(ctx, name, config) {
    Some(inner) => Box::into_raw(Box::new(AccessLoggerConfigHandle {
      inner,
      config_envoy_ptr,
    })) as *const c_void,
    None => ptr::null(),
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_access_logger_config_destroy(
    config_ptr: *const c_void,
  ) {
    drop(Box::from_raw(config_ptr as *mut AccessLoggerConfigHandle));
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_access_logger_new(
    config_ptr: *const c_void,
    logger_envoy_ptr: *mut c_void,
  ) -> *const c_void {
    let handle = &*(config_ptr as *const AccessLoggerConfigHandle);
    let metrics = MetricsContext::new(handle.config_envoy_ptr);
    let logger: Box<dyn AccessLogger> = handle.inner.create_logger(metrics, logger_envoy_ptr);
    crate::wrap_into_c_void_ptr!(logger)
  }
  on_panic = ptr::null()
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_access_logger_log(
    envoy_ptr: *mut c_void,
    logger_ptr: *mut c_void,
    log_type: abi::envoy_dynamic_module_type_access_log_type,
  ) {
    let logger = &mut *(logger_ptr as *mut Box<dyn AccessLogger>);
    let access_log_type = AccessLogType::from_abi(log_type);
    let ctx = LogContext::new(envoy_ptr, access_log_type);
    logger.log(&ctx);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_access_logger_destroy(logger_ptr: *mut c_void) {
    crate::drop_wrapped_c_void_ptr!(logger_ptr, AccessLogger);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_access_logger_flush(logger_ptr: *mut c_void) {
    let logger = &mut *(logger_ptr as *mut Box<dyn AccessLogger>);
    logger.flush();
  }
}

/// Declare access-logger entry points for a single user-supplied config type.
///
/// This is the legacy single-config entry point. New callers should prefer
/// [`crate::declare_all_init_functions!`]'s `access_logger:` arm, which dispatches to
/// different config types by `logger_name` and lets a single module host multiple loggers.
///
/// Like every other single-type init macro in the SDK (for example
/// [`crate::declare_bootstrap_init_functions!`] or
/// [`crate::declare_cluster_init_functions!`]), this macro emits
/// `envoy_dynamic_module_on_program_init` and therefore cannot be combined with another
/// init macro in the same crate.
///
/// # Example
///
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::access_log::*;
/// use envoy_proxy_dynamic_modules_rust_sdk::declare_access_logger;
///
/// struct MyLoggerConfig {
///   format: String,
///   logs_counter: CounterHandle,
/// }
///
/// impl AccessLoggerConfig for MyLoggerConfig {
///   fn new(ctx: &ConfigContext, _name: &str, config: &[u8]) -> Result<Self, String> {
///     let logs_counter = ctx
///       .define_counter("logs_total")
///       .ok_or("Failed to define counter")?;
///     Ok(Self {
///       format: String::from_utf8_lossy(config).to_string(),
///       logs_counter,
///     })
///   }
///
///   fn create_logger(
///     &self,
///     metrics: MetricsContext,
///     _logger_envoy_ptr: *mut std::ffi::c_void,
///   ) -> Box<dyn AccessLogger> {
///     Box::new(MyLogger {
///       format: self.format.clone(),
///       logs_counter: self.logs_counter,
///       metrics,
///     })
///   }
/// }
///
/// struct MyLogger {
///   format: String,
///   logs_counter: CounterHandle,
///   metrics: MetricsContext,
/// }
///
/// impl AccessLogger for MyLogger {
///   fn log(&mut self, ctx: &LogContext) {
///     self.metrics.increment_counter(self.logs_counter, 1);
///     if let Some(code) = ctx.response_code() {
///       println!("Response: {}", code);
///     }
///   }
/// }
///
/// declare_access_logger!(MyLoggerConfig);
/// ```
#[macro_export]
macro_rules! declare_access_logger {
  ($config_type:ty) => {
    #[export_name = $crate::__export_name!("envoy_dynamic_module_on_program_init")]
    pub extern "C" fn envoy_dynamic_module_on_program_init() -> *const ::std::os::raw::c_char {
      fn __single_access_logger_factory(
        ctx: &$crate::access_log::ConfigContext,
        name: &str,
        config: &[u8],
      ) -> ::std::option::Option<::std::boxed::Box<dyn $crate::access_log::AccessLoggerConfig>> {
        match <$config_type as $crate::access_log::AccessLoggerConfig>::new(ctx, name, config) {
          Ok(c) => ::std::option::Option::Some(::std::boxed::Box::new(c)
            as ::std::boxed::Box<dyn $crate::access_log::AccessLoggerConfig>),
          Err(_) => ::std::option::Option::None,
        }
      }
      match ::std::panic::catch_unwind(::std::panic::AssertUnwindSafe(|| {
        $crate::set_factory_once!(
          $crate::NEW_ACCESS_LOGGER_CONFIG_FUNCTION,
          __single_access_logger_factory as $crate::NewAccessLoggerConfigFunction,
          "NEW_ACCESS_LOGGER_CONFIG_FUNCTION"
        );
        $crate::abi::envoy_dynamic_modules_abi_version.as_ptr() as *const ::std::os::raw::c_char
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

#[cfg(test)]
mod tests {
  use super::*;
  use std::collections::HashSet;

  #[test]
  fn metric_handles_are_comparable_and_hashable() {
    let a = CounterHandle { id: 1 };
    let b = CounterHandle { id: 1 };
    let c = CounterHandle { id: 2 };
    assert_eq!(a, b);
    assert_ne!(a, c);

    let mut set = HashSet::new();
    set.insert(a);
    assert!(!set.insert(b));
    assert!(set.insert(c));

    assert_eq!(GaugeHandle { id: 1 }, GaugeHandle { id: 1 });
    assert_eq!(HistogramHandle { id: 3 }, HistogramHandle { id: 3 });
  }

  #[test]
  fn bytes_info_is_copyable_and_comparable() {
    let a = BytesInfo::default();
    let b = a;
    assert_eq!(a, b);

    let c = DownstreamWireBytes::default();
    let d = c;
    assert_eq!(c, d);
  }
}
