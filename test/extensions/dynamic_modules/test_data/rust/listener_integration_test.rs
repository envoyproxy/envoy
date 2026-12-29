use envoy_proxy_dynamic_modules_rust_sdk::*;

declare_listener_filter_init_functions!(init, new_listener_filter_config_fn);

/// This implements the [`envoy_proxy_dynamic_modules_rust_sdk::ProgramInitFunction`] signature.
fn init() -> bool {
  true
}

/// This implements the [`envoy_proxy_dynamic_modules_rust_sdk::NewListenerFilterConfigFunction`]
/// signature.
fn new_listener_filter_config_fn<EC: EnvoyListenerFilterConfig, ELF: EnvoyListenerFilter>(
  envoy_filter_config: &mut EC,
  name: &str,
  config: &[u8],
) -> Option<Box<dyn ListenerFilterConfig<ELF>>> {
  match name {
    "write_to_socket" => Some(Box::new(WriteToSocketFilterConfig)),
    "buffer_read" => Some(Box::new(BufferReadFilterConfig)),
    "http_callout_on_accept" => Some(Box::new(HttpCalloutOnAcceptFilterConfig)),
    "http_callout_reentrancy_probe" => Some(Box::new(HttpCalloutReentrancyProbeFilterConfig::new(
      envoy_filter_config,
    ))),
    "dynamic_metadata" => Some(Box::new(DynamicMetadataFilterConfig)),
    "read_attributes" => Some(Box::new(ReadAttributesFilterConfig)),
    "filter_state_typed" => Some(Box::new(FilterStateTypedFilterConfig)),
    "filter_chain_selector" => Some(Box::new(FilterChainSelectorFilterConfig {
      selection: config.to_vec(),
    })),
    "load_shed_point" => Some(Box::new(LoadShedPointFilterConfig {
      load_shed_point: envoy_filter_config
        .get_load_shed_point(std::str::from_utf8(config).unwrap()),
    })),
    "max_read_bytes_panic" => Some(Box::new(MaxReadBytesPanicFilterConfig)),
    _ => panic!("unknown filter name: {name}"),
  }
}

// =============================================================================
// Write To Socket Test Filter
// =============================================================================

// Exercises connection-level callbacks on accept: connection start time, remote/local
// addresses, and the requested server name / detected transport protocol setters.
struct WriteToSocketFilterConfig;

impl<ELF: EnvoyListenerFilter> ListenerFilterConfig<ELF> for WriteToSocketFilterConfig {
  fn new_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn ListenerFilter<ELF>> {
    Box::new(WriteToSocketFilter)
  }
}

struct WriteToSocketFilter;

impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for WriteToSocketFilter {
  fn on_accept(
    &self,
    envoy_filter: &mut ELF,
  ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
    assert!(envoy_filter.get_connection_start_time_ms() > 0);
    assert!(envoy_filter.get_remote_address().is_some());
    assert!(envoy_filter.get_local_address().is_some());
    envoy_filter.set_requested_server_name("sdk.listener.test");
    envoy_filter.set_detected_transport_protocol("sdk_listener");
    abi::envoy_dynamic_module_type_on_listener_filter_status::Continue
  }
}

// =============================================================================
// Buffer Read Test Filter
// =============================================================================

// Stops iteration on accept and waits for data, then inspects the buffered bytes via
// get_buffer_chunk and verifies the configured max read bytes.
struct BufferReadFilterConfig;

impl<ELF: EnvoyListenerFilter> ListenerFilterConfig<ELF> for BufferReadFilterConfig {
  fn new_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn ListenerFilter<ELF>> {
    Box::new(BufferReadFilter)
  }
}

struct BufferReadFilter;

impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for BufferReadFilter {
  fn on_accept(
    &self,
    _envoy_filter: &mut ELF,
  ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
    abi::envoy_dynamic_module_type_on_listener_filter_status::StopIteration
  }

  fn on_data(
    &self,
    envoy_filter: &mut ELF,
    data_length: usize,
  ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
    assert!(data_length >= 4);
    let chunk = envoy_filter
      .get_buffer_chunk()
      .expect("expected buffer chunk");
    assert_eq!(&chunk.as_slice()[.. 4], b"ping");
    assert_eq!(envoy_filter.max_read_bytes(), 4);
    abi::envoy_dynamic_module_type_on_listener_filter_status::Continue
  }

  fn max_read_bytes(&self, _envoy_filter: &mut ELF) -> usize {
    4
  }
}

// =============================================================================
// HTTP Callout On Accept Test Filter
// =============================================================================

// Issues an HTTP callout on accept and resumes the chain when it completes. The callout calls
// shared_from_this on the filter, which throws std::bad_weak_ptr and aborts the worker unless the
// production factory shares ownership. The callout targets cluster_0, served by the test autonomous
// upstream.
struct HttpCalloutOnAcceptFilterConfig;

impl<ELF: EnvoyListenerFilter> ListenerFilterConfig<ELF> for HttpCalloutOnAcceptFilterConfig {
  fn new_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn ListenerFilter<ELF>> {
    Box::new(HttpCalloutOnAcceptFilter)
  }
}

struct HttpCalloutOnAcceptFilter;

impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for HttpCalloutOnAcceptFilter {
  fn on_accept(
    &self,
    envoy_filter: &mut ELF,
  ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
    let (result, _id) = envoy_filter.send_http_callout(
      "cluster_0",
      vec![
        (":method", b"GET"),
        (":path", b"/"),
        ("host", b"example.com"),
      ],
      None,
      5000,
    );
    // Always wait for the callout. The accept resumes only from on_http_callout_done, so the test
    // echo proves the round trip ran. The autonomous upstream makes the callout succeed.
    assert_eq!(
      result,
      abi::envoy_dynamic_module_type_http_callout_init_result::Success
    );
    abi::envoy_dynamic_module_type_on_listener_filter_status::StopIteration
  }

  fn on_http_callout_done(
    &self,
    envoy_filter: &mut ELF,
    _callout_id: u64,
    _result: abi::envoy_dynamic_module_type_http_callout_result,
    _response_headers: Vec<(EnvoyBuffer, EnvoyBuffer)>,
    _response_body: Vec<EnvoyBuffer>,
  ) {
    envoy_filter.continue_filter_chain(true);
  }
}

// =============================================================================
// HTTP Callout Reentrancy Probe Test Filter
// =============================================================================

// Issues an HTTP callout on accept and increments a counter from on_http_callout_done. The unit
// tests complete the callout inline, so the gate must keep on_http_callout_done from running and
// the counter must stay at zero.
struct HttpCalloutReentrancyProbeFilterConfig {
  callout_done_total: EnvoyCounterId,
}

impl HttpCalloutReentrancyProbeFilterConfig {
  fn new<EC: EnvoyListenerFilterConfig>(config: &mut EC) -> Self {
    Self {
      callout_done_total: config.define_counter("callout_done_total").unwrap(),
    }
  }
}

impl<ELF: EnvoyListenerFilter> ListenerFilterConfig<ELF>
  for HttpCalloutReentrancyProbeFilterConfig
{
  fn new_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn ListenerFilter<ELF>> {
    Box::new(HttpCalloutReentrancyProbeFilter {
      callout_done_total: self.callout_done_total,
    })
  }
}

struct HttpCalloutReentrancyProbeFilter {
  callout_done_total: EnvoyCounterId,
}

impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for HttpCalloutReentrancyProbeFilter {
  fn on_accept(
    &self,
    envoy_filter: &mut ELF,
  ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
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
    abi::envoy_dynamic_module_type_on_listener_filter_status::Continue
  }

  fn on_http_callout_done(
    &self,
    envoy_filter: &mut ELF,
    _callout_id: u64,
    _result: abi::envoy_dynamic_module_type_http_callout_result,
    _response_headers: Vec<(EnvoyBuffer, EnvoyBuffer)>,
    _response_body: Vec<EnvoyBuffer>,
  ) {
    let _ = envoy_filter.increment_counter(self.callout_done_total, 1);
  }
}

// =============================================================================
// Dynamic Metadata Test Filter
// =============================================================================

// Sets several string entries under one namespace via the batch setter on accept, then reads them
// back to prove the batch and the getter round trip through the ABI. An empty batch must not create
// a namespace. It also sets a namespace from a serialized google.protobuf.Struct and a typed
// namespace from a serialized google.protobuf.Any.
struct DynamicMetadataFilterConfig;

impl<ELF: EnvoyListenerFilter> ListenerFilterConfig<ELF> for DynamicMetadataFilterConfig {
  fn new_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn ListenerFilter<ELF>> {
    Box::new(DynamicMetadataFilter)
  }
}

struct DynamicMetadataFilter;

impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for DynamicMetadataFilter {
  fn on_accept(
    &self,
    envoy_filter: &mut ELF,
  ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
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

    abi::envoy_dynamic_module_type_on_listener_filter_status::Continue
  }
}

// =============================================================================
// Read Attributes Test Filter
// =============================================================================

// Reads connection stream info attributes through the generic attribute getters and asserts the
// downstream addresses resolve at accept time.
struct ReadAttributesFilterConfig;

impl<ELF: EnvoyListenerFilter> ListenerFilterConfig<ELF> for ReadAttributesFilterConfig {
  fn new_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn ListenerFilter<ELF>> {
    Box::new(ReadAttributesFilter)
  }
}

struct ReadAttributesFilter;

impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for ReadAttributesFilter {
  fn on_accept(
    &self,
    envoy_filter: &mut ELF,
  ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
    assert!(envoy_filter
      .get_attribute_string(abi::envoy_dynamic_module_type_attribute_id::SourceAddress)
      .is_some());
    assert!(envoy_filter
      .get_attribute_string(abi::envoy_dynamic_module_type_attribute_id::DestinationAddress)
      .is_some());
    abi::envoy_dynamic_module_type_on_listener_filter_status::Continue
  }
}

// =============================================================================
// Typed Filter State Test Filter
// =============================================================================

// Writes a typed filter state on accept via set_filter_state_typed, using a key backed by an
// ObjectFactory the C++ test harness registers, then reads it back with get_filter_state_typed to
// prove the typed write/read round trips through the ABI. A failed assertion stops the chain and
// the echo upstream never returns the payload.
struct FilterStateTypedFilterConfig;

impl<ELF: EnvoyListenerFilter> ListenerFilterConfig<ELF> for FilterStateTypedFilterConfig {
  fn new_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn ListenerFilter<ELF>> {
    Box::new(FilterStateTypedFilter)
  }
}

struct FilterStateTypedFilter;

impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for FilterStateTypedFilter {
  fn on_accept(
    &self,
    envoy_filter: &mut ELF,
  ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
    const TYPED_KEY: &[u8] = b"envoy.test.listener_written_typed_object";
    const TYPED_VALUE: &[u8] = b"typed_value";

    // Writing without a registered ObjectFactory fails.
    assert!(!envoy_filter.set_filter_state_typed(b"nonexistent.factory.key", TYPED_VALUE));

    // Writing through the registered factory succeeds and round trips via the typed getter.
    assert!(envoy_filter.set_filter_state_typed(TYPED_KEY, TYPED_VALUE));
    assert_eq!(
      envoy_filter
        .get_filter_state_typed(TYPED_KEY)
        .map(|value| value.as_slice().to_vec()),
      Some(TYPED_VALUE.to_vec())
    );

    abi::envoy_dynamic_module_type_on_listener_filter_status::Continue
  }
}

// =============================================================================
// Filter Chain Selector Test Filter
// =============================================================================

// Writes a per-connection selection value into typed filter state on accept, so a filter chain
// matcher running after the listener filters can pick a filter chain from it via
// envoy.matching.inputs.filter_state. The value is taken verbatim from the filter's config, letting
// a caller steer a connection to a different chain without changing the module. This is the pattern
// used to gate traffic between two otherwise-identical chains from a listener filter.
struct FilterChainSelectorFilterConfig {
  selection: Vec<u8>,
}

impl<ELF: EnvoyListenerFilter> ListenerFilterConfig<ELF> for FilterChainSelectorFilterConfig {
  fn new_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn ListenerFilter<ELF>> {
    Box::new(FilterChainSelectorFilter {
      selection: self.selection.clone(),
    })
  }
}

// Key backed by an ObjectFactory the C++ test harness registers. The matcher reads the same key.
const SELECTOR_KEY: &[u8] = b"envoy.test.filter_chain_selector";

struct FilterChainSelectorFilter {
  selection: Vec<u8>,
}

impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for FilterChainSelectorFilter {
  fn on_accept(
    &self,
    envoy_filter: &mut ELF,
  ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
    assert!(envoy_filter.set_filter_state_typed(SELECTOR_KEY, &self.selection));
    abi::envoy_dynamic_module_type_on_listener_filter_status::Continue
  }
}

// =============================================================================
// Load Shed Point Test Filter
// =============================================================================

// Creates filters that close an accepted socket when the load shed point named in the filter
// config sheds it.
struct LoadShedPointFilterConfig {
  load_shed_point: Option<Box<dyn EnvoyLoadShedPoint>>,
}

impl<ELF: EnvoyListenerFilter> ListenerFilterConfig<ELF> for LoadShedPointFilterConfig {
  fn new_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn ListenerFilter<ELF>> {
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

impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for LoadShedPointFilter {
  fn on_accept(
    &self,
    envoy_filter: &mut ELF,
  ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
    if !self.shed_load {
      return abi::envoy_dynamic_module_type_on_listener_filter_status::Continue;
    }
    envoy_filter.close_socket(Some("load_shed"));
    abi::envoy_dynamic_module_type_on_listener_filter_status::StopIteration
  }
}

// =============================================================================
// Max Read Bytes Panic Test Filter
// =============================================================================

// Stops iteration on accept and panics when Envoy asks for the read limit to set up the read. No
// other hook is running then, so only the close that CatchUnwind schedules can reject the
// connection, and the filter must be wrapped in it.
struct MaxReadBytesPanicFilterConfig;

impl<ELF: EnvoyListenerFilter> ListenerFilterConfig<ELF> for MaxReadBytesPanicFilterConfig {
  fn new_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn ListenerFilter<ELF>> {
    Box::new(CatchUnwind::new(MaxReadBytesPanicFilter))
  }
}

struct MaxReadBytesPanicFilter;

impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for MaxReadBytesPanicFilter {
  fn on_accept(
    &self,
    _envoy_filter: &mut ELF,
  ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
    abi::envoy_dynamic_module_type_on_listener_filter_status::StopIteration
  }

  fn max_read_bytes(&self, _envoy_filter: &mut ELF) -> usize {
    panic!("max_read_bytes panic")
  }
}
