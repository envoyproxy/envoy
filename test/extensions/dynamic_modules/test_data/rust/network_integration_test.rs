use envoy_proxy_dynamic_modules_rust_sdk::*;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};

declare_network_filter_init_functions!(init, new_network_filter_config_fn);

/// This implements the [`envoy_proxy_dynamic_modules_rust_sdk::ProgramInitFunction`] signature.
fn init() -> bool {
  true
}

/// This implements the [`envoy_proxy_dynamic_modules_rust_sdk::NewNetworkFilterConfigFunction`]
/// signature.
fn new_network_filter_config_fn<EC: EnvoyNetworkFilterConfig, ENF: EnvoyNetworkFilter>(
  envoy_filter_config: &mut EC,
  name: &str,
  config: &[u8],
) -> Option<Box<dyn NetworkFilterConfig<ENF>>> {
  match name {
    "flow_control" => Some(Box::new(FlowControlFilterConfig)),
    "connection_state" => {
      // Emit a metric directly from the config context (no per-connection filter), exercising the
      // config-scoped emission path. This would typically be done from a scheduled background task.
      let config_total = envoy_filter_config.define_counter("config_total").unwrap();
      envoy_filter_config
        .increment_counter(config_total, 1)
        .unwrap();
      Some(Box::new(ConnectionStateFilterConfig))
    },
    "half_close" => Some(Box::new(HalfCloseFilterConfig)),
    "buffer_limits" => Some(Box::new(BufferLimitsFilterConfig)),
    "dynamic_metadata" => Some(Box::new(DynamicMetadataFilterConfig)),
    "upstream_connection_id" => Some(Box::new(UpstreamConnectionIdFilterConfig)),
    "read_attributes" => Some(Box::new(ReadAttributesFilterConfig)),
    "http_callout_reentrancy_probe" => Some(Box::new(HttpCalloutReentrancyProbeFilterConfig::new(
      envoy_filter_config,
    ))),
    "load_shed_point" => Some(Box::new(LoadShedPointFilterConfig {
      load_shed_point: envoy_filter_config
        .get_load_shed_point(std::str::from_utf8(config).unwrap()),
    })),
    "access_log_reporter" => Some(Box::new(AccessLogReporterFilterConfig)),
    "write_buffer_drained" => Some(Box::new(WriteBufferDrainedFilterConfig::new(
      envoy_filter_config,
    ))),
    "timer" => Some(Box::new(TimerFilterConfig::new(envoy_filter_config))),
    "config_timer" => Some(Box::new(ConfigTimerFilterConfig::new(envoy_filter_config))),
    "owned_slices" => Some(Box::new(OwnedSlicesFilterConfig::new(envoy_filter_config))),
    "slice_handback" => Some(Box::new(SliceHandBackFilterConfig::new(
      envoy_filter_config,
      false,
    ))),
    "slice_handback_deferred" => Some(Box::new(SliceHandBackFilterConfig::new(
      envoy_filter_config,
      true,
    ))),
    _ => panic!("unknown filter name: {name}"),
  }
}

// =============================================================================
// Flow Control Test Filter
// =============================================================================

// Tests read_disable/read_enabled for implementing back-pressure.
// On the first read, the filter disables reads, verifies the state transition,
// then re-enables reads and verifies the connection is readable again.
struct FlowControlFilterConfig;

impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for FlowControlFilterConfig {
  fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
    Box::new(FlowControlFilter {
      reads_disabled: std::cell::Cell::new(false),
    })
  }
}

struct FlowControlFilter {
  // Cell, since the hooks take `&self` and Envoy can re-enter them.
  reads_disabled: std::cell::Cell<bool>,
}

impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for FlowControlFilter {
  fn on_new_connection(
    &self,
    _envoy_filter: &mut ENF,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  fn on_read(
    &self,
    envoy_filter: &mut ENF,
    _data_length: usize,
    _end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    if !self.reads_disabled.get() {
      // Disable reads to apply back-pressure.
      let status = envoy_filter.read_disable(true);
      assert_eq!(
        status,
        abi::envoy_dynamic_module_type_network_read_disable_status::TransitionedToReadDisabled
      );
      assert!(!envoy_filter.read_enabled());
      self.reads_disabled.set(true);

      // Re-enable reads immediately so the connection can proceed.
      let status = envoy_filter.read_disable(false);
      assert_eq!(
        status,
        abi::envoy_dynamic_module_type_network_read_disable_status::TransitionedToReadEnabled
      );
      assert!(envoy_filter.read_enabled());
    }
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  fn on_write(
    &self,
    _envoy_filter: &mut ENF,
    _data_length: usize,
    _end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  fn on_event(
    &self,
    _envoy_filter: &mut ENF,
    _event: abi::envoy_dynamic_module_type_network_connection_event,
  ) {
  }
}

// =============================================================================
// Connection State Test Filter
// =============================================================================

// Tests get_connection_state by verifying the connection is Open during data processing.
struct ConnectionStateFilterConfig;

impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for ConnectionStateFilterConfig {
  fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
    Box::new(ConnectionStateFilter)
  }
}

struct ConnectionStateFilter;

impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for ConnectionStateFilter {
  fn on_new_connection(
    &self,
    envoy_filter: &mut ENF,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    // Connection should be open when new_connection is called.
    assert_eq!(
      envoy_filter.get_connection_state(),
      abi::envoy_dynamic_module_type_network_connection_state::Open
    );
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  fn on_read(
    &self,
    envoy_filter: &mut ENF,
    _data_length: usize,
    _end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    // Connection should still be open during reads.
    assert_eq!(
      envoy_filter.get_connection_state(),
      abi::envoy_dynamic_module_type_network_connection_state::Open
    );
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  fn on_write(
    &self,
    envoy_filter: &mut ENF,
    _data_length: usize,
    _end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    // Connection should still be open during writes.
    assert_eq!(
      envoy_filter.get_connection_state(),
      abi::envoy_dynamic_module_type_network_connection_state::Open
    );
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  fn on_event(
    &self,
    _envoy_filter: &mut ENF,
    _event: abi::envoy_dynamic_module_type_network_connection_event,
  ) {
  }
}

// =============================================================================
// Half-Close Test Filter
// =============================================================================

// Tests enable_half_close/is_half_close_enabled by enabling half-close semantics on the
// connection.
struct HalfCloseFilterConfig;

impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for HalfCloseFilterConfig {
  fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
    Box::new(HalfCloseFilter)
  }
}

struct HalfCloseFilter;

impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for HalfCloseFilter {
  fn on_new_connection(
    &self,
    envoy_filter: &mut ENF,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    // Verify half-close is already enabled by the TCP proxy filter in the chain.
    assert!(envoy_filter.is_half_close_enabled());
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  fn on_read(
    &self,
    envoy_filter: &mut ENF,
    _data_length: usize,
    _end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    // Test toggling half-close: disable then re-enable.
    envoy_filter.enable_half_close(false);
    assert!(!envoy_filter.is_half_close_enabled());
    envoy_filter.enable_half_close(true);
    assert!(envoy_filter.is_half_close_enabled());
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  fn on_write(
    &self,
    _envoy_filter: &mut ENF,
    _data_length: usize,
    _end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  fn on_event(
    &self,
    _envoy_filter: &mut ENF,
    _event: abi::envoy_dynamic_module_type_network_connection_event,
  ) {
  }
}

// =============================================================================
// Buffer Limits Test Filter
// =============================================================================

static ABOVE_HIGH_WATERMARK_CALLED: AtomicBool = AtomicBool::new(false);
static BELOW_LOW_WATERMARK_CALLED: AtomicBool = AtomicBool::new(false);
static INITIAL_BUFFER_LIMIT: AtomicU32 = AtomicU32::new(0);

#[no_mangle]
pub extern "C" fn getAboveHighWatermarkCalled() -> bool {
  ABOVE_HIGH_WATERMARK_CALLED.load(Ordering::SeqCst)
}

#[no_mangle]
pub extern "C" fn getBelowLowWatermarkCalled() -> bool {
  BELOW_LOW_WATERMARK_CALLED.load(Ordering::SeqCst)
}

#[no_mangle]
pub extern "C" fn getInitialBufferLimit() -> u32 {
  INITIAL_BUFFER_LIMIT.load(Ordering::SeqCst)
}

// Tests get_buffer_limit/set_buffer_limits/above_high_watermark and watermark callbacks.
struct BufferLimitsFilterConfig;

impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for BufferLimitsFilterConfig {
  fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
    ABOVE_HIGH_WATERMARK_CALLED.store(false, Ordering::SeqCst);
    BELOW_LOW_WATERMARK_CALLED.store(false, Ordering::SeqCst);
    Box::new(BufferLimitsFilter)
  }
}

struct BufferLimitsFilter;

impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for BufferLimitsFilter {
  fn on_new_connection(
    &self,
    envoy_filter: &mut ENF,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    // Record initial buffer limit.
    let limit = envoy_filter.get_buffer_limit();
    INITIAL_BUFFER_LIMIT.store(limit, Ordering::SeqCst);

    // Set a new buffer limit.
    envoy_filter.set_buffer_limits(32768);
    assert_eq!(envoy_filter.get_buffer_limit(), 32768);

    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  fn on_read(
    &self,
    _envoy_filter: &mut ENF,
    _data_length: usize,
    _end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  fn on_write(
    &self,
    _envoy_filter: &mut ENF,
    _data_length: usize,
    _end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  fn on_event(
    &self,
    _envoy_filter: &mut ENF,
    _event: abi::envoy_dynamic_module_type_network_connection_event,
  ) {
  }

  fn on_above_write_buffer_high_watermark(&self, _envoy_filter: &mut ENF) {
    ABOVE_HIGH_WATERMARK_CALLED.store(true, Ordering::SeqCst);
  }

  fn on_below_write_buffer_low_watermark(&self, _envoy_filter: &mut ENF) {
    BELOW_LOW_WATERMARK_CALLED.store(true, Ordering::SeqCst);
  }
}

// =============================================================================
// Dynamic Metadata Test Filter
// =============================================================================

// Sets several string entries under one namespace via the batch setter, then reads them back to
// prove the batch and the getter round trip through the ABI. An empty batch must not create a
// namespace. It also sets a namespace from a serialized google.protobuf.Struct and a typed
// namespace from a serialized google.protobuf.Any.
struct DynamicMetadataFilterConfig;

impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for DynamicMetadataFilterConfig {
  fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
    Box::new(DynamicMetadataFilter)
  }
}

struct DynamicMetadataFilter;

impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for DynamicMetadataFilter {
  fn on_new_connection(
    &self,
    envoy_filter: &mut ENF,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    envoy_filter.set_dynamic_metadata_string_batch(
      "dynamic_modules.test",
      &[
        ("batch_key1", "batch_value1"),
        ("batch_key2", "batch_value2"),
      ],
    );
    envoy_filter.set_dynamic_metadata_string_batch("dynamic_modules.empty", &[]);

    assert_eq!(
      envoy_filter
        .get_dynamic_metadata_string("dynamic_modules.test", "batch_key1")
        .map(|value| value.as_slice().to_vec()),
      Some(b"batch_value1".to_vec())
    );
    assert_eq!(
      envoy_filter
        .get_dynamic_metadata_string("dynamic_modules.test", "batch_key2")
        .map(|value| value.as_slice().to_vec()),
      Some(b"batch_value2".to_vec())
    );
    assert!(envoy_filter
      .get_dynamic_metadata_string("dynamic_modules.empty", "batch_key1")
      .is_none());

    // Set a non-UTF-8 byte value and read it back to prove set_dynamic_metadata_bytes preserves it.
    envoy_filter.set_dynamic_metadata_bytes(
      "dynamic_modules.test",
      "bytes_key",
      &[0xff, 0x00, 0xfe],
    );
    assert_eq!(
      envoy_filter
        .get_dynamic_metadata_string("dynamic_modules.test", "bytes_key")
        .map(|value| value.as_slice().to_vec()),
      Some(vec![0xff, 0x00, 0xfe])
    );

    // A serialized google.protobuf.Struct with "k" set to "v".
    assert!(envoy_filter.set_dynamic_metadata_struct(
      "dynamic_modules.struct",
      &[0x0a, 0x08, 0x0a, 0x01, 0x6b, 0x12, 0x03, 0x1a, 0x01, 0x76],
    ));
    assert_eq!(
      envoy_filter
        .get_dynamic_metadata_string("dynamic_modules.struct", "k")
        .map(|value| value.as_slice().to_vec()),
      Some(b"v".to_vec())
    );

    // A serialized google.protobuf.Any with type URL "t/x" and value 0x01 0x02.
    assert!(envoy_filter.set_dynamic_typed_metadata(
      "dynamic_modules.typed",
      &[0x0a, 0x03, 0x74, 0x2f, 0x78, 0x12, 0x02, 0x01, 0x02],
    ));

    // A struct that does not parse and an Any without a type URL are rejected.
    assert!(!envoy_filter.set_dynamic_metadata_struct("dynamic_modules.struct", &[0x0f]));
    assert!(!envoy_filter.set_dynamic_typed_metadata("dynamic_modules.typed", &[]));

    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }
}

// =============================================================================
// Upstream Connection ID Test Filter
// =============================================================================

struct UpstreamConnectionIdFilterConfig;

impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for UpstreamConnectionIdFilterConfig {
  fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
    Box::new(UpstreamConnectionIdFilter)
  }
}

struct UpstreamConnectionIdFilter;

impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for UpstreamConnectionIdFilter {
  fn on_write(
    &self,
    envoy_filter: &mut ENF,
    _data_length: usize,
    _end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    assert_ne!(envoy_filter.get_upstream_connection_id(), None);
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }
}

// =============================================================================
// Read Attributes Test Filter
// =============================================================================

// Reads connection stream info attributes through the generic attribute getters and asserts they
// resolve once the connection is established.
struct ReadAttributesFilterConfig;

impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for ReadAttributesFilterConfig {
  fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
    Box::new(ReadAttributesFilter)
  }
}

struct ReadAttributesFilter;

impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for ReadAttributesFilter {
  fn on_new_connection(
    &self,
    envoy_filter: &mut ENF,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    assert!(envoy_filter
      .get_attribute_string(abi::envoy_dynamic_module_type_attribute_id::SourceAddress)
      .is_some());
    let connection_id = envoy_filter
      .get_attribute_int(abi::envoy_dynamic_module_type_attribute_id::ConnectionId)
      .unwrap_or(0);
    assert!(connection_id > 0);
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }
}

// =============================================================================
// HTTP Callout Reentrancy Probe Test Filter
// =============================================================================

// Issues an HTTP callout on new connection and increments a counter from on_http_callout_done. The
// unit tests complete the callout inline, so the gate must keep on_http_callout_done from running
// and the counter must stay at zero.
struct HttpCalloutReentrancyProbeFilterConfig {
  callout_done_total: EnvoyCounterId,
}

impl HttpCalloutReentrancyProbeFilterConfig {
  fn new<EC: EnvoyNetworkFilterConfig>(config: &mut EC) -> Self {
    Self {
      callout_done_total: config.define_counter("callout_done_total").unwrap(),
    }
  }
}

impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for HttpCalloutReentrancyProbeFilterConfig {
  fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
    Box::new(HttpCalloutReentrancyProbeFilter {
      callout_done_total: self.callout_done_total,
    })
  }
}

struct HttpCalloutReentrancyProbeFilter {
  callout_done_total: EnvoyCounterId,
}

impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for HttpCalloutReentrancyProbeFilter {
  fn on_new_connection(
    &self,
    envoy_filter: &mut ENF,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    let _ = envoy_filter.send_http_callout(
      "callout_cluster",
      vec![
        (":method", b"GET"),
        (":path", b"/"),
        ("host", b"example.com"),
      ],
      None,
      1000,
    );
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  fn on_http_callout_done(
    &self,
    envoy_filter: &mut ENF,
    _callout_id: u64,
    _result: abi::envoy_dynamic_module_type_http_callout_result,
    _headers: Vec<(EnvoyBuffer, EnvoyBuffer)>,
    _body_chunks: Vec<EnvoyBuffer>,
  ) {
    let _ = envoy_filter.increment_counter(self.callout_done_total, 1);
  }
}

// =============================================================================
// Write Buffer Drained Test Filter
// =============================================================================

// Enables the write buffer drained event on new connection and counts each event that finds the
// connection's write buffer empty.
struct WriteBufferDrainedFilterConfig {
  write_buffer_drained_total: EnvoyCounterId,
}

impl WriteBufferDrainedFilterConfig {
  fn new<EC: EnvoyNetworkFilterConfig>(config: &mut EC) -> Self {
    Self {
      write_buffer_drained_total: config.define_counter("write_buffer_drained_total").unwrap(),
    }
  }
}

impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for WriteBufferDrainedFilterConfig {
  fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
    Box::new(WriteBufferDrainedFilter {
      write_buffer_drained_total: self.write_buffer_drained_total,
    })
  }
}

struct WriteBufferDrainedFilter {
  write_buffer_drained_total: EnvoyCounterId,
}

impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for WriteBufferDrainedFilter {
  fn on_new_connection(
    &self,
    envoy_filter: &mut ENF,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    assert!(envoy_filter.enable_write_buffer_drained_events());
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  fn on_write_buffer_drained(&self, envoy_filter: &mut ENF) {
    if envoy_filter.get_connection_write_buffer_length() == Some(0) {
      let _ = envoy_filter.increment_counter(self.write_buffer_drained_total, 1);
    }
  }
}

// =============================================================================
// Owned Slices Test Filter
// =============================================================================

// Takes ownership of each read slice instead of copying it, upper-cases its bytes in place and
// keeps the slices across reads. At end of stream it returns the bytes to the read buffer and frees
// the slices on another thread, so the upstream gets the whole stream upper-cased in one write. A
// real filter bounds what it keeps, since the connection's buffer limit no longer does.
struct OwnedSlicesFilterConfig {
  owned_slices_taken: EnvoyCounterId,
  owned_bytes_taken: EnvoyCounterId,
}

impl OwnedSlicesFilterConfig {
  fn new<EC: EnvoyNetworkFilterConfig>(config: &mut EC) -> Self {
    Self {
      owned_slices_taken: config.define_counter("owned_slices_taken").unwrap(),
      owned_bytes_taken: config.define_counter("owned_bytes_taken").unwrap(),
    }
  }
}

impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for OwnedSlicesFilterConfig {
  fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
    Box::new(OwnedSlicesFilter {
      owned_slices_taken: self.owned_slices_taken,
      owned_bytes_taken: self.owned_bytes_taken,
      held: std::cell::RefCell::new(Vec::new()),
    })
  }
}

struct OwnedSlicesFilter {
  owned_slices_taken: EnvoyCounterId,
  owned_bytes_taken: EnvoyCounterId,
  held: std::cell::RefCell<Vec<EnvoyBufferSlice>>,
}

impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for OwnedSlicesFilter {
  fn on_read(
    &self,
    envoy_filter: &mut ENF,
    _data_length: usize,
    end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    while let Some(mut slice) = envoy_filter.take_read_buffer_front_slice() {
      slice.make_ascii_uppercase();
      let _ = envoy_filter.increment_counter(self.owned_slices_taken, 1);
      let _ = envoy_filter.increment_counter(self.owned_bytes_taken, slice.len() as u64);
      self.held.borrow_mut().push(slice);
    }
    if !end_stream {
      return abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration;
    }
    let held = std::mem::take(&mut *self.held.borrow_mut());
    for slice in &held {
      envoy_filter.append_read_buffer(slice);
    }
    std::thread::spawn(move || drop(held)).join().unwrap();
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }
}

// =============================================================================
// Slice Hand-Back Test Filter
// =============================================================================

// Takes every slice of each read and each write and hands it back to Envoy, the last one with the
// end of stream. Per direction it counts the bytes it hands back and the slices of at least 4 KiB,
// which are the ones Envoy lends without a copy today when the whole slice goes back. With
// `defer_reads` it keeps the slices of a read and hands them back in the next read, before that
// read's own, so a slice crosses from one hook to a later one, and it counts the reads it kept.
struct SliceHandBackFilterConfig {
  read: HandBackCounters,
  write: HandBackCounters,
  reads_kept: EnvoyCounterId,
  defer_reads: bool,
}

#[derive(Clone, Copy)]
struct HandBackCounters {
  bytes: EnvoyCounterId,
  long_slices: EnvoyCounterId,
}

impl HandBackCounters {
  fn new<EC: EnvoyNetworkFilterConfig>(config: &mut EC, direction: &str) -> Self {
    Self {
      bytes: config
        .define_counter(&format!("slice_handback_{direction}_bytes"))
        .unwrap(),
      long_slices: config
        .define_counter(&format!("slice_handback_{direction}_long_slices"))
        .unwrap(),
    }
  }
}

impl SliceHandBackFilterConfig {
  fn new<EC: EnvoyNetworkFilterConfig>(config: &mut EC, defer_reads: bool) -> Self {
    Self {
      read: HandBackCounters::new(config, "read"),
      write: HandBackCounters::new(config, "write"),
      reads_kept: config.define_counter("slice_handback_reads_kept").unwrap(),
      defer_reads,
    }
  }
}

impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for SliceHandBackFilterConfig {
  fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
    Box::new(SliceHandBackFilter {
      read: self.read,
      write: self.write,
      reads_kept: self.reads_kept,
      defer_reads: self.defer_reads,
      kept: std::cell::RefCell::new(Vec::new()),
    })
  }
}

struct SliceHandBackFilter {
  read: HandBackCounters,
  write: HandBackCounters,
  reads_kept: EnvoyCounterId,
  defer_reads: bool,
  // Hooks take a shared reference, so the kept slices use interior mutability.
  kept: std::cell::RefCell<Vec<EnvoyBufferSlice>>,
}

// The length from which Envoy lends a whole slice handed back today.
const LONG_SLICE_LENGTH: usize = 4096;

type TakeSlice<ENF> = fn(&mut ENF) -> Option<EnvoyBufferSlice>;
type InjectSlice<ENF> =
  fn(&mut ENF, EnvoyBufferSlice, std::ops::Range<usize>, bool) -> Result<(), EnvoyBufferSlice>;

fn take_all<ENF: EnvoyNetworkFilter>(
  envoy_filter: &mut ENF,
  take: TakeSlice<ENF>,
) -> Vec<EnvoyBufferSlice> {
  let mut slices = Vec::new();
  while let Some(slice) = take(envoy_filter) {
    slices.push(slice);
  }
  slices
}

// Counts `slices` in `counters` and hands them back through `inject`, the last one with the end of
// stream. With no slice to carry it, the filter lets the end of stream pass on its own.
fn hand_back_slices<ENF: EnvoyNetworkFilter>(
  envoy_filter: &mut ENF,
  slices: Vec<EnvoyBufferSlice>,
  inject: InjectSlice<ENF>,
  counters: HandBackCounters,
  end_stream: bool,
) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
  if slices.is_empty() && end_stream {
    return abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue;
  }
  // The counters move before the injects, which can run the rest of the chain and its stats.
  let bytes: usize = slices.iter().map(|slice| slice.len()).sum();
  let long_slices = slices
    .iter()
    .filter(|slice| slice.len() >= LONG_SLICE_LENGTH)
    .count();
  let _ = envoy_filter.increment_counter(counters.bytes, bytes as u64);
  let _ = envoy_filter.increment_counter(counters.long_slices, long_slices as u64);
  let count = slices.len();
  for (index, slice) in slices.into_iter().enumerate() {
    let length = slice.len();
    let last = end_stream && index + 1 == count;
    assert!(inject(envoy_filter, slice, 0 .. length, last).is_ok());
  }
  abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
}

impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for SliceHandBackFilter {
  fn on_read(
    &self,
    envoy_filter: &mut ENF,
    _data_length: usize,
    end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    let taken = take_all(envoy_filter, ENF::take_read_buffer_front_slice);
    let slices = if self.defer_reads {
      let mut slices = std::mem::take(&mut *self.kept.borrow_mut());
      if end_stream {
        slices.extend(taken);
      } else if !taken.is_empty() {
        let _ = envoy_filter.increment_counter(self.reads_kept, 1);
        *self.kept.borrow_mut() = taken;
      }
      slices
    } else {
      taken
    };
    hand_back_slices(
      envoy_filter,
      slices,
      ENF::inject_read_buffer_slice,
      self.read,
      end_stream,
    )
  }

  fn on_write(
    &self,
    envoy_filter: &mut ENF,
    _data_length: usize,
    end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    let taken = take_all(envoy_filter, ENF::take_write_buffer_front_slice);
    hand_back_slices(
      envoy_filter,
      taken,
      ENF::inject_write_buffer_slice,
      self.write,
      end_stream,
    )
  }
}

// =============================================================================
// Timer Test Filter
// =============================================================================

// Creates a timer on a new connection, re-arms it from the fired hook until it has fired three
// times, then drops its owning handle from inside the hook and keeps using the reference the hook
// received, which Envoy keeps valid until the hook returns.
struct TimerFilterConfig {
  timer_fired_total: EnvoyCounterId,
}

impl TimerFilterConfig {
  fn new<EC: EnvoyNetworkFilterConfig>(config: &mut EC) -> Self {
    Self {
      timer_fired_total: config.define_counter("timer_fired_total").unwrap(),
    }
  }
}

impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for TimerFilterConfig {
  fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
    Box::new(TimerFilter {
      timer_fired_total: self.timer_fired_total,
      timer: std::cell::RefCell::new(None),
      fires: std::cell::Cell::new(0),
    })
  }
}

struct TimerFilter {
  timer_fired_total: EnvoyCounterId,
  // Hooks take a shared reference, so per-connection state uses interior mutability.
  timer: std::cell::RefCell<Option<Box<dyn EnvoyNetworkFilterTimer>>>,
  fires: std::cell::Cell<u32>,
}

impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for TimerFilter {
  fn on_new_connection(
    &self,
    envoy_filter: &mut ENF,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    let timer = envoy_filter.new_timer().expect("timer should be created");
    assert!(!timer.enabled());
    timer.enable(std::time::Duration::from_millis(10));
    assert!(timer.enabled());
    *self.timer.borrow_mut() = Some(timer);
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  fn on_timer_fired(&self, envoy_filter: &mut ENF, timer: &dyn EnvoyNetworkFilterTimer) {
    assert_eq!(timer.id(), self.timer.borrow().as_ref().unwrap().id());
    let _ = envoy_filter.increment_counter(self.timer_fired_total, 1);
    self.fires.set(self.fires.get() + 1);
    if self.fires.get() < 3 {
      timer.enable(std::time::Duration::from_millis(10));
    } else {
      // Dropping the owning handle here is safe: Envoy defers the deletion until this returns.
      *self.timer.borrow_mut() = None;
      assert!(!timer.enabled());
    }
  }
}

// =============================================================================
// Config Timer Test Filter
// =============================================================================

// Creates a config timer on the main thread when the config is created and re-arms it on every
// fire. On the third fire, it drops the owning handle from inside the hook right after re-arming
// it for 10ms, so the timer must stop even though it is armed. In the same hook it arms a second
// timer for 100ms, which would fire after the first timer had it survived. Each timer's fires are
// recorded in its own gauge, through the config handle the hook receives, before anything else, so
// a fourth fire of the first timer shows up in its gauge.
struct ConfigTimerFilterConfig {
  fires_gauge: EnvoyGaugeId,
  second_fires_gauge: EnvoyGaugeId,
  fires: AtomicU32,
  second_fires: AtomicU32,
  timer: std::sync::Mutex<Option<Box<dyn EnvoyNetworkFilterConfigTimer>>>,
  second_timer: std::sync::Mutex<Option<Box<dyn EnvoyNetworkFilterConfigTimer>>>,
}

impl ConfigTimerFilterConfig {
  fn new<EC: EnvoyNetworkFilterConfig>(config: &mut EC) -> Self {
    let timer = config.new_timer();
    timer.enable(std::time::Duration::from_millis(10));
    Self {
      fires_gauge: config.define_gauge("config_timer_fires").unwrap(),
      second_fires_gauge: config.define_gauge("config_timer_second_fires").unwrap(),
      fires: AtomicU32::new(0),
      second_fires: AtomicU32::new(0),
      timer: std::sync::Mutex::new(Some(timer)),
      second_timer: std::sync::Mutex::new(None),
    }
  }
}

impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for ConfigTimerFilterConfig {
  fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
    Box::new(ConfigTimerFilter)
  }

  fn on_config_timer_fired(
    &self,
    envoy_config: &mut EnvoyNetworkFilterConfigImpl,
    timer: &dyn EnvoyNetworkFilterConfigTimer,
  ) {
    let mut second = self.second_timer.lock().unwrap();
    if second.as_ref().is_some_and(|t| t.id() == timer.id()) {
      let fires = self.second_fires.fetch_add(1, Ordering::SeqCst) + 1;
      envoy_config
        .set_gauge(self.second_fires_gauge, u64::from(fires))
        .unwrap();
      *second = None;
      return;
    }
    let fires = self.fires.fetch_add(1, Ordering::SeqCst) + 1;
    envoy_config
      .set_gauge(self.fires_gauge, u64::from(fires))
      .unwrap();
    let mut owned = self.timer.lock().unwrap();
    let Some(owned_timer) = owned.as_ref() else {
      return;
    };
    assert_eq!(timer.id(), owned_timer.id());
    timer.enable(std::time::Duration::from_millis(10));
    if fires >= 3 {
      // Dropping the owning handle here is safe: Envoy defers the deletion until this returns.
      *owned = None;
      let next = envoy_config.new_timer();
      next.enable(std::time::Duration::from_millis(100));
      *second = Some(next);
    }
  }
}

struct ConfigTimerFilter;

impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for ConfigTimerFilter {}

// =============================================================================
// Load Shed Point Test Filter
// =============================================================================

// Creates filters that close a new connection when the load shed point named in the filter config
// sheds it.
struct LoadShedPointFilterConfig {
  load_shed_point: Option<Box<dyn EnvoyLoadShedPoint>>,
}

impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for LoadShedPointFilterConfig {
  fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
    Box::new(LoadShedPointFilter {
      shed_load: self
        .load_shed_point
        .as_ref()
        .is_some_and(|load_shed_point| load_shed_point.should_shed_load()),
    })
  }
}

struct LoadShedPointFilter {
  shed_load: bool,
}

impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for LoadShedPointFilter {
  fn on_new_connection(
    &self,
    envoy_filter: &mut ENF,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    if !self.shed_load {
      return abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue;
    }
    envoy_filter.close(abi::envoy_dynamic_module_type_network_connection_close_type::NoFlush);
    abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
  }
}

// =============================================================================
// Access Log Reporter Test Filter
// =============================================================================

// A terminal filter that acts as if it reached an upstream of cluster_0 itself. It reports the
// cluster and flushes a periodic access log before it connects. Its first attempt fails and its
// second connects, and the upstream answers each read with the read bytes twice. The filter reports
// all of this, so that the access logs of the connection show it.
struct AccessLogReporterFilterConfig;

impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for AccessLogReporterFilterConfig {
  fn new_network_filter(&self, envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
    // Reports have no effect before the new connection.
    assert!(!envoy.set_upstream_cluster("cluster_0"));
    Box::new(AccessLogReporterFilter)
  }
}

struct AccessLogReporterFilter;

impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for AccessLogReporterFilter {
  fn on_new_connection(
    &self,
    envoy_filter: &mut ENF,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    assert!(envoy_filter.set_upstream_cluster("cluster_0"));
    assert!(
      envoy_filter.flush_access_log(abi::envoy_dynamic_module_type_access_log_type::TcpPeriodic)
    );
    assert!(envoy_filter
      .record_upstream_timing(abi::envoy_dynamic_module_type_upstream_timing_event::ConnectStart));
    assert!(envoy_filter.set_upstream_host("cluster_0", "10.1.2.2", 5432));
    assert!(envoy_filter.set_upstream_transport_failure_reason("connection refused"));
    assert!(envoy_filter.set_upstream_host("cluster_0", "10.1.2.3", 5432));
    assert!(envoy_filter.set_upstream_request_attempt_count(2));
    assert!(envoy_filter.set_upstream_local_address("10.1.2.100", 41000));
    assert!(envoy_filter.record_upstream_timing(
      abi::envoy_dynamic_module_type_upstream_timing_event::ConnectComplete
    ));
    assert!(envoy_filter
      .flush_access_log(abi::envoy_dynamic_module_type_access_log_type::TcpUpstreamConnected));
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  fn on_read(
    &self,
    envoy_filter: &mut ENF,
    data_length: usize,
    _end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    let (chunks, _) = envoy_filter.get_read_buffer_chunks();
    let request: Vec<u8> = chunks
      .iter()
      .flat_map(|chunk| chunk.as_slice().iter().copied())
      .collect();
    envoy_filter.drain_read_buffer(data_length);
    let response = request.repeat(2);
    for event in [
      abi::envoy_dynamic_module_type_upstream_timing_event::FirstByteSent,
      abi::envoy_dynamic_module_type_upstream_timing_event::LastByteSent,
      abi::envoy_dynamic_module_type_upstream_timing_event::FirstByteReceived,
      abi::envoy_dynamic_module_type_upstream_timing_event::LastByteReceived,
    ] {
      assert!(envoy_filter.record_upstream_timing(event));
    }
    assert!(envoy_filter.add_upstream_wire_bytes(response.len() as u64, request.len() as u64));
    envoy_filter.write(&response, false);
    assert!(envoy_filter.add_downstream_wire_bytes(request.len() as u64, response.len() as u64));
    abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
  }

  fn on_event(
    &self,
    envoy_filter: &mut ENF,
    event: abi::envoy_dynamic_module_type_network_connection_event,
  ) {
    if event != abi::envoy_dynamic_module_type_network_connection_event::RemoteClose {
      return;
    }
    // The upstream is reset when the downstream connection closes.
    assert!(envoy_filter.set_upstream_local_close_reason("downstream closed"));
    assert!(envoy_filter.set_upstream_detected_close_type(
      abi::envoy_dynamic_module_type_detected_close_type::LocalReset
    ));
    assert!(envoy_filter.set_response_flag(
      abi::envoy_dynamic_module_type_response_flag::DownstreamConnectionTermination
    ));
    assert!(envoy_filter.add_custom_flag("reporter"));
  }
}

// As with `owned_slices_filter_tests` below, which first guarded the link, a module's own tests
// link the mock SDK without Envoy, so an `EnvoyBufferSlice::new_for_test` slice that a mocked take
// returns and a mocked hand-back drops must reach no Envoy callback, or this fails to link.
#[cfg(test)]
mod slice_handback_filter_tests {
  use super::*;

  fn filter() -> SliceHandBackFilter {
    SliceHandBackFilter {
      read: HandBackCounters {
        bytes: EnvoyCounterId(0),
        long_slices: EnvoyCounterId(1),
      },
      write: HandBackCounters {
        bytes: EnvoyCounterId(2),
        long_slices: EnvoyCounterId(3),
      },
      reads_kept: EnvoyCounterId(4),
      defer_reads: false,
      kept: std::cell::RefCell::new(Vec::new()),
    }
  }

  fn expect_counters(
    envoy_filter: &mut MockEnvoyNetworkFilter,
    bytes: (usize, u64),
    long_slices: (usize, u64),
  ) {
    envoy_filter
      .expect_increment_counter()
      .withf(move |id, value| *id == EnvoyCounterId(bytes.0) && *value == bytes.1)
      .times(1)
      .returning(|_, _| Ok(()));
    envoy_filter
      .expect_increment_counter()
      .withf(move |id, value| *id == EnvoyCounterId(long_slices.0) && *value == long_slices.1)
      .times(1)
      .returning(|_, _| Ok(()));
  }

  #[test]
  fn on_read_hands_back_every_slice_with_the_end_of_stream_on_the_last() {
    let mut envoy_filter = MockEnvoyNetworkFilter::new();
    let mut slices = vec![
      EnvoyBufferSlice::new_for_test(vec![b's'; LONG_SLICE_LENGTH]),
      EnvoyBufferSlice::new_for_test(b"first".to_vec()),
    ];
    envoy_filter
      .expect_take_read_buffer_front_slice()
      .times(3)
      .returning(move || slices.pop());
    envoy_filter
      .expect_inject_read_buffer_slice()
      .withf(|slice, range, end_stream| &**slice == b"first" && *range == (0 .. 5) && !end_stream)
      .times(1)
      .returning(|_, _, _| Ok(()));
    envoy_filter
      .expect_inject_read_buffer_slice()
      .withf(|slice, range, end_stream| {
        slice.len() == LONG_SLICE_LENGTH && *range == (0 .. LONG_SLICE_LENGTH) && *end_stream
      })
      .times(1)
      .returning(|_, _, _| Ok(()));
    expect_counters(&mut envoy_filter, (0, 4101), (1, 1));
    assert_eq!(
      filter().on_read(&mut envoy_filter, 4101, true),
      abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
    );
  }

  #[test]
  fn on_write_hands_back_every_slice_through_the_write_chain() {
    let mut envoy_filter = MockEnvoyNetworkFilter::new();
    let mut slices = vec![EnvoyBufferSlice::new_for_test(b"response".to_vec())];
    envoy_filter
      .expect_take_write_buffer_front_slice()
      .times(2)
      .returning(move || slices.pop());
    envoy_filter
      .expect_inject_write_buffer_slice()
      .withf(|slice, range, end_stream| {
        &**slice == b"response" && *range == (0 .. 8) && !end_stream
      })
      .times(1)
      .returning(|_, _, _| Ok(()));
    expect_counters(&mut envoy_filter, (2, 8), (3, 0));
    assert_eq!(
      filter().on_write(&mut envoy_filter, 8, false),
      abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
    );
  }

  #[test]
  fn deferred_reads_hand_back_a_kept_read_in_the_next_one() {
    let mut envoy_filter = MockEnvoyNetworkFilter::new();
    let mut slices = vec![
      EnvoyBufferSlice::new_for_test(b"second".to_vec()),
      EnvoyBufferSlice::new_for_test(b"first".to_vec()),
    ];
    let mut takes = 0;
    envoy_filter
      .expect_take_read_buffer_front_slice()
      .times(4)
      .returning(move || {
        // Each read holds one slice, so the second take of each read finds none.
        takes += 1;
        if takes % 2 == 1 {
          slices.pop()
        } else {
          None
        }
      });
    envoy_filter
      .expect_increment_counter()
      .returning(|_, _| Ok(()));
    let filter = SliceHandBackFilter {
      defer_reads: true,
      ..filter()
    };
    // The first read is kept, so nothing goes on yet.
    assert_eq!(
      filter.on_read(&mut envoy_filter, 5, false),
      abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
    );
    assert_eq!(filter.kept.borrow().len(), 1);
    envoy_filter
      .expect_inject_read_buffer_slice()
      .withf(|slice, range, end_stream| &**slice == b"first" && *range == (0 .. 5) && !end_stream)
      .times(1)
      .returning(|_, _, _| Ok(()));
    envoy_filter
      .expect_inject_read_buffer_slice()
      .withf(|slice, range, end_stream| &**slice == b"second" && *range == (0 .. 6) && *end_stream)
      .times(1)
      .returning(|_, _, _| Ok(()));
    assert_eq!(
      filter.on_read(&mut envoy_filter, 6, true),
      abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
    );
    assert!(filter.kept.borrow().is_empty());
  }

  #[test]
  fn lets_a_bare_end_of_stream_pass() {
    let mut envoy_filter = MockEnvoyNetworkFilter::new();
    envoy_filter
      .expect_take_write_buffer_front_slice()
      .times(1)
      .returning(|| None);
    assert_eq!(
      filter().on_write(&mut envoy_filter, 0, true),
      abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
    );
  }
}

// A module's own tests link the mock SDK without Envoy, so dropping a slice built with
// `EnvoyBufferSlice::new_for_test` must not reach the Envoy delete callback, or this fails to link.
#[cfg(test)]
mod owned_slices_filter_tests {
  use super::*;

  #[test]
  fn upper_cases_the_slices_and_returns_them_at_end_of_stream() {
    let mut envoy_filter = MockEnvoyNetworkFilter::new();
    let mut slices = vec![EnvoyBufferSlice::new_for_test(b"ab".to_vec())];
    envoy_filter
      .expect_take_read_buffer_front_slice()
      .times(2)
      .returning(move || slices.pop());
    envoy_filter
      .expect_increment_counter()
      .returning(|_, _| Ok(()));
    envoy_filter
      .expect_append_read_buffer()
      .withf(|data| data == b"AB")
      .times(1)
      .return_const(());
    let filter = OwnedSlicesFilter {
      owned_slices_taken: EnvoyCounterId(0),
      owned_bytes_taken: EnvoyCounterId(1),
      held: std::cell::RefCell::new(Vec::new()),
    };
    assert_eq!(
      filter.on_read(&mut envoy_filter, 2, true),
      abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
    );
  }
}
