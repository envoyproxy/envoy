use envoy_proxy_dynamic_modules_rust_sdk::*;
use std::cell::RefCell;

#[cfg(test)]
#[path = "./http_test.rs"]
mod http_test;

declare_init_functions!(init, new_http_filter_config_fn);

/// This implements the [`envoy_proxy_dynamic_modules_rust_sdk::ProgramInitFunction`] signature.
fn init() -> bool {
  true
}

/// This implements the [`envoy_proxy_dynamic_modules_rust_sdk::NewHttpFilterConfigFunction`]
/// signature.
fn new_http_filter_config_fn<EC: EnvoyHttpFilterConfig, EHF: EnvoyHttpFilter>(
  envoy_filter_config: &mut EC,
  name: &str,
  _config: &[u8],
) -> Option<Box<dyn HttpFilterConfig<EHF>>> {
  match name {
    "downstream_direct_remote_address" => {
      Some(Box::new(DownstreamDirectRemoteAddressFilterConfig {}))
    },
    "stats_callbacks" => Some(Box::new(StatsCallbacksFilterConfig {
      streams_total: envoy_filter_config
        .define_counter("streams_total")
        .expect("failed to define counter"),
      concurrent_streams: envoy_filter_config
        .define_gauge("concurrent_streams")
        .expect("failed to define gauge"),
      ones: envoy_filter_config
        .define_histogram("ones")
        .expect("failed to define histogram"),
      magic_number: envoy_filter_config
        .define_gauge("magic_number")
        .expect("failed to define gauge"),
      test_counter_vec: envoy_filter_config
        .define_counter_vec("test_counter_vec", &["test_label"])
        .expect("failed to define counter vec"),
      test_gauge_vec: envoy_filter_config
        .define_gauge_vec("test_gauge_vec", &["test_label"])
        .expect("failed to define gauge vec"),
      test_histogram_vec: envoy_filter_config
        .define_histogram_vec("test_histogram_vec", &["test_label"])
        .expect("failed to define histogram vec"),
    })),
    "generic_secret_callbacks" => {
      // A secret that is not configured anywhere cannot be subscribed to.
      assert!(envoy_filter_config
        .subscribe_generic_secret("not_configured", None)
        .is_none());
      // Neither can one whose config source is not a valid ConfigSource.
      assert!(envoy_filter_config
        .subscribe_generic_secret("static_secret", Some("{not json"))
        .is_none());

      let static_secret = envoy_filter_config
        .subscribe_generic_secret("static_secret", None)
        .expect("failed to subscribe to the static secret");
      // The value is readable from the config context as well as per-stream.
      assert_eq!(
        envoy_filter_config
          .get_generic_secret(static_secret)
          .expect("failed to read the static secret")
          .as_slice(),
        b"static_value"
      );

      let dynamic_secret = envoy_filter_config
        .subscribe_generic_secret(
          "dynamic_secret",
          Some(
            r#"{"api_config_source":{"api_type":"GRPC","transport_api_version":"V3",
              "grpc_services":[{"envoy_grpc":{"cluster_name":"sds_cluster"}}]}}"#,
          ),
        )
        .expect("failed to subscribe to the dynamic secret");
      Some(Box::new(GenericSecretCallbacksFilterConfig {
        static_secret,
        dynamic_secret,
      }))
    },
    "header_callbacks" => Some(Box::new(HeaderCallbacksFilterConfig {})),
    "local_reply_callbacks" => Some(Box::new(LocalReplyCallbacksFilterConfig {})),
    "reset_stream" => Some(Box::new(ResetStreamFilterConfig {})),
    "send_go_away_and_close" => Some(Box::new(SendGoAwayAndCloseFilterConfig {})),
    "recreate_stream" => Some(Box::new(RecreateStreamFilterConfig {})),
    "destroy_logging" => Some(Box::new(DestroyLoggingFilterConfig {})),
    "socket_option_callbacks" => Some(Box::new(SocketOptionCallbacksFilterConfig {})),
    "span_callbacks" => Some(Box::new(SpanCallbacksFilterConfig {})),
    "span_across_callbacks" => Some(Box::new(SpanAcrossCallbacksFilterConfig {})),
    "cluster_callbacks" => Some(Box::new(ClusterCallbacksFilterConfig {})),
    "send_response" => Some(Box::new(SendResponseFilterConfig {})),
    "dynamic_metadata_callbacks" => Some(Box::new(DynamicMetadataCallbacksFilterConfig {})),
    "nested_metadata_callbacks" => Some(Box::new(NestedMetadataCallbacksFilterConfig {})),
    "filter_state_callbacks" => Some(Box::new(FilterStateCallbacksFilterConfig {})),
    "body_callbacks" => Some(Box::new(BodyCallbacksFilterConfig {})),
    "response_flags_callbacks" => Some(Box::new(ResponseFlagsCallbacksFilterConfig {})),
    "config_init_failure" => None,
    "config_rejection_message" => {
      envoy_filter_config.set_rejection_message("rejected by the module");
      None
    },
    "config_empty_rejection_message" => {
      envoy_filter_config.set_rejection_message("");
      None
    },
    "config_rejection_message_accepted" => {
      envoy_filter_config.set_rejection_message("not used");
      Some(Box::new(HeaderCallbacksFilterConfig {}))
    },
    _ => panic!("Unknown filter name: {name}"),
  }
}

struct DownstreamDirectRemoteAddressFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for DownstreamDirectRemoteAddressFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(DownstreamDirectRemoteAddressFilter {})
  }
}

struct DownstreamDirectRemoteAddressFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for DownstreamDirectRemoteAddressFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    let address = envoy_filter
      .get_downstream_direct_remote_address()
      .map(|address| address.as_slice().to_vec());
    envoy_filter.set_request_header(
      "x-downstream-peer",
      address.as_deref().unwrap_or(b"unavailable"),
    );
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }
}

/// An HTTP filter configuration that implements
/// [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilterConfig`] to test the stats
/// related callbacks.
struct StatsCallbacksFilterConfig {
  streams_total: EnvoyCounterId,
  concurrent_streams: EnvoyGaugeId,
  magic_number: EnvoyGaugeId,
  // It's full of 1s.
  ones: EnvoyHistogramId,
  test_counter_vec: EnvoyCounterVecId,
  test_gauge_vec: EnvoyGaugeVecId,
  test_histogram_vec: EnvoyHistogramVecId,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for StatsCallbacksFilterConfig {
  fn new_http_filter(&self, envoy_filter: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    envoy_filter
      .increment_counter(self.streams_total, 1)
      .expect("failed to increment counter");
    envoy_filter
      .increase_gauge(self.concurrent_streams, 1)
      .expect("failed to increase gauge");
    envoy_filter
      .set_gauge(self.magic_number, 42)
      .expect("failed to set gauge");
    envoy_filter
      .increment_counter_vec(self.test_counter_vec, &["increment"], 1)
      .expect("failed to increment counter vec");
    envoy_filter
      .increase_gauge_vec(self.test_gauge_vec, &["increase"], 1)
      .expect("failed to increase gauge vec");
    envoy_filter
      .increase_gauge_vec(self.test_gauge_vec, &["decrease"], 10)
      .expect("failed to increase gauge vec");
    envoy_filter
      .decrease_gauge_vec(self.test_gauge_vec, &["decrease"], 8)
      .expect("failed to decrease gauge vec");
    envoy_filter
      .set_gauge_vec(self.test_gauge_vec, &["set"], 9001)
      .expect("failed to set gauge vec");
    envoy_filter
      .record_histogram_value_vec(self.test_histogram_vec, &["record"], 1)
      .expect("failed to record histogram value vec");
    // Copy the stats handles onto the filter so that we can observe stats while
    // handling requests.
    Box::new(StatsCallbacksFilter {
      concurrent_streams: self.concurrent_streams,
      ones: self.ones,
      test_counter_vec: self.test_counter_vec,
      test_gauge_vec: self.test_gauge_vec,
      test_histogram_vec: self.test_histogram_vec,
    })
  }
}

/// An HTTP filter that implements [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilter`].
struct StatsCallbacksFilter {
  concurrent_streams: EnvoyGaugeId,
  ones: EnvoyHistogramId,
  test_counter_vec: EnvoyCounterVecId,
  test_gauge_vec: EnvoyGaugeVecId,
  test_histogram_vec: EnvoyHistogramVecId,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for StatsCallbacksFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    envoy_filter
      .record_histogram_value(self.ones, 1)
      .expect("failed to record histogram value");

    let header = envoy_filter.get_request_header_value("header").unwrap();
    let header = std::str::from_utf8(header.as_slice()).unwrap();
    envoy_filter
      .increment_counter_vec(self.test_counter_vec, &[header], 1)
      .expect("failed to increment counter vec");
    envoy_filter
      .increase_gauge_vec(self.test_gauge_vec, &[header], 1)
      .expect("failed to increase gauge vec");
    envoy_filter
      .record_histogram_value_vec(self.test_histogram_vec, &[header], 1)
      .expect("failed to record histogram value vec");

    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }

  fn on_stream_complete(&self, envoy_filter: &mut EHF) {
    envoy_filter
      .decrease_gauge(self.concurrent_streams, 1)
      .expect("failed to decrease gauge");

    let local_var = "local_var".to_owned();
    envoy_filter
      .increment_counter_vec(self.test_counter_vec, &[&local_var], 1)
      .expect("failed to increment counter vec");
    envoy_filter
      .increase_gauge_vec(self.test_gauge_vec, &[&local_var], 1)
      .expect("failed to increase gauge vec");
    envoy_filter
      .record_histogram_value_vec(self.test_histogram_vec, &[&local_var], 1)
      .expect("failed to record histogram value vec");
  }
}

/// A HTTP filter configuration that implements
/// [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilterConfig`] to test the header/trailer
/// related callbacks.
/// An HTTP filter config that subscribes to generic secrets and exposes their values as request
/// headers so that the test can observe them.
struct GenericSecretCallbacksFilterConfig {
  static_secret: EnvoyGenericSecretId,
  dynamic_secret: EnvoyGenericSecretId,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for GenericSecretCallbacksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(GenericSecretCallbacksFilter {
      static_secret: self.static_secret,
      dynamic_secret: self.dynamic_secret,
    })
  }
}

/// An HTTP filter that implements [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilter`].
struct GenericSecretCallbacksFilter {
  static_secret: EnvoyGenericSecretId,
  dynamic_secret: EnvoyGenericSecretId,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for GenericSecretCallbacksFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    let static_secret = envoy_filter
      .get_generic_secret(self.static_secret)
      .expect("failed to read the static secret")
      .as_slice()
      .to_vec();
    envoy_filter.set_request_header("x-static-secret", &static_secret);

    let dynamic_secret = envoy_filter
      .get_generic_secret(self.dynamic_secret)
      .expect("failed to read the dynamic secret")
      .as_slice()
      .to_vec();
    envoy_filter.set_request_header("x-dynamic-secret", &dynamic_secret);

    // An ID that was never returned by a subscription is not readable.
    assert!(envoy_filter
      .get_generic_secret(EnvoyGenericSecretId(12345))
      .is_none());

    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }
}

struct HeaderCallbacksFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for HeaderCallbacksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(HeaderCallbacksFilter {})
  }
}

/// A HTTP filter that implements [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilter`].
struct HeaderCallbacksFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for HeaderCallbacksFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    envoy_filter.clear_route_cache();
    envoy_filter.clear_route_cluster_cache();
    envoy_filter.drain_connection_upon_completion();

    // Test single getter API.
    let single_value = envoy_filter
      .get_request_header_value("single")
      .expect("header single not found");
    assert_eq!(single_value.as_slice(), b"value");
    let non_exist = envoy_filter.get_request_header_value("non-exist");
    assert!(non_exist.is_none());

    // Test multi getter API.
    let multi_value = envoy_filter.get_request_header_values("multi");
    assert_eq!(multi_value.len(), 2);
    assert_eq!(multi_value[0].as_slice(), b"value1");
    assert_eq!(multi_value[1].as_slice(), b"value2");
    let non_exist = envoy_filter.get_request_header_values("non-exist");
    assert!(non_exist.is_empty());

    // Test setter API.
    envoy_filter.set_request_header("new", b"value");
    let new_value = envoy_filter
      .get_request_header_value("new")
      .expect("header new not found");
    assert_eq!(new_value.as_slice(), b"value");
    envoy_filter.remove_request_header("to-be-deleted");

    // Test add API.
    envoy_filter.add_request_header("multi", b"value3");
    let multi_value = envoy_filter.get_request_header_values("multi");
    assert_eq!(multi_value.len(), 3);
    assert_eq!(multi_value[2].as_slice(), b"value3");

    // Test all getter API.
    let all_headers = envoy_filter.get_request_headers();
    assert_eq!(all_headers.len(), 5);
    assert_eq!(all_headers[0].0.as_slice(), b"single");
    assert_eq!(all_headers[0].1.as_slice(), b"value");
    assert_eq!(all_headers[1].0.as_slice(), b"multi");
    assert_eq!(all_headers[1].1.as_slice(), b"value1");
    assert_eq!(all_headers[2].0.as_slice(), b"multi");
    assert_eq!(all_headers[2].1.as_slice(), b"value2");
    assert_eq!(all_headers[3].0.as_slice(), b"new");
    assert_eq!(all_headers[3].1.as_slice(), b"value");
    assert_eq!(all_headers[4].0.as_slice(), b"multi");
    assert_eq!(all_headers[4].1.as_slice(), b"value3");

    let downstream_port =
      envoy_filter.get_attribute_int(abi::envoy_dynamic_module_type_attribute_id::SourcePort);
    assert_eq!(downstream_port, Some(1234));
    let downstream_addr =
      envoy_filter.get_attribute_string(abi::envoy_dynamic_module_type_attribute_id::SourceAddress);
    assert!(downstream_addr.is_some());
    assert_eq!(
      std::str::from_utf8(downstream_addr.unwrap().as_slice()).unwrap(),
      "1.1.1.1:1234"
    );
    let sni = envoy_filter.get_attribute_string(
      abi::envoy_dynamic_module_type_attribute_id::ConnectionRequestedServerName,
    );
    assert!(sni.is_some());
    assert_eq!(
      std::str::from_utf8(sni.unwrap().as_slice()).unwrap(),
      "example.com"
    );
    let worker_index = envoy_filter.get_worker_index();
    assert_eq!(worker_index, 0);

    // ConnectionMtls is a bool attribute; without TLS it should return None.
    let mtls =
      envoy_filter.get_attribute_bool(abi::envoy_dynamic_module_type_attribute_id::ConnectionMtls);
    assert!(mtls.is_none());

    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }

  fn on_request_body(
    &self,
    _envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_body_status {
    abi::envoy_dynamic_module_type_on_http_filter_request_body_status::Continue
  }

  fn on_request_trailers(
    &self,
    envoy_filter: &mut EHF,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status {
    // Test single getter API.
    let single_value = envoy_filter
      .get_request_trailer_value("single")
      .expect("trailer single not found");
    assert_eq!(single_value.as_slice(), b"value");
    let non_exist = envoy_filter.get_request_trailer_value("non-exist");
    assert!(non_exist.is_none());

    // Test multi getter API.
    let multi_value = envoy_filter.get_request_trailer_values("multi");
    assert_eq!(multi_value.len(), 2);
    assert_eq!(multi_value[0].as_slice(), b"value1");
    assert_eq!(multi_value[1].as_slice(), b"value2");
    let non_exist = envoy_filter.get_request_trailer_values("non-exist");
    assert!(non_exist.is_empty());

    // Test setter API.
    envoy_filter.set_request_trailer("new", b"value");
    let new_value = envoy_filter
      .get_request_trailer_value("new")
      .expect("trailer new not found");
    assert_eq!(&new_value.as_slice(), b"value");
    envoy_filter.remove_request_trailer("to-be-deleted");

    // Test add API.
    envoy_filter.add_request_trailer("multi", b"value3");
    let multi_value = envoy_filter.get_request_trailer_values("multi");
    assert_eq!(multi_value.len(), 3);
    assert_eq!(multi_value[2].as_slice(), b"value3");

    // Test all getter API.
    let all_trailers = envoy_filter.get_request_trailers();
    assert_eq!(all_trailers.len(), 5);
    assert_eq!(all_trailers[0].0.as_slice(), b"single");
    assert_eq!(all_trailers[0].1.as_slice(), b"value");
    assert_eq!(all_trailers[1].0.as_slice(), b"multi");
    assert_eq!(all_trailers[1].1.as_slice(), b"value1");
    assert_eq!(all_trailers[2].0.as_slice(), b"multi");
    assert_eq!(all_trailers[2].1.as_slice(), b"value2");
    assert_eq!(all_trailers[3].0.as_slice(), b"new");
    assert_eq!(all_trailers[3].1.as_slice(), b"value");
    assert_eq!(all_trailers[4].0.as_slice(), b"multi");
    assert_eq!(all_trailers[4].1.as_slice(), b"value3");

    abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status::Continue
  }

  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
    // Test single getter API.
    let single_value = envoy_filter
      .get_response_header_value("single")
      .expect("header single not found");
    assert_eq!(&single_value.as_slice(), b"value");
    let non_exist = envoy_filter.get_response_header_value("non-exist");
    assert!(non_exist.is_none());

    // Test multi getter API.
    let multi_value = envoy_filter.get_response_header_values("multi");
    assert_eq!(multi_value.len(), 2);
    assert_eq!(multi_value[0].as_slice(), b"value1");
    assert_eq!(multi_value[1].as_slice(), b"value2");
    let non_exist = envoy_filter.get_response_header_values("non-exist");
    assert!(non_exist.is_empty());

    // Test setter API.
    envoy_filter.set_response_header("new", b"value");
    let new_value = envoy_filter
      .get_response_header_value("new")
      .expect("header new not found");
    assert_eq!(&new_value.as_slice(), b"value");
    envoy_filter.remove_response_header("to-be-deleted");

    // Test add API.
    envoy_filter.add_response_header("multi", b"value3");
    let multi_value = envoy_filter.get_response_header_values("multi");
    assert_eq!(multi_value.len(), 3);
    assert_eq!(multi_value[2].as_slice(), b"value3");

    // Test all getter API.
    let all_headers = envoy_filter.get_response_headers();
    assert_eq!(all_headers.len(), 5);
    assert_eq!(all_headers[0].0.as_slice(), b"single");
    assert_eq!(all_headers[0].1.as_slice(), b"value");
    assert_eq!(all_headers[1].0.as_slice(), b"multi");
    assert_eq!(all_headers[1].1.as_slice(), b"value1");
    assert_eq!(all_headers[2].0.as_slice(), b"multi");
    assert_eq!(all_headers[2].1.as_slice(), b"value2");
    assert_eq!(all_headers[3].0.as_slice(), b"new");
    assert_eq!(all_headers[3].1.as_slice(), b"value");
    assert_eq!(all_headers[4].0.as_slice(), b"multi");
    assert_eq!(all_headers[4].1.as_slice(), b"value3");

    abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }

  fn on_response_body(
    &self,
    _envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_body_status {
    abi::envoy_dynamic_module_type_on_http_filter_response_body_status::Continue
  }

  fn on_response_trailers(
    &self,
    envoy_filter: &mut EHF,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_trailers_status {
    // Test single getter API.
    let single_value = envoy_filter
      .get_response_trailer_value("single")
      .expect("trailer single not found");
    assert_eq!(single_value.as_slice(), b"value");
    let non_exist = envoy_filter.get_response_trailer_value("non-exist");
    assert!(non_exist.is_none());

    // Test multi getter API.
    let multi_value = envoy_filter.get_response_trailer_values("multi");
    assert_eq!(multi_value.len(), 2);
    assert_eq!(multi_value[0].as_slice(), b"value1");
    assert_eq!(multi_value[1].as_slice(), b"value2");
    let non_exist = envoy_filter.get_response_trailer_values("non-exist");
    assert!(non_exist.is_empty());

    // Test setter API.
    envoy_filter.set_response_trailer("new", b"value");
    let new_value = envoy_filter
      .get_response_trailer_value("new")
      .expect("trailer new not found");
    assert_eq!(&new_value.as_slice(), b"value");
    envoy_filter.remove_response_trailer("to-be-deleted");

    // Test add API.
    envoy_filter.add_response_trailer("multi", b"value3");
    let multi_value = envoy_filter.get_response_trailer_values("multi");
    assert_eq!(multi_value.len(), 3);
    assert_eq!(multi_value[2].as_slice(), b"value3");

    // Test all getter API.
    let all_trailers = envoy_filter.get_response_trailers();
    assert_eq!(all_trailers.len(), 5);
    assert_eq!(all_trailers[0].0.as_slice(), b"single",);
    assert_eq!(all_trailers[0].1.as_slice(), b"value");
    assert_eq!(all_trailers[1].0.as_slice(), b"multi",);
    assert_eq!(all_trailers[1].1.as_slice(), b"value1",);
    assert_eq!(all_trailers[2].0.as_slice(), b"multi");
    assert_eq!(all_trailers[2].1.as_slice(), b"value2");
    assert_eq!(all_trailers[3].0.as_slice(), b"new");
    assert_eq!(all_trailers[3].1.as_slice(), b"value");
    assert_eq!(all_trailers[4].0.as_slice(), b"multi");
    assert_eq!(all_trailers[4].1.as_slice(), b"value3");

    abi::envoy_dynamic_module_type_on_http_filter_response_trailers_status::Continue
  }
}

/// A HTTP filter configuration that implements
/// [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilterConfig`] to test the `send_response()`
/// callback
struct SendResponseFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for SendResponseFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(SendResponseFilter {})
  }
}

/// A no-op HTTP filter that implements [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilter`]
/// as well as the [`Drop`] to test the cleanup of the filter.
struct SendResponseFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for SendResponseFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    envoy_filter.send_response(
      200,
      &[
        ("header1", "value1".as_bytes()),
        ("header2", "value2".as_bytes()),
      ],
      Some(b"Hello, World!"),
      None,
    );
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  }
}

struct LocalReplyCallbacksFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for LocalReplyCallbacksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(LocalReplyCallbacksFilter {})
  }
}

struct LocalReplyCallbacksFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for LocalReplyCallbacksFilter {
  fn on_local_reply(
    &self,
    _envoy_filter: &mut EHF,
    _response_code: u32,
    _details: EnvoyBuffer,
    _reset_imminent: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_local_reply_status {
    abi::envoy_dynamic_module_type_on_http_filter_local_reply_status::ContinueAndResetStream
  }
}

struct ResetStreamFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for ResetStreamFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(ResetStreamFilter {})
  }
}

struct ResetStreamFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for ResetStreamFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    let _unused_reason =
      abi::envoy_dynamic_module_type_http_filter_stream_reset_reason::LocalRefusedStreamReset;
    envoy_filter.reset_stream(
      abi::envoy_dynamic_module_type_http_filter_stream_reset_reason::LocalReset,
      "details",
    );
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }
}

struct SendGoAwayAndCloseFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for SendGoAwayAndCloseFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(SendGoAwayAndCloseFilter {})
  }
}

struct SendGoAwayAndCloseFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for SendGoAwayAndCloseFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    envoy_filter.send_go_away_and_close(true);
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }
}

struct RecreateStreamFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for RecreateStreamFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(RecreateStreamFilter {})
  }
}

struct RecreateStreamFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for RecreateStreamFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    assert!(
      envoy_filter.recreate_stream(Some(&[(":status", b"302"), ("location", b"/recreated"),]))
    );
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }
}

/// A HTTP filter configuration that implements
/// [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilterConfig`] to observe when the in-module filter
/// is destroyed.
struct DestroyLoggingFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for DestroyLoggingFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(DestroyLoggingFilter {})
  }
}

/// A HTTP filter that implements [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilter`] and logs on
/// drop so that the point at which Envoy destroys the in-module filter is observable.
struct DestroyLoggingFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for DestroyLoggingFilter {}

impl Drop for DestroyLoggingFilter {
  fn drop(&mut self) {
    envoy_log_info!("destroy_logging filter dropped");
  }
}

struct SocketOptionCallbacksFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for SocketOptionCallbacksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(SocketOptionCallbacksFilter {})
  }
}

struct SocketOptionCallbacksFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for SocketOptionCallbacksFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    assert!(envoy_filter.set_socket_option_int(
      1,
      2,
      abi::envoy_dynamic_module_type_socket_option_state::Prebind,
      abi::envoy_dynamic_module_type_socket_direction::Upstream,
      123,
    ));
    assert!(envoy_filter.set_socket_option_bytes(
      3,
      4,
      abi::envoy_dynamic_module_type_socket_option_state::Bound,
      abi::envoy_dynamic_module_type_socket_direction::Upstream,
      b"socket-bytes",
    ));
    assert_eq!(
      envoy_filter.get_socket_option_int(
        1,
        2,
        abi::envoy_dynamic_module_type_socket_option_state::Prebind,
        abi::envoy_dynamic_module_type_socket_direction::Upstream,
      ),
      Some(123)
    );
    let bytes = envoy_filter.get_socket_option_bytes(
      3,
      4,
      abi::envoy_dynamic_module_type_socket_option_state::Bound,
      abi::envoy_dynamic_module_type_socket_direction::Upstream,
    );
    assert!(bytes.is_some());
    assert_eq!(bytes.unwrap().as_slice(), b"socket-bytes");
    envoy_filter.set_request_header("x-socket-option-callbacks", b"true");
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }
}

struct SpanCallbacksFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for SpanCallbacksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(SpanCallbacksFilter {})
  }
}

struct SpanCallbacksFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for SpanCallbacksFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    if let Some(span) = envoy_filter.get_active_span() {
      span.set_tag("key", "value");
      span.set_tags(&[
        ("batch.key1", "batch.value1"),
        ("batch.key2", "batch.value2"),
      ]);
      span.set_operation("operation");
      span.log("event");
      span.set_sampled(true);
      span.disable_local_decision();
      let _ = span.get_baggage("key");
      span.set_baggage("key", "value");
      let _ = span.get_trace_id();
      let _ = span.get_span_id();
      let sampled: &[u8] = if span.is_sampled() { b"true" } else { b"false" };
      envoy_filter.set_request_header("x-span-sampled", sampled);
      if let Some(mut child) = span.spawn_child("child") {
        child.set_tag("child-key", "child-value");
        child.finish();
      }
    }
    envoy_filter.set_request_header("x-span-callbacks", b"true");
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }
}

struct SpanAcrossCallbacksFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for SpanAcrossCallbacksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(SpanAcrossCallbacksFilter {
      child_span: RefCell::new(None),
    })
  }
}

/// Spawns a child span in on_request_headers, keeps it, and finishes it in on_request_trailers to
/// show that a span can outlive the event hook that created it.
struct SpanAcrossCallbacksFilter {
  child_span: RefCell<Option<Box<dyn EnvoyChildSpan>>>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for SpanAcrossCallbacksFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    if let Some(span) = envoy_filter.get_active_span() {
      *self.child_span.borrow_mut() = span.spawn_child("child");
    }
    envoy_filter.set_request_header("x-span-stored", b"true");
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }

  fn on_request_trailers(
    &self,
    _envoy_filter: &mut EHF,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status {
    if let Some(mut child) = self.child_span.borrow_mut().take() {
      child.set_tag("child-key", "child-value");
      child.finish();
    }
    abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status::Continue
  }
}

struct ClusterCallbacksFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for ClusterCallbacksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(ClusterCallbacksFilter {})
  }
}

struct ClusterCallbacksFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for ClusterCallbacksFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    let cluster_name = envoy_filter.get_cluster_name();
    assert!(cluster_name.is_some());
    assert_eq!(cluster_name.unwrap().as_slice(), b"fake_cluster");
    let counts = envoy_filter.get_cluster_host_count(0);
    assert!(counts.is_some());
    let counts = counts.unwrap();
    assert_eq!(counts.total, 3);
    assert_eq!(counts.healthy, 2);
    assert_eq!(counts.degraded, 1);
    assert!(envoy_filter.set_upstream_override_host("127.0.0.1:1", false));
    envoy_filter.set_request_header("x-cluster-callbacks", b"true");
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }
}

/// An HTTP filter configuration for testing nested metadata callbacks.
struct NestedMetadataCallbacksFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for NestedMetadataCallbacksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(NestedMetadataCallbacksFilter {})
  }
}

struct NestedMetadataCallbacksFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for NestedMetadataCallbacksFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    use abi::envoy_dynamic_module_type_metadata_source::{Dynamic, Route};
    let ns = "envoy.filters.http.jwt_authn";
    // The returned buffer borrows Envoy's metadata, not the temporary path strings.
    let subject = {
      let payload_key = String::from("claims");
      let claim_key = String::from("sub");
      envoy_filter
        .get_metadata_nested_string(Dynamic, ns, &metadata_path![&payload_key, &claim_key])
        .unwrap()
    };
    assert_eq!(subject.as_slice(), b"user-123");
    assert_eq!(
      envoy_filter
        .get_metadata_nested_string(Route, ns, &metadata_path!["claims", "sub"])
        .unwrap()
        .as_slice(),
      b"route-subject"
    );
    assert_eq!(
      envoy_filter
        .get_metadata_nested_string(Dynamic, ns, &metadata_path!["claims", ""])
        .unwrap()
        .as_slice(),
      b"empty-key"
    );
    // Nine components exercise the SDK's heap-backed path storage.
    assert_eq!(
      envoy_filter
        .get_metadata_nested_string(
          Dynamic,
          ns,
          &metadata_path!["claims", "a", "b", "c", "d", "e", "f", "g", "role.name"]
        )
        .unwrap()
        .as_slice(),
      b"admin"
    );
    assert_eq!(
      envoy_filter.get_metadata_nested_number(Dynamic, ns, &metadata_path!["claims", "exp"]),
      Some(123.0)
    );
    assert_eq!(
      envoy_filter.get_metadata_nested_bool(Dynamic, ns, &metadata_path!["claims", "active"]),
      Some(false)
    );
    assert_eq!(
      envoy_filter.get_metadata_nested_bool(Dynamic, ns, &metadata_path!["claims", "verified"]),
      Some(true)
    );
    let path = &metadata_path!["claims", "values"];
    assert_eq!(
      envoy_filter.get_metadata_nested_list_size(Dynamic, ns, path),
      Some(4)
    );
    assert_eq!(
      envoy_filter
        .get_metadata_nested_string(Dynamic, ns, &metadata_path!["claims", "values", 0])
        .unwrap()
        .as_slice(),
      b"admin"
    );
    assert_eq!(
      envoy_filter.get_metadata_nested_number(Dynamic, ns, &metadata_path!["claims", "values", 1]),
      Some(42.0)
    );
    assert_eq!(
      envoy_filter.get_metadata_nested_bool(Dynamic, ns, &metadata_path!["claims", "values", 2]),
      Some(false)
    );
    assert!(envoy_filter
      .get_metadata_nested_string(Dynamic, ns, &metadata_path!["claims", "values", 1])
      .is_none());
    assert!(envoy_filter
      .get_metadata_nested_number(Dynamic, ns, &metadata_path!["claims", "values", 2])
      .is_none());
    assert!(envoy_filter
      .get_metadata_nested_bool(Dynamic, ns, &metadata_path!["claims", "values", 0])
      .is_none());
    assert_eq!(
      envoy_filter
        .get_metadata_nested_string(
          Dynamic,
          ns,
          &metadata_path!["claims", "values", 3, "items", 0, 0]
        )
        .unwrap()
        .as_slice(),
      b"nested"
    );
    assert!(envoy_filter
      .get_metadata_nested_string(Dynamic, ns, &metadata_path!["claims", "values", usize::MAX])
      .is_none());
    for path in [
      &metadata_path![][..],
      &metadata_path!["claims", "missing"],
      &metadata_path!["claims", "sub", "child"],
    ] {
      assert!(envoy_filter
        .get_metadata_nested_string(Dynamic, ns, path)
        .is_none());
      assert!(envoy_filter
        .get_metadata_nested_number(Dynamic, ns, path)
        .is_none());
      assert!(envoy_filter
        .get_metadata_nested_bool(Dynamic, ns, path)
        .is_none());
      assert!(envoy_filter
        .get_metadata_nested_list_size(Dynamic, ns, path)
        .is_none());
    }
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }
}

/// A HTTP filter configuration that implements
/// [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilterConfig`] to test the dynamic metadata related
/// callbacks.
struct DynamicMetadataCallbacksFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for DynamicMetadataCallbacksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(DynamicMetadataCallbacksFilter {})
  }
}

/// A HTTP filter that implements [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilter`].
struct DynamicMetadataCallbacksFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for DynamicMetadataCallbacksFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    // No namespace.
    let no_namespace = envoy_filter.get_metadata_number(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "no_namespace",
      "key",
    );
    assert!(no_namespace.is_none());
    // Set a number.
    envoy_filter.set_dynamic_metadata_number("ns_req_header", "key", 123f64);
    let ns_req_header = envoy_filter.get_metadata_number(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_req_header",
      "key",
    );
    assert_eq!(ns_req_header, Some(123f64));
    // Try getting a number as string.
    let ns_req_header = envoy_filter.get_metadata_string(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_req_header",
      "key",
    );
    assert!(ns_req_header.is_none());

    // Set multiple string entries in one namespace via the batch setter, plus an empty batch.
    // The resulting metadata is read back and asserted end-to-end by the C++ integration test in
    // filter_test.cc.
    envoy_filter
      .set_dynamic_metadata_string_batch("ns_req_header_batch", &[("k1", "v1"), ("k2", "v2")]);
    envoy_filter.set_dynamic_metadata_string_batch("ns_req_header_batch_empty", &[]);

    // Set a non-UTF-8 byte value, asserted end-to-end by the C++ integration test in
    // filter_test.cc.
    envoy_filter.set_dynamic_metadata_bytes("ns_req_header_bytes", "key", &[0xff, 0x00, 0xfe]);

    // Set a whole namespace from a serialized google.protobuf.Struct { "k": "v" }, asserted
    // end-to-end by the C++ integration test in filter_test.cc. The bytes are hand-encoded because
    // the test module has no protobuf dependency:
    //   0a 08              field 1 (fields), LEN 8
    //     0a 01 6b           entry.key   = "k"
    //     12 03 1a 01 76     entry.value = Value { string_value = "v" }
    envoy_filter.set_dynamic_metadata_struct(
      "ns_req_header_struct",
      &[0x0a, 0x08, 0x0a, 0x01, 0x6b, 0x12, 0x03, 0x1a, 0x01, 0x76],
    );

    // Set a whole typed namespace from a serialized google.protobuf.Any, asserted end-to-end by
    // the C++ integration test in filter_test.cc. The bytes are hand-encoded because the test
    // module has no protobuf dependency:
    //   0a 03 74 2f 78     field 1 (type_url) = "t/x"
    //   12 02 01 02        field 2 (value)    = 0x01 0x02
    envoy_filter.set_dynamic_typed_metadata(
      "ns_req_header_typed",
      &[0x0a, 0x03, 0x74, 0x2f, 0x78, 0x12, 0x02, 0x01, 0x02],
    );
    let (type_url, value) = envoy_filter
      .get_typed_metadata(
        abi::envoy_dynamic_module_type_metadata_source::Dynamic,
        "ns_req_header_typed",
      )
      .unwrap();
    assert_eq!(type_url.as_slice(), b"t/x");
    assert_eq!(value.as_slice(), &[0x01, 0x02]);
    assert!(envoy_filter
      .get_typed_metadata(
        abi::envoy_dynamic_module_type_metadata_source::Dynamic,
        "missing"
      )
      .is_none());

    // Try getting metadata from rotuer cluster and host.
    let metadata = envoy_filter.get_metadata_string(
      abi::envoy_dynamic_module_type_metadata_source::Route,
      "metadata",
      "route_key",
    );
    assert_eq!(metadata.unwrap().as_slice(), b"route");
    let metadata = envoy_filter.get_metadata_string(
      abi::envoy_dynamic_module_type_metadata_source::Cluster,
      "metadata",
      "cluster_key",
    );
    assert_eq!(metadata.unwrap().as_slice(), b"cluster");
    let metadata = envoy_filter.get_metadata_string(
      abi::envoy_dynamic_module_type_metadata_source::Host,
      "metadata",
      "host_key",
    );
    assert_eq!(metadata.unwrap().as_slice(), b"host");

    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }

  fn on_request_body(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_body_status {
    // No namespace.
    let no_namespace = envoy_filter.get_metadata_string(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_req_body",
      "key",
    );
    assert!(no_namespace.is_none());
    // Set a string.
    envoy_filter.set_dynamic_metadata_string("ns_req_body", "key", "value");
    let ns_req_body = envoy_filter.get_metadata_string(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_req_body",
      "key",
    );
    assert!(ns_req_body.is_some());
    assert_eq!(ns_req_body.unwrap().as_slice(), b"value");
    // An empty string value is present.
    envoy_filter.set_dynamic_metadata_string("ns_req_body", "empty_key", "");
    let empty = envoy_filter.get_metadata_string(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_req_body",
      "empty_key",
    );
    assert!(empty.is_some_and(|v| v.as_slice().is_empty()));
    // Try getting a string as number.
    let ns_req_body = envoy_filter.get_metadata_number(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_req_body",
      "key",
    );
    assert!(ns_req_body.is_none());
    abi::envoy_dynamic_module_type_on_http_filter_request_body_status::Continue
  }

  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
    // No namespace.
    let no_namespace = envoy_filter.get_metadata_string(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_res_header",
      "key",
    );
    assert!(no_namespace.is_none());
    // Set a number.
    envoy_filter.set_dynamic_metadata_number("ns_res_header", "key", 123f64);
    let ns_res_header = envoy_filter.get_metadata_number(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_res_header",
      "key",
    );
    assert_eq!(ns_res_header, Some(123f64));
    // Try getting a number as string.
    let ns_res_header = envoy_filter.get_metadata_string(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_res_header",
      "key",
    );
    assert!(ns_res_header.is_none());
    abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }

  fn on_response_body(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_body_status {
    // No namespace.
    let no_namespace = envoy_filter.get_metadata_string(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_res_body",
      "key",
    );
    assert!(no_namespace.is_none());
    // Set a string.
    envoy_filter.set_dynamic_metadata_string("ns_res_body", "key", "value");
    let ns_res_body = envoy_filter.get_metadata_string(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_res_body",
      "key",
    );
    assert!(ns_res_body.is_some());
    // Try getting a string as number.
    let ns_res_body = envoy_filter.get_metadata_number(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_res_body",
      "key",
    );
    assert!(ns_res_body.is_none());

    // Test bool metadata.
    envoy_filter.set_dynamic_metadata_bool("ns_res_body_bool", "bool_key", true);
    let bool_val = envoy_filter.get_metadata_bool(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_res_body_bool",
      "bool_key",
    );
    assert_eq!(bool_val, Some(true));
    // Set false.
    envoy_filter.set_dynamic_metadata_bool("ns_res_body_bool", "bool_key", false);
    let bool_val = envoy_filter.get_metadata_bool(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_res_body_bool",
      "bool_key",
    );
    assert_eq!(bool_val, Some(false));
    // Try getting bool as string (should fail).
    let bool_as_string = envoy_filter.get_metadata_string(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_res_body_bool",
      "bool_key",
    );
    assert!(bool_as_string.is_none());
    // Try getting bool as number (should fail).
    let bool_as_number = envoy_filter.get_metadata_number(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_res_body_bool",
      "bool_key",
    );
    assert!(bool_as_number.is_none());

    // Test get_metadata_keys.
    envoy_filter.set_dynamic_metadata_string("ns_keys_test", "k1", "v1");
    envoy_filter.set_dynamic_metadata_number("ns_keys_test", "k2", 2.0);
    envoy_filter.set_dynamic_metadata_bool("ns_keys_test", "k3", true);
    let keys = envoy_filter.get_metadata_keys(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_keys_test",
    );
    assert!(keys.is_some());
    let keys = keys.unwrap();
    assert_eq!(keys.len(), 3);
    let key_strs: Vec<&str> = keys
      .iter()
      .map(|k| std::str::from_utf8(k.as_slice()).unwrap())
      .collect();
    assert!(key_strs.contains(&"k1"));
    assert!(key_strs.contains(&"k2"));
    assert!(key_strs.contains(&"k3"));

    // Non-existing namespace returns None.
    let no_keys = envoy_filter.get_metadata_keys(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "non_existing_ns",
    );
    assert!(no_keys.is_none());

    // Test get_metadata_namespaces.
    let namespaces =
      envoy_filter.get_metadata_namespaces(abi::envoy_dynamic_module_type_metadata_source::Dynamic);
    assert!(namespaces.is_some());
    let namespaces = namespaces.unwrap();
    assert!(!namespaces.is_empty());
    let ns_strs: Vec<&str> = namespaces
      .iter()
      .map(|ns| std::str::from_utf8(ns.as_slice()).unwrap())
      .collect();
    assert!(ns_strs.contains(&"ns_keys_test"));
    assert!(ns_strs.contains(&"ns_res_body_bool"));

    // Test list metadata: add numbers, strings, and bools to a list.
    assert!(envoy_filter.add_dynamic_metadata_list_number("ns_list", "list_key", 1.0));
    assert!(envoy_filter.add_dynamic_metadata_list_number("ns_list", "list_key", 2.0));
    assert!(envoy_filter.add_dynamic_metadata_list_number("ns_list", "list_key", 3.0));
    let size = envoy_filter.get_metadata_list_size(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_list",
      "list_key",
    );
    assert_eq!(size, Some(3));
    assert_eq!(
      envoy_filter.get_metadata_list_number(
        abi::envoy_dynamic_module_type_metadata_source::Dynamic,
        "ns_list",
        "list_key",
        0,
      ),
      Some(1.0)
    );
    assert_eq!(
      envoy_filter.get_metadata_list_number(
        abi::envoy_dynamic_module_type_metadata_source::Dynamic,
        "ns_list",
        "list_key",
        2,
      ),
      Some(3.0)
    );
    // Out of range index returns None.
    assert!(envoy_filter
      .get_metadata_list_number(
        abi::envoy_dynamic_module_type_metadata_source::Dynamic,
        "ns_list",
        "list_key",
        3,
      )
      .is_none());

    // Test string list.
    assert!(envoy_filter.add_dynamic_metadata_list_string("ns_list", "str_list_key", "hello"));
    assert!(envoy_filter.add_dynamic_metadata_list_string("ns_list", "str_list_key", "world"));
    let str_val = envoy_filter.get_metadata_list_string(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_list",
      "str_list_key",
      0,
    );
    assert!(str_val.is_some());
    assert_eq!(str_val.unwrap().as_slice(), b"hello");
    let str_val = envoy_filter.get_metadata_list_string(
      abi::envoy_dynamic_module_type_metadata_source::Dynamic,
      "ns_list",
      "str_list_key",
      1,
    );
    assert!(str_val.is_some());
    assert_eq!(str_val.unwrap().as_slice(), b"world");

    // Test bool list.
    assert!(envoy_filter.add_dynamic_metadata_list_bool("ns_list", "bool_list_key", true));
    assert!(envoy_filter.add_dynamic_metadata_list_bool("ns_list", "bool_list_key", false));
    assert_eq!(
      envoy_filter.get_metadata_list_bool(
        abi::envoy_dynamic_module_type_metadata_source::Dynamic,
        "ns_list",
        "bool_list_key",
        0,
      ),
      Some(true)
    );
    assert_eq!(
      envoy_filter.get_metadata_list_bool(
        abi::envoy_dynamic_module_type_metadata_source::Dynamic,
        "ns_list",
        "bool_list_key",
        1,
      ),
      Some(false)
    );

    // Adding to an existing non-list key returns false.
    envoy_filter.set_dynamic_metadata_number("ns_list", "not_a_list", 42.0);
    assert!(!envoy_filter.add_dynamic_metadata_list_number("ns_list", "not_a_list", 1.0));

    // Getting list size for a non-list key returns None.
    assert!(envoy_filter
      .get_metadata_list_size(
        abi::envoy_dynamic_module_type_metadata_source::Dynamic,
        "ns_list",
        "not_a_list",
      )
      .is_none());

    abi::envoy_dynamic_module_type_on_http_filter_response_body_status::Continue
  }
}

/// A HTTP filter configuration that implements
/// [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilterConfig`] to test the filter state related
/// callbacks.
struct FilterStateCallbacksFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for FilterStateCallbacksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(FilterStateCallbacksFilter {})
  }
}

/// A HTTP filter that implements [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilter`].
struct FilterStateCallbacksFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for FilterStateCallbacksFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    let typed_before = envoy_filter.get_filter_state_typed(b"envoy.test.http_typed_object_for_sdk");
    assert!(typed_before.is_none());
    let ok =
      envoy_filter.set_filter_state_typed(b"envoy.test.http_typed_object_for_sdk", b"typed_value");
    assert!(ok);
    let result = envoy_filter.get_filter_state_typed(b"envoy.test.http_typed_object_for_sdk");
    assert!(result.is_some());
    assert_eq!(result.unwrap().as_slice(), b"typed_value");
    let key = b"envoy.test.http_typed_object_for_sdk";
    assert_eq!(
      envoy_filter
        .get_filter_state_field_string(key, b"value")
        .unwrap()
        .as_slice(),
      b"typed_value"
    );
    assert_eq!(
      envoy_filter.get_filter_state_field_int(key, b"length"),
      Some(b"typed_value".len() as i64)
    );
    assert!(envoy_filter
      .get_filter_state_field_int(key, b"value")
      .is_none());
    assert!(envoy_filter
      .get_filter_state_field_string(key, b"missing")
      .is_none());
    let ok = envoy_filter.set_filter_state_typed(b"no.such.factory", b"value");
    assert!(!ok);

    assert!(envoy_filter.has_filter_state(b"envoy.test.http_typed_object_for_sdk"));
    assert!(!envoy_filter.has_filter_state(b"nonexistent_key"));

    envoy_filter.set_filter_state_bytes(b"req_header_key", b"req_header_value");
    assert!(envoy_filter.has_filter_state(b"req_header_key"));
    let filter_state = envoy_filter.get_filter_state_bytes(b"req_header_key");
    assert!(filter_state.is_some());
    assert_eq!(filter_state.unwrap().as_slice(), b"req_header_value");
    let ok = envoy_filter.set_filter_state_value(
      b"shared_filter_state_key",
      b"shared_filter_state_value",
      abi::envoy_dynamic_module_type_filter_state_life_span::Connection,
      abi::envoy_dynamic_module_type_filter_state_stream_sharing::SharedWithUpstreamConnection,
    );
    assert!(ok);
    let shared_state = envoy_filter.get_filter_state_bytes(b"shared_filter_state_key");
    assert!(shared_state.is_some());
    assert_eq!(
      shared_state.unwrap().as_slice(),
      b"shared_filter_state_value"
    );
    let filter_state = envoy_filter.get_filter_state_bytes(b"key");
    assert!(filter_state.is_none());
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }

  fn on_request_body(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_body_status {
    envoy_filter.set_filter_state_bytes(b"req_body_key", b"req_body_value");
    let filter_state = envoy_filter.get_filter_state_bytes(b"req_body_key");
    assert!(filter_state.is_some());
    assert_eq!(filter_state.unwrap().as_slice(), b"req_body_value");
    let filter_state = envoy_filter.get_filter_state_bytes(b"key");
    assert!(filter_state.is_none());
    // An empty value is present.
    envoy_filter.set_filter_state_bytes(b"req_body_empty_key", b"");
    let empty = envoy_filter.get_filter_state_bytes(b"req_body_empty_key");
    assert!(empty.is_some_and(|v| v.as_slice().is_empty()));
    abi::envoy_dynamic_module_type_on_http_filter_request_body_status::Continue
  }

  fn on_request_trailers(
    &self,
    envoy_filter: &mut EHF,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status {
    envoy_filter.set_filter_state_bytes(b"req_trailer_key", b"req_trailer_value");
    let filter_state = envoy_filter.get_filter_state_bytes(b"req_trailer_key");
    assert!(filter_state.is_some());
    assert_eq!(filter_state.unwrap().as_slice(), b"req_trailer_value");
    let filter_state = envoy_filter.get_filter_state_bytes(b"key");
    assert!(filter_state.is_none());
    abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status::Continue
  }

  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
    envoy_filter.set_filter_state_bytes(b"res_header_key", b"res_header_value");
    let filter_state = envoy_filter.get_filter_state_bytes(b"res_header_key");
    assert!(filter_state.is_some());
    assert_eq!(filter_state.unwrap().as_slice(), b"res_header_value");
    let filter_state = envoy_filter.get_filter_state_bytes(b"key");
    assert!(filter_state.is_none());
    abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }

  fn on_response_body(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_body_status {
    envoy_filter.set_filter_state_bytes(b"res_body_key", b"res_body_value");
    let filter_state = envoy_filter.get_filter_state_bytes(b"res_body_key");
    assert!(filter_state.is_some());
    assert_eq!(filter_state.unwrap().as_slice(), b"res_body_value");
    let filter_state = envoy_filter.get_filter_state_bytes(b"key");
    assert!(filter_state.is_none());
    abi::envoy_dynamic_module_type_on_http_filter_response_body_status::Continue
  }

  fn on_response_trailers(
    &self,
    envoy_filter: &mut EHF,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_trailers_status {
    envoy_filter.set_filter_state_bytes(b"res_trailer_key", b"res_trailer_value");
    let filter_state = envoy_filter.get_filter_state_bytes(b"res_trailer_key");
    assert!(filter_state.is_some());
    assert_eq!(filter_state.unwrap().as_slice(), b"res_trailer_value");
    let filter_state = envoy_filter.get_filter_state_bytes(b"key");
    assert!(filter_state.is_none());
    abi::envoy_dynamic_module_type_on_http_filter_response_trailers_status::Continue
  }

  fn on_stream_complete(&self, envoy_filter: &mut EHF) {
    envoy_filter.set_filter_state_bytes(b"stream_complete_key", b"stream_complete_value");
    let filter_state = envoy_filter.get_filter_state_bytes(b"stream_complete_key");
    assert!(filter_state.is_some());
    assert_eq!(filter_state.unwrap().as_slice(), b"stream_complete_value");
    let filter_state = envoy_filter.get_filter_state_bytes(b"key");
    assert!(filter_state.is_none());
  }
}

/// A HTTP filter configuration that implements
/// [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilterConfig`]
/// to test the body related callbacks.
struct BodyCallbacksFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for BodyCallbacksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(BodyCallbacksFilter::default())
  }
}

/// A HTTP filter that implements [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilter`].
///
/// This filter tests the body related callbacks.
#[derive(Default)]
struct BodyCallbacksFilter {
  request_body: RefCell<Vec<u8>>,
  response_body: RefCell<Vec<u8>>,
}

#[cfg(test)]
impl BodyCallbacksFilter {
  fn get_final_read_request_body(&self) -> Vec<u8> {
    self.request_body.borrow().clone()
  }
  fn get_final_read_response_body(&self) -> Vec<u8> {
    self.response_body.borrow().clone()
  }
}

/// This demonstrates a custom reader that reads from the request/response body.
///
/// Imlements the [`std::io::Read`].
struct BodyReader<'a> {
  data: Vec<EnvoyMutBuffer<'a>>,
  vec_idx: usize,
  buf_idx: usize,
}

impl<'a> BodyReader<'a> {
  fn new(data: Vec<EnvoyMutBuffer<'a>>) -> Self {
    Self {
      data,
      vec_idx: 0,
      buf_idx: 0,
    }
  }
}

impl std::io::Read for BodyReader<'_> {
  fn read(&mut self, buf: &mut [u8]) -> std::io::Result<usize> {
    if self.vec_idx >= self.data.len() {
      return Ok(0);
    }
    let mut n = 0;
    while n < buf.len() && self.vec_idx < self.data.len() {
      let slice = self.data[self.vec_idx].as_slice();
      let remaining = slice.len() - self.buf_idx;
      let to_copy = std::cmp::min(remaining, buf.len() - n);
      buf[n .. n + to_copy].copy_from_slice(&slice[self.buf_idx .. self.buf_idx + to_copy]);
      n += to_copy;
      self.buf_idx += to_copy;
      if self.buf_idx >= slice.len() {
        self.vec_idx += 1;
        self.buf_idx = 0;
      }
    }
    Ok(n)
  }
}

/// This demonstrates a writer that writes to the request/response body.
///
/// Implements the [`std::io::Write`].
struct BodyWriter<'a, EHF: EnvoyHttpFilter> {
  envoy_filter: &'a mut EHF,
  request: bool,
  received: bool, // true: new received body, false: old buffered body
}

impl<'a, EHF: EnvoyHttpFilter> BodyWriter<'a, EHF> {
  fn new(envoy_filter: &'a mut EHF, request: bool, received: bool) -> Self {
    // Before starting to write, drain the existing buffer content.
    if received {
      let optional_vec = if request {
        envoy_filter.get_received_request_body()
      } else {
        envoy_filter.get_received_response_body()
      };

      if let Some(received_vec) = optional_vec {
        let buffer_bytes = received_vec
          .iter()
          .map(|buf| buf.as_slice().len())
          .sum::<usize>();

        if request {
          assert!(envoy_filter.drain_received_request_body(buffer_bytes));
        } else {
          assert!(envoy_filter.drain_received_response_body(buffer_bytes));
        }
      }
    } else {
      let optional_vec = if request {
        envoy_filter.get_buffered_request_body()
      } else {
        envoy_filter.get_buffered_response_body()
      };

      if let Some(buffered_vec) = optional_vec {
        let buffer_bytes = buffered_vec
          .iter()
          .map(|buf| buf.as_slice().len())
          .sum::<usize>();

        if request {
          assert!(envoy_filter.drain_buffered_request_body(buffer_bytes));
        } else {
          assert!(envoy_filter.drain_buffered_response_body(buffer_bytes));
        }
      }
    }

    Self {
      envoy_filter,
      request,
      received,
    }
  }
}

impl<EHF: EnvoyHttpFilter> std::io::Write for BodyWriter<'_, EHF> {
  fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
    if self.request {
      if self.received {
        if !self.envoy_filter.append_received_request_body(buf) {
          return Err(std::io::Error::other("Buffer is not available"));
        }
      } else if !self.envoy_filter.append_buffered_request_body(buf) {
        return Err(std::io::Error::other("Buffer is not available"));
      }
    } else if self.received {
      if !self.envoy_filter.append_received_response_body(buf) {
        return Err(std::io::Error::other("Buffer is not available"));
      }
    } else if !self.envoy_filter.append_buffered_response_body(buf) {
      return Err(std::io::Error::other("Buffer is not available"));
    }

    Ok(buf.len())
  }

  fn flush(&mut self) -> std::io::Result<()> {
    Ok(())
  }
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for BodyCallbacksFilter {
  fn on_request_body(
    &self,
    envoy_filter: &mut EHF,
    end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_body_status {
    {
      // Test reading new received request body.
      let body = envoy_filter.get_received_request_body();
      if let Some(body) = body {
        let mut reader = BodyReader::new(body);
        let mut buf = vec![0; 1024];
        let n = std::io::Read::read(&mut reader, &mut buf).unwrap();
        self.request_body.borrow_mut().extend_from_slice(&buf[.. n]);
        // Drop the reader and try writing to the writer.
        drop(reader);

        // Test writing to request body.
        let mut writer = BodyWriter::new(envoy_filter, true, true);
        std::io::Write::write(&mut writer, b"foo").unwrap();
        if end_of_stream {
          std::io::Write::write(&mut writer, b"end").unwrap();
        }
      }
    }
    {
      // Test reading old buffered request body.
      let body = envoy_filter.get_buffered_request_body();
      if let Some(body) = body {
        let mut reader = BodyReader::new(body);
        let mut buf = vec![0; 1024];
        let n = std::io::Read::read(&mut reader, &mut buf).unwrap();
        self.request_body.borrow_mut().extend_from_slice(&buf[.. n]);
        // Drop the reader and try writing to the writer.
        drop(reader);

        // Test writing to request body.
        let mut writer = BodyWriter::new(envoy_filter, true, false);
        std::io::Write::write(&mut writer, b"foo").unwrap();
        if end_of_stream {
          std::io::Write::write(&mut writer, b"end").unwrap();
        }
      }
    }

    abi::envoy_dynamic_module_type_on_http_filter_request_body_status::Continue
  }

  fn on_response_body(
    &self,
    envoy_filter: &mut EHF,
    end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_body_status {
    {
      // Test reading new received response body.
      let body = envoy_filter.get_received_response_body();
      if let Some(body) = body {
        let mut reader = BodyReader::new(body);
        let mut buffer = Vec::new();
        std::io::Read::read_to_end(&mut reader, &mut buffer).unwrap();
        self.response_body.borrow_mut().extend_from_slice(&buffer);
        // Drop the reader and try writing to the writer.
        drop(reader);

        // Test writing to response body.
        let mut writer = BodyWriter::new(envoy_filter, false, true);
        std::io::Write::write(&mut writer, b"bar").unwrap();
        if end_of_stream {
          std::io::Write::write(&mut writer, b"end").unwrap();
        }
      }
    }
    {
      // Test reading old buffered response body.
      let body = envoy_filter.get_buffered_response_body();
      if let Some(body) = body {
        let mut reader = BodyReader::new(body);
        let mut buffer = Vec::new();
        std::io::Read::read_to_end(&mut reader, &mut buffer).unwrap();
        self.response_body.borrow_mut().extend_from_slice(&buffer);
        // Drop the reader and try writing to the writer.
        drop(reader);

        // Test writing to response body.
        let mut writer = BodyWriter::new(envoy_filter, false, false);
        std::io::Write::write(&mut writer, b"bar").unwrap();
        if end_of_stream {
          std::io::Write::write(&mut writer, b"end").unwrap();
        }
      }
    }

    abi::envoy_dynamic_module_type_on_http_filter_response_body_status::Continue
  }
}

/// Response flags surfaced as response headers by the `response_flags_callbacks` filter.
struct ResponseFlags {
  failed_local_health_check: bool,
  no_healthy_upstream: bool,
  upstream_request_timeout: bool,
  local_reset: bool,
  upstream_remote_reset: bool,
  upstream_connection_failure: bool,
  upstream_connection_termination: bool,
  upstream_overflow: bool,
  dns_resolution_failed: bool,
}

impl ResponseFlags {
  /// Pairs each flag with the response header key used to surface it when set.
  fn as_headers(&self) -> [(&'static str, bool); 9] {
    [
      (
        "x-response-flag-failed-local-health-check",
        self.failed_local_health_check,
      ),
      (
        "x-response-flag-no-healthy-upstream",
        self.no_healthy_upstream,
      ),
      (
        "x-response-flag-upstream-request-timeout",
        self.upstream_request_timeout,
      ),
      ("x-response-flag-local-reset", self.local_reset),
      (
        "x-response-flag-upstream-remote-reset",
        self.upstream_remote_reset,
      ),
      (
        "x-response-flag-upstream-connection-failure",
        self.upstream_connection_failure,
      ),
      (
        "x-response-flag-upstream-connection-termination",
        self.upstream_connection_termination,
      ),
      ("x-response-flag-upstream-overflow", self.upstream_overflow),
      (
        "x-response-flag-dns-resolution-failed",
        self.dns_resolution_failed,
      ),
    ]
  }
}

/// Reads the `response.flags` bitmask through the attribute API and maps each bit. The bit
/// positions come from the ABI `response_flag` enum so no magic numbers are needed.
fn map_response_flags<EHF: EnvoyHttpFilter>(envoy_filter: &EHF) -> ResponseFlags {
  use abi::envoy_dynamic_module_type_response_flag as Flag;
  let flags = envoy_filter
    .get_attribute_int(abi::envoy_dynamic_module_type_attribute_id::ResponseFlags)
    .map_or(0u64, |v| v as u64);
  let is_set = |flag: Flag| (flags & (1u64 << (flag as u64))) != 0;
  ResponseFlags {
    failed_local_health_check: is_set(Flag::FailedLocalHealthCheck),
    no_healthy_upstream: is_set(Flag::NoHealthyUpstream),
    upstream_request_timeout: is_set(Flag::UpstreamRequestTimeout),
    local_reset: is_set(Flag::LocalReset),
    upstream_remote_reset: is_set(Flag::UpstreamRemoteReset),
    upstream_connection_failure: is_set(Flag::UpstreamConnectionFailure),
    upstream_connection_termination: is_set(Flag::UpstreamConnectionTermination),
    upstream_overflow: is_set(Flag::UpstreamOverflow),
    dns_resolution_failed: is_set(Flag::DnsResolutionFailed),
  }
}

/// A HTTP filter configuration that implements
/// [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilterConfig`] to test reading the response flags
/// via the attribute API and surfacing the set ones as response headers.
struct ResponseFlagsCallbacksFilterConfig {}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for ResponseFlagsCallbacksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(ResponseFlagsCallbacksFilter {})
  }
}

/// A HTTP filter that implements [`envoy_proxy_dynamic_modules_rust_sdk::HttpFilter`].
struct ResponseFlagsCallbacksFilter {}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for ResponseFlagsCallbacksFilter {
  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
    let response_flags = map_response_flags(envoy_filter);
    for (header_key, is_set) in response_flags.as_headers() {
      if is_set {
        envoy_filter.set_response_header(header_key, b"true");
      }
    }
    abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }
}
