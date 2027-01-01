use abi::*;
use envoy_proxy_dynamic_modules_rust_sdk::*;
use std::any::Any;
use std::cell::{Cell, RefCell};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::Arc;
use std::time::Duration;

declare_init_functions!(
  init,
  new_http_filter_config_fn,
  new_http_filter_per_route_config_fn
);

fn init() -> bool {
  let concurrency = unsafe { get_server_concurrency() };
  assert_eq!(concurrency, 1);
  true
}

fn new_http_filter_config_fn<EC: EnvoyHttpFilterConfig, EHF: EnvoyHttpFilter>(
  envoy_filter_config: &mut EC,
  name: &str,
  config: &[u8],
) -> Option<Box<dyn HttpFilterConfig<EHF>>> {
  match name {
    "passthrough" => Some(Box::new(PassthroughHttpFilterConfig {})),
    "filter_new_panic" => Some(Box::new(FilterNewPanicConfig {})),
    "local_reply_response_headers" => Some(Box::new(LocalReplyResponseHeadersConfig {})),
    "header_callbacks" => Some(Box::new(HeadersHttpFilterConfig {
      headers_to_add: String::from_utf8(config.to_owned()).unwrap(),
    })),
    "header_callbacks_on_creation" => Some(Box::new(HeaderCallbacksOnCreationConfig {
      headers_to_add: String::from_utf8(config.to_owned()).unwrap(),
    })),
    "per_route_config" => Some(Box::new(PerRouteFilterConfig {
      value: String::from_utf8(config.to_owned()).unwrap(),
    })),
    "body_callbacks" => Some(Box::new(BodyCallbacksFilterConfig {
      immediate_end_of_stream: config == b"immediate_end_of_stream",
    })),
    "http_callouts" => Some(Box::new(HttpCalloutsFilterConfig {
      cluster_name: String::from_utf8(config.to_owned()).unwrap(),
    })),
    "load_shed_point" => Some(Box::new(LoadShedPointFilterConfig {
      load_shed_point: envoy_filter_config
        .get_load_shed_point(std::str::from_utf8(config).unwrap()),
    })),
    "send_response" => Some(Box::new(SendResponseHttpFilterConfig::new(config))),
    "http_filter_scheduler" => Some(Box::new(HttpFilterSchedulerConfig {})),
    "continue_replay_stops_again" => Some(Box::new(ContinueReplayStopsAgainConfig {})),
    "inject_body_after_headers" => Some(Box::new(InjectBodyAfterHeadersConfig {})),
    "inject_held_body" => Some(Box::new(InjectHeldBodyConfig {})),
    "paced_inject" => Some(Box::new(PacedInjectConfig {
      // Asks for the upstream watermark hooks only when the filter config says so.
      upstream_watermark: config == b"enable_upstream_watermark"
        && envoy_filter_config.enable_upstream_watermark(),
    })),
    "span_across_callbacks" => Some(Box::new(SpanAcrossCallbacksConfig {})),
    "fake_external_cache" => Some(Box::new(FakeExternalCachingFilterConfig {})),
    "stats_callbacks" => {
      let config = String::from_utf8(config.to_owned()).unwrap();
      let mut config_iter = config.split(',');
      // Emit a metric directly from the config context (no per-stream filter), exercising the
      // config-scoped emission path. This would typically be done from a scheduled background task.
      let config_total = envoy_filter_config.define_counter("config_total").unwrap();
      envoy_filter_config
        .increment_counter(config_total, 1)
        .unwrap();
      Some(Box::new(StatsCallbacksFilterConfig {
        requests_total: envoy_filter_config
          .define_counter("requests_total")
          .unwrap(),
        requests_pending: envoy_filter_config
          .define_gauge("requests_pending")
          .unwrap(),
        requests_set_value: envoy_filter_config
          .define_gauge("requests_set_value")
          .unwrap(),
        requests_header_values: envoy_filter_config
          .define_histogram("requests_header_values")
          .unwrap(),
        entrypoint_total: envoy_filter_config
          .define_counter_vec("entrypoint_total", &["entrypoint", "method"])
          .unwrap(),
        entrypoint_set_value: envoy_filter_config
          .define_gauge_vec("entrypoint_set_value", &["entrypoint", "method"])
          .unwrap(),
        entrypoint_pending: envoy_filter_config
          .define_gauge_vec("entrypoint_pending", &["entrypoint", "method"])
          .unwrap(),
        entrypoint_header_values: envoy_filter_config
          .define_histogram_vec("entrypoint_header_values", &["entrypoint", "method"])
          .unwrap(),
        header_to_count: config_iter.next().unwrap().to_owned(),
        header_to_set: config_iter.next().unwrap().to_owned(),
      }))
    },
    "upstream_connection_attempts" => Some(Box::new(UpstreamConnectionAttemptsFilterConfig {
      observed_total: envoy_filter_config
        .define_counter("upstream_connection_attempts_observed_total")
        .unwrap(),
    })),
    "generic_secret_callbacks" => {
      let secret_name = String::from_utf8(config.to_owned()).unwrap();
      // A secret that is not configured anywhere cannot be subscribed to.
      assert!(envoy_filter_config
        .subscribe_generic_secret("not_configured", None)
        .is_none());
      let secret = envoy_filter_config
        .subscribe_generic_secret(&secret_name, None)
        .expect("failed to subscribe to the secret");
      // The value is readable right away from the config context, since a static secret is
      // available before any request is served.
      let value_at_config = envoy_filter_config
        .get_generic_secret(secret)
        .expect("failed to read the secret")
        .as_slice()
        .to_vec();
      Some(Box::new(GenericSecretCallbacksFilterConfig {
        secret,
        value_at_config,
      }))
    },
    "streaming_terminal_filter" => Some(Box::new(StreamingTerminalFilterConfig {})),
    "streaming_response_reentry" => Some(Box::new(StreamingResponseReentryFilterConfig {})),
    "reentrant_stream_complete" => Some(Box::new(ReentrantStreamCompleteFilterConfig {
      stream_complete_total: envoy_filter_config
        .define_counter("reentrant_stream_complete_total")
        .unwrap(),
    })),
    "stream_timing" => Some(Box::new(StreamTimingFilterConfig {
      timing_observed_total: envoy_filter_config
        .define_counter("stream_timing_observed_total")
        .unwrap(),
    })),
    "buffer_limit_filter" => Some(Box::new(BufferLimitFilterConfig {})),
    "http_stream_basic" => Some(Box::new(HttpStreamBasicConfig {
      cluster_name: String::from_utf8(config.to_owned()).unwrap(),
    })),
    "http_stream_bidirectional" => Some(Box::new(HttpStreamBidirectionalConfig {
      cluster_name: String::from_utf8(config.to_owned()).unwrap(),
    })),
    "upstream_reset" => Some(Box::new(UpstreamResetConfig {
      cluster_name: String::from_utf8(config.to_owned()).unwrap(),
    })),
    "http_config_scheduler" => {
      let shared_status = Arc::new(AtomicBool::new(false));
      let scheduled_events = envoy_filter_config
        .define_gauge("config_scheduled_events")
        .unwrap();
      let scheduler = envoy_filter_config.new_scheduler();

      // Spawn a thread to simulate async work.
      let thread_handle = std::thread::spawn(move || {
        std::thread::sleep(Duration::from_millis(100));
        // Schedule an event with ID 1.
        scheduler.commit(1);
      });

      Some(Box::new(ConfigSchedulerConfig {
        shared_status,
        scheduled_events,
        thread_handle: Some(thread_handle),
      }))
    },
    "http_config_callout" => {
      let cluster_name = String::from_utf8(config.to_owned()).unwrap();
      let callout_done = Arc::new(AtomicBool::new(false));
      let (result, _callout_id) = envoy_filter_config.send_http_callout(
        &cluster_name,
        &[
          (":path", b"/config-init"),
          (":method", b"GET"),
          ("host", b"example.com"),
        ],
        None,
        1000,
      );
      if result != abi::envoy_dynamic_module_type_http_callout_init_result::Success {
        return None;
      }
      Some(Box::new(ConfigCalloutConfig { callout_done }))
    },
    "http_config_stream" => {
      let cluster_name = String::from_utf8(config.to_owned()).unwrap();
      let stream_done = Arc::new(AtomicBool::new(false));
      let (result, _stream_id) = envoy_filter_config.start_http_stream(
        &cluster_name,
        &[
          (":path", b"/config-stream"),
          (":method", b"GET"),
          ("host", b"example.com"),
        ],
        None,
        true, // end_stream immediately
        1000,
      );
      if result != abi::envoy_dynamic_module_type_http_callout_init_result::Success {
        return None;
      }
      Some(Box::new(ConfigStreamConfig { stream_done }))
    },
    "list_metadata_callbacks" => Some(Box::new(ListMetadataCallbacksFilterConfig {})),
    "filter_state_object_recreate" => Some(Box::new(FilterStateObjectRecreateFilterConfig {})),
    "use_self_after_teardown" => Some(Box::new(UseSelfAfterTeardownFilterConfig {
      dropped_filters: Arc::new(AtomicUsize::new(0)),
    })),
    "upstream_connection_id" => Some(Box::new(UpstreamConnectionIdFilterConfig {})),
    "log_level" => Some(Box::new(LogLevelFilterConfig {
      config_log_level: get_log_level() as u32,
      config_info_enabled: is_log_enabled(envoy_dynamic_module_type_log_level::Info),
      config_error_enabled: is_log_enabled(envoy_dynamic_module_type_log_level::Error),
    })),
    // Every value is read here, on the main thread where config creation runs, and cached on the
    // config.
    "runtime_values" => Some(Box::new(RuntimeValuesFilterConfig {
      bool_value: get_runtime_bool("test.runtime_bool", false),
      int_value: get_runtime_int("test.runtime_int", 7),
      number_value: get_runtime_number("test.runtime_number", 0.5),
      missing_bool: get_runtime_bool("test.runtime_missing_bool", true),
      missing_int: get_runtime_int("test.runtime_missing_int", 1234),
      missing_number: get_runtime_number("test.runtime_missing_number", 2.5),
    })),
    _ => panic!("Unknown filter name: {name}"),
  }
}

fn new_http_filter_per_route_config_fn(
  name: &str,
  config: &[u8],
) -> Option<Box<dyn Any + Send + Sync>> {
  match name {
    "per_route_config" => Some(Box::new(PerRoutePerRouteFilterConfig {
      value: String::from_utf8(config.to_owned()).unwrap(),
    })),
    _ => panic!("Unknown filter name: {name}"),
  }
}

/// A live, non-serializable object: the endpoints of an in-flight async exchange. Live channel
/// handles cannot be reduced to bytes, so the byte-oriented filter state API cannot carry them;
/// they must survive recreate_stream as a live object.
struct LiveExchange {
  sender: std::sync::mpsc::Sender<u64>,
  receiver: std::sync::mpsc::Receiver<u64>,
}

const LIVE_OBJECT_KEY: &[u8] = b"envoy.dynamic_modules.test.live_object";

/// Frees the boxed [`LiveExchange`] exactly once when Envoy destroys the filter state entry.
extern "C" fn drop_live_exchange(object: *mut std::ffi::c_void) {
  drop(unsafe { Box::from_raw(object as *mut LiveExchange) });
}

/// A HTTP filter that keeps a live object alive across recreate_stream, the way a filter holding
/// the endpoints of an async exchange would. The first instance queues a token on the live channel
/// and parks it in filter state at Request lifespan, then recreates the stream, which destroys the
/// instance. The rebuilt instance re-attaches to the same live object and drains the queued token,
/// proving the live handles survived the recreate (a serialized copy would not carry the message).
struct FilterStateObjectRecreateFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for FilterStateObjectRecreateFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(FilterStateObjectRecreateFilter {})
  }
}

struct FilterStateObjectRecreateFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for FilterStateObjectRecreateFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    match envoy_filter.get_filter_state_object(LIVE_OBJECT_KEY) {
      None => {
        let (sender, receiver) = std::sync::mpsc::channel::<u64>();
        // Queue a token on the live channel before this instance is destroyed by the recreate.
        sender.send(0xABCD).unwrap();
        let object =
          Box::into_raw(Box::new(LiveExchange { sender, receiver })) as *mut std::ffi::c_void;
        // SAFETY: `object` is a freshly boxed LiveExchange and `drop_live_exchange` frees exactly
        // that type without unwinding.
        assert!(unsafe {
          envoy_filter.set_filter_state_object(
            LIVE_OBJECT_KEY,
            object,
            drop_live_exchange,
            abi::envoy_dynamic_module_type_filter_state_life_span::Request,
          )
        });
        assert!(envoy_filter.recreate_stream(None));
        abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
      },
      Some(object) => {
        // The rebuilt instance re-attaches to the same live object and drains the token the
        // destroyed instance queued, then round-trips it to show both endpoints are still live.
        let exchange = unsafe { &*(object as *const LiveExchange) };
        let token = exchange.receiver.recv().unwrap();
        exchange.sender.send(token).unwrap();
        let token = exchange.receiver.recv().unwrap();
        let token_str = format!("{token:#x}");
        envoy_filter.send_response(
          200,
          &[("x-live-object-value", token_str.as_bytes())],
          None,
          None,
        );
        abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
      },
    }
  }
}

const RECREATED_HEADER: &str = "x-recreated";

/// A HTTP filter that keeps using itself after recreate_stream has torn its own filter chain down.
/// The counter lives in the config so that a filter can report how many filters Envoy had already
/// destroyed by the time its own hook resumed.
struct UseSelfAfterTeardownFilterConfig {
  dropped_filters: Arc<AtomicUsize>,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for UseSelfAfterTeardownFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(UseSelfAfterTeardownFilter {
      state: RefCell::new(String::from("alive")),
      dropped_filters: self.dropped_filters.clone(),
    })
  }
}

struct UseSelfAfterTeardownFilter {
  state: RefCell<String>,
  dropped_filters: Arc<AtomicUsize>,
}

impl Drop for UseSelfAfterTeardownFilter {
  fn drop(&mut self) {
    self.dropped_filters.fetch_add(1, Ordering::SeqCst);
  }
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for UseSelfAfterTeardownFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    // The request headers are carried over to the recreated stream, so this marks the second pass.
    if envoy_filter
      .get_request_header_value(RECREATED_HEADER)
      .is_some()
    {
      envoy_filter.send_response(200, &[(RECREATED_HEADER, b"true")], None, None);
      return abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration;
    }

    let header_set = envoy_filter.set_request_header(RECREATED_HEADER, b"true");
    let recreated = envoy_filter.recreate_stream(None);

    // Everything below runs on a hook whose filter chain Envoy has already destroyed. Writing the
    // state proves the allocation is intact, and a synchronous destroy would have counted this
    // filter in the drops. Panics are swallowed at the FFI boundary, so every result the test needs
    // to check goes to the log rather than to an assert.
    self.state.borrow_mut().push_str("-torn-down");
    envoy_log_info!(
      "recreated with state {} after {} drops, header_set={} recreated={} append={} drain={} \
       route={}",
      self.state.borrow(),
      self.dropped_filters.load(Ordering::SeqCst),
      header_set,
      recreated,
      envoy_filter.append_buffered_request_body(b"ignored"),
      envoy_filter.drain_buffered_response_body(1),
      envoy_filter.get_most_specific_route_config().is_some()
    );

    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  }
}

struct ConfigSchedulerConfig {
  shared_status: Arc<AtomicBool>,
  scheduled_events: EnvoyGaugeId,
  thread_handle: Option<std::thread::JoinHandle<()>>,
}

impl Drop for ConfigSchedulerConfig {
  fn drop(&mut self) {
    if let Some(thread_handle) = self.thread_handle.take() {
      thread_handle.join().expect("Failed to join thread");
    }
  }
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for ConfigSchedulerConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(ConfigSchedulerFilter {
      shared_status: self.shared_status.clone(),
    })
  }

  fn on_scheduled(&self, envoy_config: &mut EnvoyHttpFilterConfigImpl, event_id: u64) {
    if event_id == 1 {
      self.shared_status.store(true, Ordering::SeqCst);
      // Emitted from the scheduled event itself, with no stream involved.
      envoy_config
        .increase_gauge(self.scheduled_events, 1)
        .unwrap();
    }
  }
}

struct ConfigSchedulerFilter {
  shared_status: Arc<AtomicBool>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for ConfigSchedulerFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    if self.shared_status.load(Ordering::SeqCst) {
      envoy_filter.set_request_header("x-test-status", b"true");
    } else {
      envoy_filter.set_request_header("x-test-status", b"false");
    }
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }
}

// =============================================================================
// ConfigCallout: Config-level one-shot HTTP callout initiated during config creation.
// The filter checks whether the config callout completed successfully.
// =============================================================================

struct ConfigCalloutConfig {
  callout_done: Arc<AtomicBool>,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for ConfigCalloutConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(ConfigCalloutFilter {
      callout_done: self.callout_done.clone(),
    })
  }

  fn on_http_callout_done(
    &self,
    _envoy_config: &mut EnvoyHttpFilterConfigImpl,
    _callout_id: u64,
    result: abi::envoy_dynamic_module_type_http_callout_result,
    _response_headers: Option<&[(EnvoyBuffer, EnvoyBuffer)]>,
    _response_body: Option<&[EnvoyBuffer]>,
  ) {
    if result == abi::envoy_dynamic_module_type_http_callout_result::Success {
      self.callout_done.store(true, Ordering::SeqCst);
    }
  }
}

struct ConfigCalloutFilter {
  callout_done: Arc<AtomicBool>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for ConfigCalloutFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    if self.callout_done.load(Ordering::SeqCst) {
      envoy_filter.send_response(200, &[("x-config-callout", b"success")], None, None);
    } else {
      envoy_filter.send_response(503, &[("x-config-callout", b"pending")], None, None);
    }
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  }
}

// =============================================================================
// ConfigStream: Config-level HTTP stream initiated during config creation.
// The filter checks whether the config stream completed successfully.
// =============================================================================

struct ConfigStreamConfig {
  stream_done: Arc<AtomicBool>,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for ConfigStreamConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(ConfigStreamFilter {
      stream_done: self.stream_done.clone(),
    })
  }

  fn on_http_stream_complete(
    &self,
    _envoy_config: &mut EnvoyHttpFilterConfigImpl,
    _stream_handle: u64,
  ) {
    self.stream_done.store(true, Ordering::SeqCst);
  }

  fn on_http_stream_reset(
    &self,
    _envoy_config: &mut EnvoyHttpFilterConfigImpl,
    _stream_handle: u64,
    _reset_reason: abi::envoy_dynamic_module_type_http_stream_reset_reason,
  ) {
    // Stream reset; leave stream_done as false.
  }
}

struct ConfigStreamFilter {
  stream_done: Arc<AtomicBool>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for ConfigStreamFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    if self.stream_done.load(Ordering::SeqCst) {
      envoy_filter.send_response(200, &[("x-config-stream", b"success")], None, None);
    } else {
      envoy_filter.send_response(503, &[("x-config-stream", b"pending")], None, None);
    }
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  }
}

// Only records that its response-headers callback ran. Used to check that the
// callback still fires when the response is a local reply the module did not
// send, such as a `direct_response` route.
struct LocalReplyResponseHeadersConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for LocalReplyResponseHeadersConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(LocalReplyResponseHeadersFilter {})
  }
}

struct LocalReplyResponseHeadersFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for LocalReplyResponseHeadersFilter {
  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_response_headers_status {
    envoy_filter.set_response_header("on-response-headers", b"called");
    envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }
}

struct PassthroughHttpFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for PassthroughHttpFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    // Just to test that loggers can be accessible in a filter config callback.
    envoy_log_trace!("new_http_filter called");
    envoy_log_debug!("new_http_filter called");
    envoy_log_info!("new_http_filter called");
    envoy_log_warn!("new_http_filter called");
    envoy_log_error!("new_http_filter called");
    envoy_log_critical!("new_http_filter called");
    Box::new(PassthroughHttpFilter {})
  }
}

/// A filter configuration whose filter constructor panics. The SDK catches the panic and returns a
/// null filter, so Envoy must fail the request closed instead of crashing.
struct FilterNewPanicConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for FilterNewPanicConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    panic!("filter constructor failed on purpose");
  }
}

struct PassthroughHttpFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for PassthroughHttpFilter {
  fn on_request_headers(
    &self,
    _envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    // Just to test that loggers can be accessible in a filter callback.
    envoy_log_trace!("on_request_headers called");
    envoy_log_debug!("on_request_headers called");
    envoy_log_info!("on_request_headers called");
    envoy_log_warn!("on_request_headers called");
    envoy_log_error!("on_request_headers called");
    envoy_log_critical!("on_request_headers called");
    envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }
}

struct UpstreamConnectionIdFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for UpstreamConnectionIdFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(UpstreamConnectionIdFilter {})
  }
}

struct UpstreamConnectionIdFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for UpstreamConnectionIdFilter {
  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_response_headers_status {
    assert_ne!(envoy_filter.get_upstream_connection_id(), None);
    envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }
}

struct LogLevelFilterConfig {
  config_log_level: u32,
  config_info_enabled: bool,
  config_error_enabled: bool,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for LogLevelFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(LogLevelFilter {
      config_log_level: self.config_log_level,
      config_info_enabled: self.config_info_enabled,
      config_error_enabled: self.config_error_enabled,
    })
  }
}

struct LogLevelFilter {
  config_log_level: u32,
  config_info_enabled: bool,
  config_error_enabled: bool,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for LogLevelFilter {
  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_response_headers_status {
    // tests http filter handle
    let level = (get_log_level() as u32).to_string();
    envoy_filter.set_response_header("x-log-level", level.as_bytes());
    let info_enabled = is_log_enabled(envoy_dynamic_module_type_log_level::Info).to_string();
    envoy_filter.set_response_header("x-log-info-enabled", info_enabled.as_bytes());
    let error_enabled = is_log_enabled(envoy_dynamic_module_type_log_level::Error).to_string();
    envoy_filter.set_response_header("x-log-error-enabled", error_enabled.as_bytes());
    // tests filter config handle
    let config_level = self.config_log_level.to_string();
    envoy_filter.set_response_header("x-config-log-level", config_level.as_bytes());
    let config_info_enabled = self.config_info_enabled.to_string();
    envoy_filter.set_response_header("x-config-log-info-enabled", config_info_enabled.as_bytes());
    let config_error_enabled = self.config_error_enabled.to_string();
    envoy_filter.set_response_header(
      "x-config-log-error-enabled",
      config_error_enabled.as_bytes(),
    );
    envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }
}

struct HeadersHttpFilterConfig {
  headers_to_add: String,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for HeadersHttpFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    let headers_to_add: Vec<(String, String)> = self
      .headers_to_add
      .split(',')
      .map(|header| {
        let parts: Vec<&str> = header.split(':').collect();
        assert_eq!(parts.len(), 2);
        (parts[0].to_string(), parts[1].to_string())
      })
      .collect();
    Box::new(HeadersHttpFilter {
      headers_to_add,
      request_headers_called: Cell::new(false),
      request_trailers_called: Cell::new(false),
      response_headers_called: Cell::new(false),
      response_trailers_called: Cell::new(false),
    })
  }
}

struct HeadersHttpFilter {
  headers_to_add: Vec<(String, String)>,
  request_headers_called: Cell<bool>,
  request_trailers_called: Cell<bool>,
  response_headers_called: Cell<bool>,
  response_trailers_called: Cell<bool>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for HeadersHttpFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    self.request_headers_called.set(true);
    let path_header = envoy_filter
      .get_request_header_value(":path")
      .expect(":path header");
    assert_eq!(path_header.as_slice(), b"/test/long/url");
    let method_header = envoy_filter
      .get_request_header_value(":method")
      .expect(":method header");
    assert_eq!(method_header.as_slice(), b"POST");

    let foo_header = envoy_filter
      .get_request_header_value("foo")
      .expect("foo header");
    assert_eq!(foo_header.as_slice(), b"bar");
    for (name, value) in &self.headers_to_add {
      envoy_filter.set_request_header(name, value.as_bytes());
    }

    // Test setter and getter API.
    envoy_filter.set_request_header("new", b"value1");
    let new_value = envoy_filter
      .get_request_header_value("new")
      .expect("header new not found");
    assert_eq!(&new_value.as_slice(), b"value1");
    let new_values = envoy_filter.get_request_header_values("new");
    assert_eq!(new_values.len(), 1);
    assert_eq!(new_values[0].as_slice(), b"value1");

    // Test add API.
    envoy_filter.add_request_header("new", b"value2");
    let new_values = envoy_filter.get_request_header_values("new");
    assert_eq!(new_values.len(), 2);
    assert_eq!(new_values[1].as_slice(), b"value2");

    // Test remove API.
    envoy_filter.remove_request_header("new");
    let new_value = envoy_filter.get_request_header_value("new");
    assert!(new_value.is_none());
    let new_values = envoy_filter.get_request_header_values("new");
    assert_eq!(new_values.len(), 0);

    // Test worker id.
    let worker_id = envoy_filter.get_worker_index();
    assert_eq!(worker_id, 0);

    envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }

  fn on_request_trailers(
    &self,
    envoy_filter: &mut EHF,
  ) -> envoy_dynamic_module_type_on_http_filter_request_trailers_status {
    self.request_trailers_called.set(true);
    let foo_trailer = envoy_filter
      .get_request_trailer_value("foo")
      .expect("foo trailer");
    assert_eq!(foo_trailer.as_slice(), b"bar");
    for (name, value) in &self.headers_to_add {
      envoy_filter.set_request_trailer(name, value.as_bytes());
    }

    // Test setter and getter API.
    envoy_filter.set_request_trailer("new", b"value1");
    let new_value = envoy_filter
      .get_request_trailer_value("new")
      .expect("trailer new not found");
    assert_eq!(&new_value.as_slice(), b"value1");
    let new_values = envoy_filter.get_request_trailer_values("new");
    assert_eq!(new_values.len(), 1);
    assert_eq!(new_values[0].as_slice(), b"value1");

    // Test add API.
    envoy_filter.add_request_trailer("new", b"value2");
    let new_values = envoy_filter.get_request_trailer_values("new");
    assert_eq!(new_values.len(), 2);
    assert_eq!(new_values[1].as_slice(), b"value2");

    // Test remove API.
    envoy_filter.remove_request_trailer("new");
    let new_value = envoy_filter.get_request_trailer_value("new");
    assert!(new_value.is_none());
    let new_values = envoy_filter.get_request_trailer_values("new");
    assert_eq!(new_values.len(), 0);

    // Test worker id.
    let worker_id = envoy_filter.get_worker_index();
    assert_eq!(worker_id, 0);

    envoy_dynamic_module_type_on_http_filter_request_trailers_status::Continue
  }

  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_response_headers_status {
    self.response_headers_called.set(true);
    let foo_header = envoy_filter
      .get_response_header_value("foo")
      .expect("foo header");
    assert_eq!(foo_header.as_slice(), b"bar");
    for (name, value) in &self.headers_to_add {
      envoy_filter.set_response_header(name, value.as_bytes());
    }

    // Test setter and getter API.
    envoy_filter.set_response_header("new", b"value1");
    let new_value = envoy_filter
      .get_response_header_value("new")
      .expect("header new not found");
    assert_eq!(&new_value.as_slice(), b"value1");
    let new_values = envoy_filter.get_response_header_values("new");
    assert_eq!(new_values.len(), 1);
    assert_eq!(new_values[0].as_slice(), b"value1");

    // Test add API.
    envoy_filter.add_response_header("new", b"value2");
    let new_values = envoy_filter.get_response_header_values("new");
    assert_eq!(new_values.len(), 2);
    assert_eq!(new_values[1].as_slice(), b"value2");

    // Test remove API.
    envoy_filter.remove_response_header("new");
    let new_value = envoy_filter.get_response_header_value("new");
    assert!(new_value.is_none());
    let new_values = envoy_filter.get_response_header_values("new");
    assert_eq!(new_values.len(), 0);

    // Test worker id.
    let worker_id = envoy_filter.get_worker_index();
    assert_eq!(worker_id, 0);

    envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }

  fn on_response_trailers(
    &self,
    envoy_filter: &mut EHF,
  ) -> envoy_dynamic_module_type_on_http_filter_response_trailers_status {
    self.response_trailers_called.set(true);
    let foo_trailer = envoy_filter
      .get_response_trailer_value("foo")
      .expect("foo trailer");
    assert_eq!(foo_trailer.as_slice(), b"bar");
    for (name, value) in &self.headers_to_add {
      envoy_filter.set_response_trailer(name, value.as_bytes());
    }

    // Test setter and getter API.
    envoy_filter.set_response_trailer("new", b"value1");
    let new_value = envoy_filter
      .get_response_trailer_value("new")
      .expect("trailer new not found");
    assert_eq!(&new_value.as_slice(), b"value1");
    let new_values = envoy_filter.get_response_trailer_values("new");
    assert_eq!(new_values.len(), 1);
    assert_eq!(new_values[0].as_slice(), b"value1");

    // Test add API.
    envoy_filter.add_response_trailer("new", b"value2");
    let new_values = envoy_filter.get_response_trailer_values("new");
    assert_eq!(new_values.len(), 2);
    assert_eq!(new_values[1].as_slice(), b"value2");

    // Test remove API.
    envoy_filter.remove_response_trailer("new");
    let new_value = envoy_filter.get_response_trailer_value("new");
    assert!(new_value.is_none());
    let new_values = envoy_filter.get_response_trailer_values("new");
    assert_eq!(new_values.len(), 0);

    // Test worker id.
    let worker_id = envoy_filter.get_worker_index();
    assert_eq!(worker_id, 0);

    envoy_dynamic_module_type_on_http_filter_response_trailers_status::Continue
  }
}

impl Drop for HeadersHttpFilter {
  fn drop(&mut self) {
    assert!(self.request_headers_called.get());
    assert!(self.request_trailers_called.get());
    assert!(self.response_headers_called.get());
    assert!(self.response_trailers_called.get());
  }
}

struct HeaderCallbacksOnCreationConfig {
  headers_to_add: String,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for HeaderCallbacksOnCreationConfig {
  fn new_http_filter(&self, envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    for header in self.headers_to_add.split(',') {
      let parts: Vec<&str> = header.split(':').collect();
      if parts.len() == 2 {
        envoy.set_request_header(parts[0], parts[1].as_bytes());
      }
    }
    Box::new(HeaderCallbacksOnCreationFilter {})
  }
}

struct HeaderCallbacksOnCreationFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for HeaderCallbacksOnCreationFilter {}

struct PerRouteFilterConfig {
  value: String,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for PerRouteFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(PerRouteFilter {
      value: self.value.clone(),
      per_route_config: RefCell::new(None),
    })
  }
}
struct PerRouteFilter {
  value: String,
  per_route_config: RefCell<Option<std::sync::Arc<dyn Any + Send + Sync>>>,
}

struct PerRoutePerRouteFilterConfig {
  value: String,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for PerRouteFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    envoy_filter.set_request_header("x-config", self.value.as_bytes());
    *self.per_route_config.borrow_mut() = envoy_filter.get_most_specific_route_config();
    if let Some(ref per_route_config) = *self.per_route_config.borrow() {
      let per_route_config = per_route_config
        .downcast_ref::<PerRoutePerRouteFilterConfig>()
        .expect("wrong type for per route config");
      envoy_filter.set_request_header("x-per-route-config", per_route_config.value.as_bytes());
    }

    envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }

  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
    if let Some(ref per_route_config) = *self.per_route_config.borrow() {
      let per_route_config = per_route_config
        .downcast_ref::<PerRoutePerRouteFilterConfig>()
        .expect("wrong type for per route config");
      envoy_filter.set_response_header(
        "x-per-route-config-response",
        per_route_config.value.as_bytes(),
      );
    }

    abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }
}

struct BodyCallbacksFilterConfig {
  immediate_end_of_stream: bool,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for BodyCallbacksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(BodyCallbacksFilter {
      immediate_end_of_stream: self.immediate_end_of_stream,
      seen_request_body: Cell::new(false),
      seen_response_body: Cell::new(false),
    })
  }
}

struct BodyCallbacksFilter {
  /// This is true when we should not see end_of_stream=false, configured by the filter config.
  immediate_end_of_stream: bool,
  seen_request_body: Cell<bool>,
  seen_response_body: Cell<bool>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for BodyCallbacksFilter {
  fn on_request_headers(
    &self,
    _envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  }

  fn on_request_body(
    &self,
    envoy_filter: &mut EHF,
    end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_body_status {
    if !end_of_stream {
      assert!(!self.immediate_end_of_stream);
      // Buffer the request body until the end of stream.
      return envoy_dynamic_module_type_on_http_filter_request_body_status::StopIterationAndBuffer;
    }
    self.seen_request_body.set(true);

    let mut received_body_len: usize = 0;
    let mut buffered_body_len: usize = 0;
    let mut body_content = String::new();

    let buffered_body = envoy_filter.get_buffered_request_body();
    if let Some(buffered_body) = buffered_body {
      for chunk in buffered_body {
        buffered_body_len += chunk.as_slice().len();
        body_content.push_str(std::str::from_utf8(chunk.as_slice()).unwrap());
      }
      let buffered_body_len_directly = envoy_filter.get_buffered_request_body_size();
      assert_eq!(buffered_body_len, buffered_body_len_directly);
    }

    let received_body = envoy_filter.get_received_request_body();
    if let Some(received_body) = received_body {
      for chunk in received_body {
        received_body_len += chunk.as_slice().len();
        body_content.push_str(std::str::from_utf8(chunk.as_slice()).unwrap());
      }
      let received_body_len_directly = envoy_filter.get_received_request_body_size();
      assert_eq!(received_body_len, received_body_len_directly);
    }

    assert_eq!(body_content, "request_body");

    // Drain the request body.
    envoy_filter.drain_received_request_body(received_body_len);
    envoy_filter.drain_buffered_request_body(buffered_body_len);

    // Append the new request body.
    envoy_filter.append_received_request_body(b"new_request_body");
    // Plus we need to set the content length.
    envoy_filter.set_request_header("content-length", b"16");

    let worker_id = envoy_filter.get_worker_index();
    assert_eq!(worker_id, 0);

    envoy_dynamic_module_type_on_http_filter_request_body_status::Continue
  }

  fn on_response_headers(
    &self,
    _envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
    envoy_dynamic_module_type_on_http_filter_response_headers_status::StopIteration
  }

  fn on_response_body(
    &self,
    envoy_filter: &mut EHF,
    end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_response_body_status {
    if !end_of_stream {
      // Buffer the response body until the end of stream.
      return envoy_dynamic_module_type_on_http_filter_response_body_status::StopIterationAndBuffer;
    }
    self.seen_response_body.set(true);

    let mut buffered_body_len: usize = 0;
    let mut received_body_len: usize = 0;
    let mut body_content = String::new();

    let buffered_body = envoy_filter.get_buffered_response_body();
    if let Some(buffered_body) = buffered_body {
      for chunk in buffered_body {
        buffered_body_len += chunk.as_slice().len();
        body_content.push_str(std::str::from_utf8(chunk.as_slice()).unwrap());
      }
      let buffered_body_len_directly = envoy_filter.get_buffered_response_body_size();
      assert_eq!(buffered_body_len, buffered_body_len_directly);
    }

    let received_body = envoy_filter.get_received_response_body();
    if let Some(received_body) = received_body {
      for chunk in received_body {
        received_body_len += chunk.as_slice().len();
        body_content.push_str(std::str::from_utf8(chunk.as_slice()).unwrap());
      }
      let received_body_len_directly = envoy_filter.get_received_response_body_size();
      assert_eq!(received_body_len, received_body_len_directly);
    }

    assert_eq!(body_content, "response_body");

    // Drain the response body.
    envoy_filter.drain_received_response_body(received_body_len);
    envoy_filter.drain_buffered_response_body(buffered_body_len);
    // Append the new response body.
    envoy_filter.append_received_response_body(b"new_response_body");
    // Plus we need to set the content length.
    envoy_filter.set_response_header("content-length", b"17");

    let worker_id = envoy_filter.get_worker_index();
    assert_eq!(worker_id, 0);

    envoy_dynamic_module_type_on_http_filter_response_body_status::Continue
  }
}

impl Drop for BodyCallbacksFilter {
  fn drop(&mut self) {
    assert!(self.seen_request_body.get());
    assert!(self.seen_response_body.get());
  }
}

/// Creates filters that send a local reply when the load shed point named in the filter config
/// sheds the request. Otherwise the filters tell the upstream in a request header whether they got
/// the load shed point.
struct LoadShedPointFilterConfig {
  load_shed_point: Option<Box<dyn EnvoyLoadShedPoint>>,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for LoadShedPointFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(LoadShedPointFilter {
      has_load_shed_point: self.load_shed_point.is_some(),
      shed_load: self
        .load_shed_point
        .as_ref()
        .is_some_and(|load_shed_point| load_shed_point.should_shed_load()),
    })
  }
}

struct LoadShedPointFilter {
  has_load_shed_point: bool,
  shed_load: bool,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for LoadShedPointFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    if !self.shed_load {
      let presence: &[u8] = if self.has_load_shed_point {
        b"present"
      } else {
        b"absent"
      };
      envoy_filter.set_request_header("x-load-shed-point", presence);
      return envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue;
    }
    envoy_filter.send_response(503, &[], Some(b"shed"), None);
    envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  }
}

struct SendResponseHttpFilterConfig {
  f: SendResponseHttpFilter,
}

impl SendResponseHttpFilterConfig {
  fn new(config: &[u8]) -> Self {
    let f = match config {
      b"on_request_headers" => SendResponseHttpFilter::RequestHeader,
      b"on_request_body" => SendResponseHttpFilter::RequestBody,
      b"on_response_headers" => SendResponseHttpFilter::ResponseHeader,
      _ => panic!("Unknown filter name: {config:?}"),
    };
    Self { f }
  }
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for SendResponseHttpFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(self.f)
  }
}

#[derive(Debug, Clone, Copy, PartialEq)]
enum SendResponseHttpFilter {
  RequestHeader,
  RequestBody,
  ResponseHeader,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for SendResponseHttpFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    if self == &SendResponseHttpFilter::RequestHeader {
      envoy_filter.send_response(
        200,
        &[("some_header", b"some_value")],
        Some(b"local_response_body_from_on_request_headers"),
        Some("test_details"),
      );
      envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
    } else {
      envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
    }
  }

  fn on_request_body(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_body_status {
    if self == &SendResponseHttpFilter::RequestBody {
      envoy_filter.send_response(
        200,
        &[("some_header", b"some_value")],
        Some(b"local_response_body_from_on_request_body"),
        None,
      );
      envoy_dynamic_module_type_on_http_filter_request_body_status::StopIterationAndBuffer
    } else {
      envoy_dynamic_module_type_on_http_filter_request_body_status::Continue
    }
  }

  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
    if self == &SendResponseHttpFilter::ResponseHeader {
      envoy_filter.send_response(
        500,
        &[("some_header", b"some_value")],
        Some(b"local_response_body_from_on_response_headers"),
        None,
      );
      return envoy_dynamic_module_type_on_http_filter_response_headers_status::StopIteration;
    }
    envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }
}

struct HttpCalloutsFilterConfig {
  cluster_name: String,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for HttpCalloutsFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(HttpCalloutsFilter {
      cluster_name: self.cluster_name.clone(),
      callout_handle: Cell::new(0),
    })
  }
}

struct HttpCalloutsFilter {
  cluster_name: String,
  callout_handle: Cell<u64>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for HttpCalloutsFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    let (result, handle) = envoy_filter.send_http_callout(
      &self.cluster_name,
      &[
        (":path", b"/"),
        (":method", b"GET"),
        ("host", b"example.com"),
      ],
      Some(b"http_callout_body"),
      1000,
    );
    if result != envoy_dynamic_module_type_http_callout_init_result::Success {
      envoy_filter.send_response(500, &[("foo", b"bar")], None, None);
    }
    self.callout_handle.set(handle);
    envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  }

  fn on_http_callout_done(
    &self,
    envoy_filter: &mut EHF,
    callout_id: u64,
    result: abi::envoy_dynamic_module_type_http_callout_result,
    response_headers: Option<&[(EnvoyBuffer, EnvoyBuffer)]>,
    response_body: Option<&[EnvoyBuffer]>,
  ) {
    if self.cluster_name == "resetting_cluster" {
      assert_eq!(result, envoy_dynamic_module_type_http_callout_result::Reset);
      return;
    }
    assert_eq!(
      result,
      envoy_dynamic_module_type_http_callout_result::Success
    );
    assert_eq!(callout_id, self.callout_handle.get());
    assert!(response_headers.is_some());
    assert!(response_body.is_some());
    let response_headers = response_headers.unwrap();
    let response_body = response_body.unwrap();
    let mut found_header = false;
    for (name, value) in response_headers {
      if name.as_slice() == b"some_header" {
        assert_eq!(value.as_slice(), b"some_value");
        found_header = true;
        break;
      }
    }
    assert!(found_header, "Expected header 'some_header' not found");
    let mut body = String::new();
    for chunk in response_body {
      body.push_str(std::str::from_utf8(chunk.as_slice()).unwrap());
    }
    assert_eq!(body, "response_body_from_callout");

    envoy_filter.send_response(
      200,
      &[("some_header", b"some_value")],
      Some(b"local_response_body"),
      Some("callout_success"),
    );
  }
}

struct HttpFilterSchedulerConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for HttpFilterSchedulerConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(HttpFilterScheduler {
      event_ids: RefCell::new(vec![]),
      thread_handles: RefCell::new(vec![]),
    })
  }
}

/// This spawns a thread for each request and response header callback and stops iteration at these
/// event hooks.
struct HttpFilterScheduler {
  event_ids: RefCell<Vec<u64>>,
  thread_handles: RefCell<Vec<std::thread::JoinHandle<()>>>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for HttpFilterScheduler {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    let scheduler = envoy_filter.new_scheduler();
    let thread = std::thread::spawn(move || {
      scheduler.commit(0);
      scheduler.commit(1);
    });
    self.thread_handles.borrow_mut().push(thread);
    envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  }

  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_response_headers_status {
    let scheduler = envoy_filter.new_scheduler();
    let thread = std::thread::spawn(move || {
      scheduler.commit(2);
      scheduler.commit(3);
    });
    self.thread_handles.borrow_mut().push(thread);
    envoy_dynamic_module_type_on_http_filter_response_headers_status::StopIteration
  }

  fn on_scheduled(&self, envoy_filter: &mut EHF, event_id: u64) {
    self.event_ids.borrow_mut().push(event_id);
    if event_id == 1 {
      envoy_filter.continue_decoding()
    } else if event_id == 3 {
      envoy_filter.continue_encoding()
    }
  }
}

impl Drop for HttpFilterScheduler {
  fn drop(&mut self) {
    assert_eq!(*self.event_ids.borrow(), vec![0, 1, 2, 3]);
    assert_eq!(self.thread_handles.borrow().len(), 2);
    for thread in self.thread_handles.borrow_mut().drain(..) {
      thread.join().expect("Failed to join thread");
    }
  }
}

struct ContinueReplayStopsAgainConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for ContinueReplayStopsAgainConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(ContinueReplayStopsAgainFilter {
      scheduler: RefCell::new(None),
      ticker: RefCell::new(None),
      continued: Arc::new(AtomicBool::new(false)),
      in_continue: Cell::new(false),
      replayed_body_stops: Cell::new(0),
    })
  }
}

/// The size of the request body the test sends.
const CONTINUE_REPLAY_BODY_SIZE: usize = 10;

/// This stops all iteration at the request headers and continues once the whole request body is
/// buffered, so Envoy replays the body into on_request_body from inside the continue. That hook
/// appends one byte, so the upstream sees that the replay ran, stops the request again and
/// schedules a second continue, which has to reach Envoy for the request to go upstream.
struct ContinueReplayStopsAgainFilter {
  scheduler: RefCell<Option<Box<dyn EnvoyHttpFilterScheduler>>>,
  // Commits event 1 every millisecond until the filter continues. Committing it again from
  // on_scheduled would run it again in the same event loop iteration, before the worker reads
  // the rest of the body.
  ticker: RefCell<Option<std::thread::JoinHandle<()>>>,
  continued: Arc<AtomicBool>,
  in_continue: Cell<bool>,
  replayed_body_stops: Cell<u32>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for ContinueReplayStopsAgainFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    *self.scheduler.borrow_mut() = Some(Box::new(envoy_filter.new_scheduler()));
    let ticker_scheduler = envoy_filter.new_scheduler();
    let continued = self.continued.clone();
    *self.ticker.borrow_mut() = Some(std::thread::spawn(move || {
      while !continued.load(Ordering::SeqCst) {
        ticker_scheduler.commit(1);
        std::thread::sleep(Duration::from_millis(1));
      }
    }));
    envoy_dynamic_module_type_on_http_filter_request_headers_status::StopAllIterationAndBuffer
  }

  fn on_request_body(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_body_status {
    if self.in_continue.get() && self.replayed_body_stops.get() == 0 {
      self.replayed_body_stops.set(1);
      envoy_filter.append_received_request_body(b"x");
      if let Some(scheduler) = self.scheduler.borrow().as_ref() {
        scheduler.commit(2);
      }
      return envoy_dynamic_module_type_on_http_filter_request_body_status::StopIterationAndBuffer;
    }
    envoy_dynamic_module_type_on_http_filter_request_body_status::Continue
  }

  fn on_scheduled(&self, envoy_filter: &mut EHF, event_id: u64) {
    if event_id == 1 {
      if self.continued.load(Ordering::SeqCst)
        || envoy_filter.get_buffered_request_body_size() < CONTINUE_REPLAY_BODY_SIZE
      {
        return;
      }
      self.continued.store(true, Ordering::SeqCst);
    }
    self.in_continue.set(true);
    envoy_filter.continue_decoding();
    self.in_continue.set(false);
  }
}

impl Drop for ContinueReplayStopsAgainFilter {
  fn drop(&mut self) {
    self.continued.store(true, Ordering::SeqCst);
    if let Some(ticker) = self.ticker.borrow_mut().take() {
      ticker.join().expect("Failed to join thread");
    }
  }
}

struct InjectBodyAfterHeadersConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for InjectBodyAfterHeadersConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(InjectBodyAfterHeadersFilter {
      scheduler: RefCell::new(None),
      dropped_in_hooks: Cell::new(true),
    })
  }
}

/// The bodies the inject_body_after_headers filter gives a header-only request and response.
const INJECTED_REQUEST_BODY: &[u8] = b"injected request body";
const INJECTED_RESPONSE_BODY: &[u8] = b"injected response body";

/// This gives a header-only request and a header-only response a body. Each headers hook returns
/// `ContinueAndDontEndStream` and schedules an event, from which the filter injects the body with
/// the end of the stream. An injection from inside a headers hook has to be dropped, so the filter
/// injects from the events only when Envoy dropped both. The unit tests of the filter pin the drop
/// itself.
struct InjectBodyAfterHeadersFilter {
  scheduler: RefCell<Option<Box<dyn EnvoyHttpFilterScheduler>>>,
  dropped_in_hooks: Cell<bool>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for InjectBodyAfterHeadersFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    if !end_of_stream {
      return envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue;
    }
    if envoy_filter.inject_request_data(INJECTED_REQUEST_BODY, true) {
      self.dropped_in_hooks.set(false);
    }
    let scheduler: Box<dyn EnvoyHttpFilterScheduler> = Box::new(envoy_filter.new_scheduler());
    scheduler.commit(0);
    *self.scheduler.borrow_mut() = Some(scheduler);
    envoy_dynamic_module_type_on_http_filter_request_headers_status::ContinueAndDontEndStream
  }

  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_response_headers_status {
    if !end_of_stream {
      return envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue;
    }
    if envoy_filter.inject_response_data(INJECTED_RESPONSE_BODY, true) {
      self.dropped_in_hooks.set(false);
    }
    if let Some(scheduler) = self.scheduler.borrow().as_ref() {
      scheduler.commit(1);
    }
    envoy_dynamic_module_type_on_http_filter_response_headers_status::ContinueAndDontEndStream
  }

  fn on_scheduled(&self, envoy_filter: &mut EHF, event_id: u64) {
    if !self.dropped_in_hooks.get() {
      return;
    }
    match event_id {
      0 => {
        envoy_filter.inject_request_data(INJECTED_REQUEST_BODY, true);
      },
      1 => {
        envoy_filter.inject_response_data(INJECTED_RESPONSE_BODY, true);
      },
      _ => {},
    }
  }
}

struct InjectHeldBodyConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for InjectHeldBodyConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(InjectHeldBodyFilter {
      scheduler: RefCell::new(None),
      held: RefCell::new(Vec::new()),
    })
  }
}

/// This holds every request body chunk with `StopIterationNoBuffer` and, once the body ends,
/// injects it upper-cased from a scheduled event. An injection from inside the body hook has to be
/// dropped, so only then does the filter upper-case the body and inject it from the event, and an
/// allowed in-hook injection sends the body unchanged, which the test catches.
struct InjectHeldBodyFilter {
  scheduler: RefCell<Option<Box<dyn EnvoyHttpFilterScheduler>>>,
  held: RefCell<Vec<u8>>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for InjectHeldBodyFilter {
  fn on_request_body(
    &self,
    envoy_filter: &mut EHF,
    end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_body_status {
    if let Some(chunks) = envoy_filter.get_received_request_body() {
      let mut held = self.held.borrow_mut();
      for chunk in &chunks {
        held.extend_from_slice(chunk.as_slice());
      }
    }
    if end_of_stream && !envoy_filter.inject_request_data(&self.held.borrow(), true) {
      self.held.borrow_mut().make_ascii_uppercase();
      let scheduler: Box<dyn EnvoyHttpFilterScheduler> = Box::new(envoy_filter.new_scheduler());
      scheduler.commit(0);
      *self.scheduler.borrow_mut() = Some(scheduler);
    }
    envoy_dynamic_module_type_on_http_filter_request_body_status::StopIterationNoBuffer
  }

  fn on_scheduled(&self, envoy_filter: &mut EHF, _event_id: u64) {
    envoy_filter.inject_request_data(&self.held.borrow(), true);
  }
}

/// The size and count of the chunks the paced_inject filter gives a header-only request as a body.
const PACED_INJECT_CHUNK_SIZE: usize = 16 * 1024;
const PACED_INJECT_CHUNKS: usize = 64;
/// How long the paced_inject filter waits after the request headers before its first chunk.
const PACED_INJECT_START_DELAY: Duration = Duration::from_millis(300);

/// Chunk `index` of the paced_inject filter's body, one letter repeated, so the test can check
/// the order.
fn paced_inject_chunk(index: usize) -> Vec<u8> {
  vec![b'a' + (index % 26) as u8; PACED_INJECT_CHUNK_SIZE]
}

struct PacedInjectConfig {
  upstream_watermark: bool,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for PacedInjectConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(PacedInjectFilter {
      upstream_watermark: self.upstream_watermark,
      scheduler: RefCell::new(None),
      injected: Cell::new(0),
      above_high_watermark: Cell::new(0),
      high_calls: Cell::new(0),
      low_calls: Cell::new(0),
      injected_at_first_high: Cell::new(None),
      injected_at_first_low: Cell::new(None),
      start_thread: RefCell::new(None),
    })
  }
}

/// This gives a header-only request a body of PACED_INJECT_CHUNKS chunks, which it injects from
/// scheduled events. Its headers hook returns ContinueAndDontEndStream, and each event injects
/// chunks until the body ends or the upstream goes over its high watermark. After the low
/// watermark it resumes from a new event, since an injection from inside a hook is dropped. The
/// response headers carry the calls the upstream watermark hooks saw and the chunks it had injected
/// at the first high and the first low watermark, which are equal when it paused between them.
struct PacedInjectFilter {
  upstream_watermark: bool,
  scheduler: RefCell<Option<Box<dyn EnvoyHttpFilterScheduler>>>,
  injected: Cell<usize>,
  above_high_watermark: Cell<u32>,
  high_calls: Cell<u32>,
  low_calls: Cell<u32>,
  injected_at_first_high: Cell<Option<usize>>,
  injected_at_first_low: Cell<Option<usize>>,
  start_thread: RefCell<Option<std::thread::JoinHandle<()>>>,
}

impl Drop for PacedInjectFilter {
  fn drop(&mut self) {
    if let Some(thread) = self.start_thread.borrow_mut().take() {
      thread.join().unwrap();
    }
  }
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for PacedInjectFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    if !end_of_stream {
      return envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue;
    }
    // The first chunk waits PACED_INJECT_START_DELAY, which gives the test time to stop the
    // upstream from reading before the body starts.
    let start = envoy_filter.new_scheduler();
    *self.start_thread.borrow_mut() = Some(std::thread::spawn(move || {
      std::thread::sleep(PACED_INJECT_START_DELAY);
      start.commit(0);
    }));
    let scheduler: Box<dyn EnvoyHttpFilterScheduler> = Box::new(envoy_filter.new_scheduler());
    *self.scheduler.borrow_mut() = Some(scheduler);
    envoy_dynamic_module_type_on_http_filter_request_headers_status::ContinueAndDontEndStream
  }

  fn on_scheduled(&self, envoy_filter: &mut EHF, _event_id: u64) {
    while self.injected.get() < PACED_INJECT_CHUNKS {
      // The high watermark hook can run inside an injection, so this checks it before each one.
      // The low watermark hook schedules the next event.
      if self.above_high_watermark.get() > 0 {
        return;
      }
      let index = self.injected.get();
      // Counted before the call, since the high watermark hook runs inside the injection that
      // takes the upstream over its high watermark.
      self.injected.set(index + 1);
      if !envoy_filter
        .inject_request_data(&paced_inject_chunk(index), index + 1 == PACED_INJECT_CHUNKS)
      {
        self.injected.set(index);
        return;
      }
    }
  }

  fn on_upstream_above_write_buffer_high_watermark(&self, _envoy_filter: &mut EHF) {
    self
      .above_high_watermark
      .set(self.above_high_watermark.get() + 1);
    self.high_calls.set(self.high_calls.get() + 1);
    if self.injected_at_first_high.get().is_none() {
      self.injected_at_first_high.set(Some(self.injected.get()));
    }
  }

  fn on_upstream_below_write_buffer_low_watermark(&self, _envoy_filter: &mut EHF) {
    self.low_calls.set(self.low_calls.get() + 1);
    if self.injected_at_first_low.get().is_none() {
      self.injected_at_first_low.set(Some(self.injected.get()));
    }
    let above = self.above_high_watermark.get().saturating_sub(1);
    self.above_high_watermark.set(above);
    if above == 0 && self.injected.get() < PACED_INJECT_CHUNKS {
      if let Some(scheduler) = self.scheduler.borrow().as_ref() {
        scheduler.commit(0);
      }
    }
  }

  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_response_headers_status {
    envoy_filter.set_response_header(
      "x-upstream-watermark-enabled",
      self.upstream_watermark.to_string().as_bytes(),
    );
    envoy_filter.set_response_header(
      "x-upstream-high-calls",
      self.high_calls.get().to_string().as_bytes(),
    );
    envoy_filter.set_response_header(
      "x-upstream-low-calls",
      self.low_calls.get().to_string().as_bytes(),
    );
    let at_first_high = self
      .injected_at_first_high
      .get()
      .map_or_else(|| "none".to_string(), |n| n.to_string());
    envoy_filter.set_response_header("x-injected-at-first-high", at_first_high.as_bytes());
    let at_first_low = self
      .injected_at_first_low
      .get()
      .map_or_else(|| "none".to_string(), |n| n.to_string());
    envoy_filter.set_response_header("x-injected-at-first-low", at_first_low.as_bytes());
    envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }
}

struct SpanAcrossCallbacksConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for SpanAcrossCallbacksConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(SpanAcrossCallbacksFilter {
      child_span: RefCell::new(None),
      thread_handle: RefCell::new(None),
    })
  }
}

/// Spawns a child span in on_request_headers, starts off-thread work, and finishes the span from
/// on_scheduled to show that a span can cover work that runs between event hooks.
struct SpanAcrossCallbacksFilter {
  child_span: RefCell<Option<Box<dyn EnvoyChildSpan>>>,
  thread_handle: RefCell<Option<std::thread::JoinHandle<()>>>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for SpanAcrossCallbacksFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    if let Some(span) = envoy_filter.get_active_span() {
      *self.child_span.borrow_mut() = span.spawn_child("off_thread_work");
    }
    let scheduler = envoy_filter.new_scheduler();
    let thread = std::thread::spawn(move || {
      scheduler.commit(1);
    });
    *self.thread_handle.borrow_mut() = Some(thread);
    envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  }

  fn on_scheduled(&self, envoy_filter: &mut EHF, _event_id: u64) {
    if let Some(mut child) = self.child_span.borrow_mut().take() {
      child.set_tag("completed", "true");
      child.finish();
    }
    envoy_filter.continue_decoding();
  }
}

impl Drop for SpanAcrossCallbacksFilter {
  fn drop(&mut self) {
    if let Some(thread) = self.thread_handle.borrow_mut().take() {
      thread.join().expect("Failed to join thread");
    }
  }
}

/// This implements a fake external caching filter that simulates an asynchronous cache lookup.
struct FakeExternalCachingFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for FakeExternalCachingFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(FakeExternalCachingFilter {
      rx: RefCell::new(None),
      thread_handles: RefCell::new(vec![]),
    })
  }
}

struct FakeExternalCachingFilter {
  rx: RefCell<Option<std::sync::mpsc::Receiver<String>>>,
  thread_handles: RefCell<Vec<std::thread::JoinHandle<()>>>,
}

impl Drop for FakeExternalCachingFilter {
  fn drop(&mut self) {
    for thread_handle in self.thread_handles.borrow_mut().drain(..) {
      thread_handle.join().expect("Failed to join thread");
    }
  }
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for FakeExternalCachingFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    // Get the cache key from the request header, which is owned by the Envoy filter.
    let cache_key_header_value = envoy_filter.get_request_header_value("cacahe-key").unwrap();
    // Construct the cache key String from the Envoy buffer so that it can be sent to the different
    // thread.
    let mut cache_key = String::new();
    cache_key.push_str(std::str::from_utf8(cache_key_header_value.as_slice()).unwrap());
    // We need to send the found cached response body back to the worker thread,
    // so we use a channel to communicate between the filter and the worker thread safely.
    //
    // Alternatively, you can use Arc<Mutex<>> or similar constructs.
    let (cx, rx) = std::sync::mpsc::channel();
    *self.rx.borrow_mut() = Some(rx);
    // In real world scenarios, rather than spawning a thread per request,
    // you would typically use a thread pool or an async runtime to handle
    // the asynchronous I/O or computation.
    let scheduler = envoy_filter.new_scheduler();
    let thread_handle = std::thread::spawn(move || {
      // Simulate some processing to check if the cache key exists.
      let cache_hit = if cache_key == "existing" {
        // Do some processing to get the cached response body in real world.
        let cached_body = "cached_response_body".to_string();
        // If the cache key exists, we send it back to the Envoy filter.
        cx.send(cached_body).unwrap();
        1
      } else {
        0
      };
      // We use the event_id pased to the commit method to indicate if the cache key was found.
      scheduler.commit(cache_hit);
    });
    self.thread_handles.borrow_mut().push(thread_handle);
    // Return StopIteration to indicate that we will continue the processing
    // once the scheduled event is completed.
    envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  }

  fn on_scheduled(&self, envoy_filter: &mut EHF, event_id: u64) {
    match event_id {
      // Event from the on_request_headers when the cache key was not found.
      0 => {
        // Ensure that it is possible to set response headers on the generic scheduled event.
        envoy_filter.set_request_header("on-scheduled", b"req");
        envoy_filter.continue_decoding();
      },
      // Event from the on_scheduled when the cache key was found.
      1 => {
        let result = self.rx.borrow_mut().take().unwrap().recv().unwrap();
        envoy_filter.send_response(200, &[("cached", b"yes")], Some(result.as_bytes()), None);
      },
      // Event from the on_response_headers.
      2 => {
        // Ensure that it is possible to set response headers on the generic scheduled event.
        envoy_filter.set_response_header("on-scheduled", b"res");
        envoy_filter.continue_encoding();
      },
      _ => unreachable!(),
    }
  }

  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
    let scheduler = envoy_filter.new_scheduler();
    let thread_handle = std::thread::spawn(move || {
      scheduler.commit(2);
    });
    self.thread_handles.borrow_mut().push(thread_handle);

    // Return StopIteration to indicate that we will continue the processing
    // once the scheduled event is completed.
    envoy_dynamic_module_type_on_http_filter_response_headers_status::StopIteration
  }
}

struct StatsCallbacksFilterConfig {
  requests_total: EnvoyCounterId,
  requests_pending: EnvoyGaugeId,
  requests_header_values: EnvoyHistogramId,
  requests_set_value: EnvoyGaugeId,
  entrypoint_total: EnvoyCounterVecId,
  entrypoint_pending: EnvoyGaugeVecId,
  entrypoint_header_values: EnvoyHistogramVecId,
  entrypoint_set_value: EnvoyGaugeVecId,
  header_to_count: String,
  header_to_set: String,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for StatsCallbacksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(StatsCallbacksFilter {
      requests_total: self.requests_total,
      requests_pending: self.requests_pending,
      requests_header_values: self.requests_header_values,
      requests_set_value: self.requests_set_value,
      entrypoint_total: self.entrypoint_total,
      entrypoint_pending: self.entrypoint_pending,
      entrypoint_header_values: self.entrypoint_header_values,
      entrypoint_set_value: self.entrypoint_set_value,
      header_to_count: self.header_to_count.clone(),
      header_to_set: self.header_to_set.clone(),
      method: RefCell::new(None),
    })
  }
}

struct StatsCallbacksFilter {
  requests_total: EnvoyCounterId,
  requests_pending: EnvoyGaugeId,
  requests_set_value: EnvoyGaugeId,
  requests_header_values: EnvoyHistogramId,

  entrypoint_total: EnvoyCounterVecId,
  entrypoint_pending: EnvoyGaugeVecId,
  entrypoint_set_value: EnvoyGaugeVecId,
  entrypoint_header_values: EnvoyHistogramVecId,
  header_to_count: String,
  header_to_set: String,
  method: RefCell<Option<String>>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for StatsCallbacksFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    envoy_filter
      .increment_counter(self.requests_total, 1)
      .unwrap();
    envoy_filter
      .increase_gauge(self.requests_pending, 1)
      .unwrap();
    let method = envoy_filter.get_request_header_value(":method").unwrap();
    let method = std::str::from_utf8(method.as_slice()).unwrap();
    envoy_filter
      .increment_counter_vec(self.entrypoint_total, &["on_request_headers", method], 1)
      .unwrap();
    envoy_filter
      .increase_gauge_vec(self.entrypoint_pending, &["on_request_headers", method], 1)
      .unwrap();
    *self.method.borrow_mut() = Some(method.to_owned());

    // Record histogram value to provided value in header
    if let Some(header_val) = envoy_filter.get_request_header_value(self.header_to_count.as_str()) {
      let header_val = std::str::from_utf8(header_val.as_slice())
        .unwrap()
        .parse()
        .unwrap();
      envoy_filter
        .record_histogram_value(self.requests_header_values, header_val)
        .unwrap();
      envoy_filter
        .record_histogram_value_vec(
          self.entrypoint_header_values,
          &["on_request_headers", method],
          header_val,
        )
        .unwrap();
    }

    // Set gauges to provided value in header
    if let Some(header_val) = envoy_filter.get_request_header_value(self.header_to_set.as_str()) {
      let header_val = std::str::from_utf8(header_val.as_slice())
        .unwrap()
        .parse()
        .unwrap();
      envoy_filter
        .set_gauge(self.requests_set_value, header_val)
        .unwrap();
      envoy_filter
        .set_gauge_vec(
          self.entrypoint_set_value,
          &["on_request_headers", method],
          header_val,
        )
        .unwrap();
    }

    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }

  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
    let method_ref = self.method.borrow();
    let method = method_ref.as_ref().unwrap().as_str();
    envoy_filter
      .increment_counter_vec(self.entrypoint_total, &["on_response_headers", method], 1)
      .unwrap();
    envoy_filter
      .decrease_gauge(self.requests_pending, 1)
      .unwrap();
    envoy_filter
      .decrease_gauge_vec(self.entrypoint_pending, &["on_request_headers", method], 1)
      .unwrap();
    envoy_filter
      .increase_gauge_vec(self.entrypoint_pending, &["on_response_headers", method], 1)
      .unwrap();

    // Record histogram value to provided value in header
    if let Some(header_val) = envoy_filter.get_response_header_value(self.header_to_count.as_str())
    {
      let header_val = std::str::from_utf8(header_val.as_slice())
        .unwrap()
        .parse()
        .unwrap();
      envoy_filter
        .record_histogram_value_vec(
          self.entrypoint_header_values,
          &["on_response_headers", method],
          header_val,
        )
        .unwrap();
    }

    // Set gauges to provided value in header
    if let Some(header_val) = envoy_filter.get_response_header_value(self.header_to_set.as_str()) {
      let header_val = std::str::from_utf8(header_val.as_slice())
        .unwrap()
        .parse()
        .unwrap();
      envoy_filter
        .set_gauge_vec(
          self.entrypoint_set_value,
          &["on_response_headers", method],
          header_val,
        )
        .unwrap();
    }

    abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }

  fn on_stream_complete(&self, envoy_filter: &mut EHF) {
    let method_ref = self.method.borrow();
    let method = method_ref.as_ref().unwrap().as_str();
    envoy_filter
      .decrease_gauge_vec(self.entrypoint_pending, &["on_response_headers", method], 1)
      .unwrap();
  }
}

struct UpstreamConnectionAttemptsFilterConfig {
  observed_total: EnvoyCounterId,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for UpstreamConnectionAttemptsFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(UpstreamConnectionAttemptsFilter {
      observed_total: self.observed_total,
    })
  }
}

struct UpstreamConnectionAttemptsFilter {
  observed_total: EnvoyCounterId,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for UpstreamConnectionAttemptsFilter {
  fn on_stream_complete(&self, envoy_filter: &mut EHF) {
    assert!(!envoy_filter
      .get_upstream_remote_address()
      .unwrap()
      .as_slice()
      .is_empty());
    assert_eq!(envoy_filter.get_upstream_hosts_attempted().len(), 1);
    assert_eq!(
      envoy_filter.get_upstream_connection_ids_attempted().len(),
      1
    );
    envoy_filter
      .increment_counter(self.observed_total, 1)
      .unwrap();
  }
}

// Terminal filter that creates a response without an upstream.
// This filter demonstrates a bidirectional stream with trailers - response processing
// can happen in filter callbacks or scheduled events. We test scheduled events here
// since it will be more common for terminal filters.
//
// The terminal filter test configures the connection buffer to 1024 bytes. We test
// watermark events by writing 8 1024 byte chunks, once immediately and the remaining
// in response to low watermark events.
//
// Request flow:
//   - Client sends headers
//   - Filter returns headers and body
//   - Client sends body
//   - Filter returns large body chunks triggering watermark events
//   - Client closes request
//   - Filter returns body and trailers
struct StreamingTerminalFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for StreamingTerminalFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(StreamingTerminalHttpFilter {
      request_closed: Cell::new(false),
      above_watermark_count: Cell::new(0),
      below_watermark_count: Cell::new(0),
      large_response_bytes_sent: Cell::new(0),
    })
  }
}

const EVENT_ID_START_RESPONSE: u64 = 1;
const EVENT_ID_READ_REQUEST: u64 = 2;

struct StreamingTerminalHttpFilter {
  request_closed: Cell<bool>,
  above_watermark_count: Cell<usize>,
  below_watermark_count: Cell<usize>,
  large_response_bytes_sent: Cell<usize>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for StreamingTerminalHttpFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    envoy_filter.new_scheduler().commit(EVENT_ID_START_RESPONSE);
    envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }

  fn on_request_body(
    &self,
    envoy_filter: &mut EHF,
    end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_body_status {
    if end_of_stream {
      self.request_closed.set(true);
    }
    envoy_filter.new_scheduler().commit(EVENT_ID_READ_REQUEST);
    envoy_dynamic_module_type_on_http_filter_request_body_status::StopIterationAndBuffer
  }

  fn on_scheduled(&self, envoy_filter: &mut EHF, event_id: u64) {
    match event_id {
      EVENT_ID_START_RESPONSE => {
        envoy_filter.send_response_headers(
          &[
            (":status", b"200"),
            ("x-filter", b"terminal"),
            ("trailers", b"x-status"),
          ],
          false,
        );
        envoy_filter.send_response_data(b"Who are you?", false);
      },
      EVENT_ID_READ_REQUEST => {
        if !self.request_closed.get() {
          let mut body = Vec::new();
          // The event is scheduled asynchronously and this will be called out of
          // on_request_body. So, we get the buffered body here.
          if let Some(buffers) = envoy_filter.get_buffered_request_body() {
            for buffer in buffers {
              body.extend_from_slice(buffer.as_slice());
            }
          }
          envoy_filter.drain_buffered_request_body(body.len());
          self.send_large_response_chunk(envoy_filter);
        } else {
          envoy_filter.send_response_data(b"Thanks!", false);
          envoy_filter.send_response_trailers(&[
            ("x-status", b"finished"),
            (
              "x-above-watermark-count",
              self.above_watermark_count.get().to_string().as_bytes(),
            ),
            (
              "x-below-watermark-count",
              self.below_watermark_count.get().to_string().as_bytes(),
            ),
          ]);
        }
      },
      _ => unreachable!(),
    }
  }

  fn on_downstream_above_write_buffer_high_watermark(&self, _envoy_filter: &mut EHF) {
    self
      .above_watermark_count
      .set(self.above_watermark_count.get() + 1);
  }

  fn on_downstream_below_write_buffer_low_watermark(&self, envoy_filter: &mut EHF) {
    self
      .below_watermark_count
      .set(self.below_watermark_count.get() + 1);
    if self.above_watermark_count.get() == self.below_watermark_count.get() {
      // Watermark levels are balanced, we can send more data.
      self.send_large_response_chunk(envoy_filter);
    }
  }
}

impl StreamingTerminalHttpFilter {
  fn send_large_response_chunk<EHF: EnvoyHttpFilter>(&self, envoy_filter: &mut EHF) {
    if self.large_response_bytes_sent.get() >= 8 * 1024 {
      return;
    }
    let chunk_size = 1024;
    let chunk = vec![b'a'; chunk_size];
    envoy_filter.send_response_data(&chunk, false);
    self
      .large_response_bytes_sent
      .set(self.large_response_bytes_sent.get() + chunk_size);
  }
}

// =============================================================================
// Streaming Response Reentry Test Filter
// =============================================================================

// Produces a response inline with the streaming-response ABI, then stamps a marker header from
// on_response_headers. Without the fix the streaming response re-enters this hook, so the marker
// leaks onto the module's own response. With the fix the hook is suppressed and the marker is
// absent.
struct StreamingResponseReentryFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for StreamingResponseReentryFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(StreamingResponseReentryHttpFilter {})
  }
}

struct StreamingResponseReentryHttpFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for StreamingResponseReentryHttpFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    envoy_filter.send_response_headers(&[(":status", b"200"), ("x-produced", b"yes")], true);
    envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  }

  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_response_headers_status {
    envoy_filter.set_response_header("x-reentered", b"yes");
    envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }
}

// =============================================================================
// Reentrant on_stream_complete Test Filter
// =============================================================================

// Completes its response with end-of-stream from on_scheduled. Completing with eos drives
// FilterManager::onStreamComplete inline (before the scheduled callback returns), which
// synchronously re-enters the same CatchUnwind-wrapped filter's on_stream_complete. If the filter
// isn't kept alive across the re-entry, on_stream_complete is skipped and the counter isn't
// incremented.
struct ReentrantStreamCompleteFilterConfig {
  stream_complete_total: EnvoyCounterId,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for ReentrantStreamCompleteFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    // The bug under test only manifests through the CatchUnwind panic guard, so the filter must be
    // wrapped here rather than returned bare.
    Box::new(CatchUnwind::new(ReentrantStreamCompleteFilter {
      stream_complete_total: self.stream_complete_total,
    }))
  }
}

struct ReentrantStreamCompleteFilter {
  stream_complete_total: EnvoyCounterId,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for ReentrantStreamCompleteFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    // Defer the response so it is completed from inside a callback rather than inline here.
    // commit() posts to the worker dispatcher even when called from the worker thread.
    let scheduler = envoy_filter.new_scheduler();
    scheduler.commit(1);
    envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  }

  fn on_scheduled(&self, envoy_filter: &mut EHF, _event_id: u64) {
    // Completing the response with eos re-enters on_stream_complete before this returns. Use the
    // streaming response ABI (headers then eos data) rather than a local reply so the only re-entry
    // is into on_stream_complete (the encode hooks are gated by sent_local_reply_).
    envoy_filter.send_response_headers(&[(":status", b"200"), ("x-done", b"yes")], false);
    envoy_filter.send_response_data(b"body", true);
  }

  fn on_stream_complete(&self, envoy_filter: &mut EHF) {
    envoy_filter
      .increment_counter(self.stream_complete_total, 1)
      .unwrap();
  }
}

struct StreamTimingFilterConfig {
  timing_observed_total: EnvoyCounterId,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for StreamTimingFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(StreamTimingFilter {
      timing_observed_total: self.timing_observed_total,
    })
  }
}

struct StreamTimingFilter {
  timing_observed_total: EnvoyCounterId,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for StreamTimingFilter {
  fn on_stream_complete(&self, envoy_filter: &mut EHF) {
    let timing = envoy_filter.get_timing_info();
    assert!(timing.start_time_unix_ns.unwrap() > 0);
    assert!(timing.downstream_connection_begin_ns.is_some());
    assert_eq!(timing.downstream_handshake_start_ns, None);
    assert_eq!(timing.downstream_handshake_complete_ns, None);
    assert!(timing.last_downstream_header_rx_byte_received_ns.unwrap() >= 0);
    assert!(
      timing.last_downstream_rx_byte_received_ns.unwrap()
        >= timing.last_downstream_header_rx_byte_received_ns.unwrap()
    );
    assert!(timing.upstream_connect_start_ns.unwrap() >= 0);
    assert!(
      timing.upstream_connect_complete_ns.unwrap() >= timing.upstream_connect_start_ns.unwrap()
    );
    assert_eq!(timing.upstream_handshake_complete_ns, None);
    assert!(timing.first_upstream_tx_byte_sent_ns.unwrap() >= 0);
    assert!(
      timing.last_upstream_tx_byte_sent_ns.unwrap()
        >= timing.first_upstream_tx_byte_sent_ns.unwrap()
    );
    assert!(timing.first_upstream_rx_byte_received_ns.unwrap() >= 0);
    assert!(
      timing.first_upstream_rx_body_byte_received_ns.unwrap()
        >= timing.first_upstream_rx_byte_received_ns.unwrap()
    );
    assert!(
      timing.last_upstream_rx_byte_received_ns.unwrap()
        >= timing.first_upstream_rx_body_byte_received_ns.unwrap()
    );
    assert!(timing.first_downstream_tx_byte_sent_ns.unwrap() >= 0);
    assert!(
      timing.last_downstream_tx_byte_sent_ns.unwrap()
        >= timing.first_downstream_tx_byte_sent_ns.unwrap()
    );
    assert_eq!(timing.last_downstream_ack_received_ns, None);
    assert!(timing.request_complete_duration_ns.unwrap() >= 0);
    assert_eq!(timing.downstream_connection_end_ns, None);
    envoy_filter
      .increment_counter(self.timing_observed_total, 1)
      .unwrap();
  }
}

// =============================================================================
// Buffer Limit Test Filter
// =============================================================================

// Non-terminal filter that tests buffer limit and watermark callbacks.
// This filter demonstrates:
// - Getting and setting buffer limits via get_buffer_limit() and set_buffer_limit()
// - Receiving downstream watermark events (automatically registered for all filters)
//
// The filter returns the buffer limit in a response header and tracks watermark events.
struct BufferLimitFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for BufferLimitFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(BufferLimitFilter {
      initial_buffer_limit: Cell::new(0),
      above_watermark_count: Cell::new(0),
      below_watermark_count: Cell::new(0),
    })
  }
}

struct BufferLimitFilter {
  initial_buffer_limit: Cell<u64>,
  above_watermark_count: Cell<usize>,
  below_watermark_count: Cell<usize>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for BufferLimitFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    // Get the initial buffer limit.
    self
      .initial_buffer_limit
      .set(envoy_filter.get_buffer_limit());

    // Increase the buffer limit if it's below our desired value.
    let desired_limit: u64 = 65536;
    if self.initial_buffer_limit.get() < desired_limit {
      envoy_filter.set_buffer_limit(desired_limit);
    }

    envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }

  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_response_headers_status {
    // Add headers with buffer limit and watermark info.
    envoy_filter.add_response_header(
      "x-initial-buffer-limit",
      self.initial_buffer_limit.get().to_string().as_bytes(),
    );
    let current_limit = envoy_filter.get_buffer_limit();
    envoy_filter.add_response_header(
      "x-current-buffer-limit",
      current_limit.to_string().as_bytes(),
    );
    envoy_filter.add_response_header(
      "x-above-watermark-count",
      self.above_watermark_count.get().to_string().as_bytes(),
    );
    envoy_filter.add_response_header(
      "x-below-watermark-count",
      self.below_watermark_count.get().to_string().as_bytes(),
    );

    envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }

  fn on_downstream_above_write_buffer_high_watermark(&self, _envoy_filter: &mut EHF) {
    self
      .above_watermark_count
      .set(self.above_watermark_count.get() + 1);
  }

  fn on_downstream_below_write_buffer_low_watermark(&self, _envoy_filter: &mut EHF) {
    self
      .below_watermark_count
      .set(self.below_watermark_count.get() + 1);
  }
}

// =============================================================================
// HTTP Stream Callouts Tests
// =============================================================================

// Basic HTTP Stream Test. A simple GET request with streaming response.
struct HttpStreamBasicConfig {
  cluster_name: String,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for HttpStreamBasicConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(HttpStreamBasicFilter {
      cluster_name: self.cluster_name.clone(),
      stream_handle: Cell::new(0),
      received_headers: Cell::new(false),
      received_data: Cell::new(false),
      stream_completed: Cell::new(false),
    })
  }
}

struct HttpStreamBasicFilter {
  cluster_name: String,
  stream_handle: Cell<u64>,
  received_headers: Cell<bool>,
  received_data: Cell<bool>,
  stream_completed: Cell<bool>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for HttpStreamBasicFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    let (result, handle) = envoy_filter.start_http_stream(
      &self.cluster_name,
      &[
        (":path", b"/"),
        (":method", b"GET"),
        ("host", b"example.com"),
      ],
      None,
      true, // end_stream = true.
      5000,
    );

    if result != envoy_dynamic_module_type_http_callout_init_result::Success {
      envoy_filter.send_response(500, &[("x-error", b"stream_init_failed")], None, None);
      return envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration;
    }

    self.stream_handle.set(handle);

    // For a GET request with no body, we need to end the request stream by sending empty data with
    // end_stream = true.
    let success = unsafe { envoy_filter.send_http_stream_data(handle, b"", true) };
    assert!(success);

    envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  }

  fn on_http_stream_headers(
    &self,
    _envoy_filter: &mut EHF,
    stream_handle: u64,
    response_headers: &[(EnvoyBuffer, EnvoyBuffer)],
    _end_stream: bool,
  ) {
    assert_eq!(stream_handle, self.stream_handle.get());
    self.received_headers.set(true);

    let mut found_status = false;
    for (name, value) in response_headers {
      if name.as_slice() == b":status" {
        assert_eq!(value.as_slice(), b"200");
        found_status = true;
        break;
      }
    }
    assert!(found_status);
  }

  fn on_http_stream_data(
    &self,
    _envoy_filter: &mut EHF,
    stream_handle: u64,
    _response_data: &[EnvoyBuffer],
    _end_stream: bool,
  ) {
    assert_eq!(stream_handle, self.stream_handle.get());
    self.received_data.set(true);
  }

  fn on_http_stream_complete(&self, envoy_filter: &mut EHF, stream_handle: u64) {
    assert_eq!(stream_handle, self.stream_handle.get());
    self.stream_completed.set(true);

    envoy_filter.send_response(
      200,
      &[("x-stream-test", b"basic")],
      Some(b"stream_callout_success"),
      None,
    );
  }
}

impl Drop for HttpStreamBasicFilter {
  fn drop(&mut self) {
    assert!(self.received_headers.get());
    assert!(self.received_data.get());
    assert!(self.stream_completed.get());
  }
}

// Bidirectional HTTP Stream Test. A POST request with streaming request and response.
struct HttpStreamBidirectionalConfig {
  cluster_name: String,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for HttpStreamBidirectionalConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(HttpStreamBidirectionalFilter {
      cluster_name: self.cluster_name.clone(),
      stream_handle: Cell::new(0),
      data_chunks_sent: Cell::new(0),
      trailers_sent: Cell::new(false),
      received_headers: Cell::new(false),
      data_chunks_received: Cell::new(0),
      received_trailers: Cell::new(false),
      stream_completed: Cell::new(false),
    })
  }
}

struct HttpStreamBidirectionalFilter {
  cluster_name: String,
  stream_handle: Cell<u64>,
  data_chunks_sent: Cell<usize>,
  trailers_sent: Cell<bool>,
  received_headers: Cell<bool>,
  data_chunks_received: Cell<usize>,
  received_trailers: Cell<bool>,
  stream_completed: Cell<bool>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for HttpStreamBidirectionalFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    let (result, handle) = envoy_filter.start_http_stream(
      &self.cluster_name,
      &[
        (":path", b"/stream"),
        (":method", b"POST"),
        ("host", b"example.com"),
      ],
      None,
      false, // end_stream = false.
      10000,
    );

    if result != envoy_dynamic_module_type_http_callout_init_result::Success {
      envoy_filter.send_response(500, &[("x-error", b"stream_init_failed")], None, None);
      return envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration;
    }

    self.stream_handle.set(handle);

    // Send data chunks.
    let success = unsafe { envoy_filter.send_http_stream_data(handle, b"chunk1", false) };
    assert!(success);
    self.data_chunks_sent.set(self.data_chunks_sent.get() + 1);

    let success = unsafe { envoy_filter.send_http_stream_data(handle, b"chunk2", false) };
    assert!(success);
    self.data_chunks_sent.set(self.data_chunks_sent.get() + 1);

    // Send trailers.
    let success =
      unsafe { envoy_filter.send_http_stream_trailers(handle, &[("x-request-trailer", b"value")]) };
    assert!(success);
    self.trailers_sent.set(true);

    envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  }

  fn on_http_stream_headers(
    &self,
    _envoy_filter: &mut EHF,
    stream_handle: u64,
    _response_headers: &[(EnvoyBuffer, EnvoyBuffer)],
    _end_stream: bool,
  ) {
    assert_eq!(stream_handle, self.stream_handle.get());
    self.received_headers.set(true);
  }

  fn on_http_stream_data(
    &self,
    _envoy_filter: &mut EHF,
    stream_handle: u64,
    _response_data: &[EnvoyBuffer],
    _end_stream: bool,
  ) {
    assert_eq!(stream_handle, self.stream_handle.get());
    self
      .data_chunks_received
      .set(self.data_chunks_received.get() + 1);
  }

  fn on_http_stream_trailers(
    &self,
    _envoy_filter: &mut EHF,
    stream_handle: u64,
    _response_trailers: &[(EnvoyBuffer, EnvoyBuffer)],
  ) {
    assert_eq!(stream_handle, self.stream_handle.get());
    self.received_trailers.set(true);
  }

  fn on_http_stream_complete(&self, envoy_filter: &mut EHF, stream_handle: u64) {
    assert_eq!(stream_handle, self.stream_handle.get());
    self.stream_completed.set(true);

    envoy_filter.send_response(
      200,
      &[
        ("x-stream-test", b"bidirectional"),
        (
          "x-chunks-sent",
          self.data_chunks_sent.get().to_string().as_bytes(),
        ),
        (
          "x-chunks-received",
          self.data_chunks_received.get().to_string().as_bytes(),
        ),
      ],
      Some(b"bidirectional_success"),
      None,
    );
  }
}

impl Drop for HttpStreamBidirectionalFilter {
  fn drop(&mut self) {
    assert_eq!(self.data_chunks_sent.get(), 2);
    assert!(self.trailers_sent.get());
    assert!(self.received_headers.get());
    assert!(self.data_chunks_received.get() > 0);
    assert!(self.received_trailers.get());
    assert!(self.stream_completed.get());
  }
}

struct UpstreamResetConfig {
  cluster_name: String,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for UpstreamResetConfig {
  fn new_http_filter(&self, _envoy_filter_config: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(UpstreamResetFilter {
      cluster_name: self.cluster_name.clone(),
      stream_handle: Cell::new(0),
    })
  }
}

struct UpstreamResetFilter {
  cluster_name: String,
  stream_handle: Cell<u64>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for UpstreamResetFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    // Start a stream that we expect to be reset by the upstream.
    let (result, handle) = envoy_filter.start_http_stream(
      &self.cluster_name,
      &[
        (":path", b"/reset"),
        (":method", b"GET"),
        ("host", b"example.com"),
      ],
      None,
      true,
      5000,
    );

    if result != envoy_dynamic_module_type_http_callout_init_result::Success {
      envoy_filter.send_response(500, &[("x-error", b"stream_init_failed")], None, None);
      return envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration;
    }

    self.stream_handle.set(handle);
    envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  }

  fn on_http_stream_headers(
    &self,
    _envoy_filter: &mut EHF,
    _stream_handle: u64,
    _headers: &[(EnvoyBuffer, EnvoyBuffer)],
    _end_stream: bool,
  ) {
    // Not expected in this test.
  }

  fn on_http_stream_data(
    &self,
    _envoy_filter: &mut EHF,
    _stream_handle: u64,
    _data: &[EnvoyBuffer],
    _end_stream: bool,
  ) {
    // Not expected in this test.
  }

  fn on_http_stream_trailers(
    &self,
    _envoy_filter: &mut EHF,
    _stream_handle: u64,
    _trailers: &[(EnvoyBuffer, EnvoyBuffer)],
  ) {
    // Not expected in this test.
  }

  fn on_http_stream_complete(&self, _envoy_filter: &mut EHF, _stream_handle: u64) {
    // Not expected in this test (should get reset instead).
  }

  fn on_http_stream_reset(
    &self,
    envoy_filter: &mut EHF,
    stream_handle: u64,
    _reason: envoy_dynamic_module_type_http_stream_reset_reason,
  ) {
    assert_eq!(stream_handle, self.stream_handle.get());
    envoy_filter.send_response(200, &[("x-reset", b"true")], Some(b"upstream_reset"), None);
  }
}

// -----------------------------------------------------------------------------
// ListMetadataCallbacks
// -----------------------------------------------------------------------------

struct ListMetadataCallbacksFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for ListMetadataCallbacksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(ListMetadataCallbacksFilter {})
  }
}

struct ListMetadataCallbacksFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for ListMetadataCallbacksFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    // Build a number list: [10.0, 20.0, 30.0]
    assert!(envoy_filter.add_dynamic_metadata_list_number("ns", "numbers", 10.0));
    assert!(envoy_filter.add_dynamic_metadata_list_number("ns", "numbers", 20.0));
    assert!(envoy_filter.add_dynamic_metadata_list_number("ns", "numbers", 30.0));
    // Build a string list: ["hello", "world"]
    assert!(envoy_filter.add_dynamic_metadata_list_string("ns", "strings", "hello"));
    assert!(envoy_filter.add_dynamic_metadata_list_string("ns", "strings", "world"));
    // Build a bool list: [true, false]
    assert!(envoy_filter.add_dynamic_metadata_list_bool("ns", "bools", true));
    assert!(envoy_filter.add_dynamic_metadata_list_bool("ns", "bools", false));
    envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }

  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_response_headers_status {
    let source = abi::envoy_dynamic_module_type_metadata_source::Dynamic;

    // Verify and expose number list via response headers.
    let num_size = envoy_filter
      .get_metadata_list_size(source, "ns", "numbers")
      .unwrap();
    envoy_filter.set_response_header("x-list-num-size", num_size.to_string().as_bytes());
    for i in 0 .. num_size {
      let val = envoy_filter
        .get_metadata_list_number(source, "ns", "numbers", i)
        .unwrap();
      let header_name = format!("x-list-num-{i}");
      envoy_filter.set_response_header(&header_name, (val as i64).to_string().as_bytes());
    }

    // Verify and expose string list via response headers.
    let str_size = envoy_filter
      .get_metadata_list_size(source, "ns", "strings")
      .unwrap();
    envoy_filter.set_response_header("x-list-str-size", str_size.to_string().as_bytes());
    for i in 0 .. str_size {
      let val = envoy_filter
        .get_metadata_list_string(source, "ns", "strings", i)
        .unwrap();
      let val_bytes = val.as_slice().to_vec();
      let header_name = format!("x-list-str-{i}");
      envoy_filter.set_response_header(&header_name, &val_bytes);
    }

    // Verify and expose bool list via response headers.
    let bool_size = envoy_filter
      .get_metadata_list_size(source, "ns", "bools")
      .unwrap();
    envoy_filter.set_response_header("x-list-bool-size", bool_size.to_string().as_bytes());
    for i in 0 .. bool_size {
      let val = envoy_filter
        .get_metadata_list_bool(source, "ns", "bools", i)
        .unwrap();
      let header_name = format!("x-list-bool-{i}");
      envoy_filter.set_response_header(&header_name, val.to_string().as_bytes());
    }

    envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }
}

/// Subscribes to a generic secret at config load and exposes the value on the response, both as
/// read per-stream and as read from the config context during initialization.
struct GenericSecretCallbacksFilterConfig {
  secret: EnvoyGenericSecretId,
  value_at_config: Vec<u8>,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for GenericSecretCallbacksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(GenericSecretCallbacksFilter {
      secret: self.secret,
      value_at_config: self.value_at_config.clone(),
    })
  }
}

struct GenericSecretCallbacksFilter {
  secret: EnvoyGenericSecretId,
  value_at_config: Vec<u8>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for GenericSecretCallbacksFilter {
  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_response_headers_status {
    let value = envoy_filter
      .get_generic_secret(self.secret)
      .expect("failed to read the secret")
      .as_slice()
      .to_vec();
    envoy_filter.set_response_header("x-secret-value", &value);
    envoy_filter.set_response_header("x-secret-value-at-config", &self.value_at_config);

    // An ID that was never returned by a subscription is not readable.
    assert!(envoy_filter
      .get_generic_secret(EnvoyGenericSecretId(12345))
      .is_none());

    envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }
}

/// Reads every runtime type at config creation and echoes the values back as response headers, so
/// the integration test can confirm both the configured-value and the fall-back-to-default paths.
struct RuntimeValuesFilterConfig {
  bool_value: bool,
  int_value: u64,
  number_value: f64,
  missing_bool: bool,
  missing_int: u64,
  missing_number: f64,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for RuntimeValuesFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(RuntimeValuesFilter {
      bool_value: self.bool_value,
      int_value: self.int_value,
      number_value: self.number_value,
      missing_bool: self.missing_bool,
      missing_int: self.missing_int,
      missing_number: self.missing_number,
    })
  }
}

struct RuntimeValuesFilter {
  bool_value: bool,
  int_value: u64,
  number_value: f64,
  missing_bool: bool,
  missing_int: u64,
  missing_number: f64,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for RuntimeValuesFilter {
  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_response_headers_status {
    let bool_value = self.bool_value.to_string();
    envoy_filter.set_response_header("x-runtime-bool", bool_value.as_bytes());
    let int_value = self.int_value.to_string();
    envoy_filter.set_response_header("x-runtime-int", int_value.as_bytes());
    let number_value = self.number_value.to_string();
    envoy_filter.set_response_header("x-runtime-number", number_value.as_bytes());
    let missing_bool = self.missing_bool.to_string();
    envoy_filter.set_response_header("x-runtime-missing-bool", missing_bool.as_bytes());
    let missing_int = self.missing_int.to_string();
    envoy_filter.set_response_header("x-runtime-missing-int", missing_int.as_bytes());
    let missing_number = self.missing_number.to_string();
    envoy_filter.set_response_header("x-runtime-missing-number", missing_number.as_bytes());
    envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }
}
