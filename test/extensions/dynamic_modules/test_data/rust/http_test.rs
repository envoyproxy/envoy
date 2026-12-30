use super::*;
use envoy_proxy_dynamic_modules_rust_sdk::EnvoyBuffer;

#[test]
fn test_header_callbacks_filter_on_request_headers() {
  let f = HeaderCallbacksFilter {};
  let mut envoy_filter = MockEnvoyHttpFilter::default();

  envoy_filter
    .expect_clear_route_cache()
    .return_const(())
    .once();

  envoy_filter
    .expect_clear_route_cluster_cache()
    .return_const(())
    .once();

  envoy_filter
    .expect_drain_connection_upon_completion()
    .return_const(())
    .once();

  envoy_filter
    .expect_get_request_header_value()
    .withf(|name| name == "single")
    .returning(|_| Some(EnvoyBuffer::new(b"value")))
    .once();

  envoy_filter
    .expect_get_request_header_value()
    .withf(|name| name == "non-exist")
    .returning(|_| None)
    .once();

  envoy_filter
    .expect_get_request_header_values()
    .withf(|name| name == "multi")
    .returning(|_| {
      let value1 = EnvoyBuffer::new(b"value1");
      let value2 = EnvoyBuffer::new(b"value2");
      vec![value1, value2]
    })
    .once();

  envoy_filter
    .expect_get_request_header_values()
    .withf(|name| name == "non-exist")
    .returning(|_| vec![])
    .once();

  envoy_filter
    .expect_set_request_header()
    .withf(|name, value| name == "new" && value == b"value")
    .return_const(true)
    .once();

  envoy_filter
    .expect_get_request_header_value()
    .withf(|name| name == "new")
    .returning(|_| Some(EnvoyBuffer::new(b"value")))
    .once();

  envoy_filter
    .expect_remove_request_header()
    .withf(|name| name == "to-be-deleted")
    .return_const(true)
    .once();

  envoy_filter
    .expect_add_request_header()
    .withf(|name, value| name == "multi" && value == b"value3")
    .return_const(true)
    .once();

  envoy_filter
    .expect_get_request_header_values()
    .withf(|name| name == "multi")
    .returning(|_| {
      let value1 = EnvoyBuffer::new(b"value1");
      let value2 = EnvoyBuffer::new(b"value2");
      let value3 = EnvoyBuffer::new(b"value3");
      vec![value1, value2, value3]
    })
    .once();

  envoy_filter
    .expect_get_request_headers()
    .returning(|| {
      let single = (EnvoyBuffer::new(b"single"), EnvoyBuffer::new(b"value"));
      let multi1 = (EnvoyBuffer::new(b"multi"), EnvoyBuffer::new(b"value1"));
      let multi2 = (EnvoyBuffer::new(b"multi"), EnvoyBuffer::new(b"value2"));
      let new = (EnvoyBuffer::new(b"new"), EnvoyBuffer::new(b"value"));
      let multi3 = (EnvoyBuffer::new(b"multi"), EnvoyBuffer::new(b"value3"));
      vec![single, multi1, multi2, new, multi3]
    })
    .once();

  envoy_filter
    .expect_get_attribute_int()
    .withf(|id| *id == abi::envoy_dynamic_module_type_attribute_id::SourcePort)
    .return_const(1234)
    .once();

  envoy_filter
    .expect_get_attribute_string()
    .withf(|id| *id == abi::envoy_dynamic_module_type_attribute_id::SourceAddress)
    .returning(|_| Some(EnvoyBuffer::new(b"1.1.1.1:1234")))
    .once();

  envoy_filter
    .expect_get_attribute_string()
    .withf(|id| *id == abi::envoy_dynamic_module_type_attribute_id::ConnectionRequestedServerName)
    .returning(|_| Some(EnvoyBuffer::new(b"example.com")))
    .once();

  envoy_filter
    .expect_get_worker_index()
    .return_const(0u32)
    .once();

  envoy_filter
    .expect_get_attribute_bool()
    .withf(|id| *id == abi::envoy_dynamic_module_type_attribute_id::ConnectionMtls)
    .returning(|_| None)
    .once();

  assert_eq!(
    f.on_request_headers(&mut envoy_filter, false),
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  );
}

#[test]
fn test_send_response_filter() {
  let f = SendResponseFilter {};
  let mut envoy_filter = MockEnvoyHttpFilter::default();

  envoy_filter
    .expect_send_response()
    .withf(|status_code, headers, body, details| {
      *status_code == 200
        && *headers
          == vec![
            ("header1", "value1".as_bytes()),
            ("header2", "value2".as_bytes()),
          ]
        && *body == Some(b"Hello, World!")
        && details.is_none()
    })
    .once()
    .return_const(());

  assert_eq!(
    f.on_request_headers(&mut envoy_filter, false),
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  );
}

#[test]
fn test_body_callbacks_filter_on_bodies() {
  let f = BodyCallbacksFilter::default();
  let mut envoy_filter = MockEnvoyHttpFilter::default();

  envoy_filter
    .expect_get_received_request_body()
    .returning(|| {
      static mut BUF: [[u8; 4]; 3] = [*b"nice", *b"nice", *b"nice"];
      Some(vec![
        unsafe { EnvoyMutBuffer::new(&raw mut BUF[0]) },
        unsafe { EnvoyMutBuffer::new(&raw mut BUF[1]) },
        unsafe { EnvoyMutBuffer::new(&raw mut BUF[2]) },
      ])
    })
    .times(2);
  envoy_filter
    .expect_get_buffered_request_body()
    .returning(|| {
      static mut BUF: [[u8; 4]; 3] = [*b"nice", *b"nice", *b"nice"];
      Some(vec![
        unsafe { EnvoyMutBuffer::new(&raw mut BUF[0]) },
        unsafe { EnvoyMutBuffer::new(&raw mut BUF[1]) },
        unsafe { EnvoyMutBuffer::new(&raw mut BUF[2]) },
      ])
    })
    .times(2);

  envoy_filter
    .expect_drain_received_request_body()
    .return_const(true)
    .once();
  envoy_filter
    .expect_drain_buffered_request_body()
    .return_const(true)
    .once();

  envoy_filter
    .expect_append_received_request_body()
    .return_const(true)
    .times(2);
  envoy_filter
    .expect_append_buffered_request_body()
    .return_const(true)
    .times(2);

  f.on_request_body(&mut envoy_filter, true);

  assert_eq!(
    std::str::from_utf8(&f.get_final_read_request_body()).unwrap(),
    "nicenicenicenicenicenice"
  );

  envoy_filter
    .expect_get_received_response_body()
    .returning(|| {
      static mut BUF2: [[u8; 4]; 3] = [*b"cool", *b"cool", *b"cool"];
      Some(vec![
        unsafe { EnvoyMutBuffer::new(&raw mut BUF2[0]) },
        unsafe { EnvoyMutBuffer::new(&raw mut BUF2[1]) },
        unsafe { EnvoyMutBuffer::new(&raw mut BUF2[2]) },
      ])
    })
    .times(2);
  envoy_filter
    .expect_get_buffered_response_body()
    .returning(|| {
      static mut BUF2: [[u8; 4]; 3] = [*b"cool", *b"cool", *b"cool"];
      Some(vec![
        unsafe { EnvoyMutBuffer::new(&raw mut BUF2[0]) },
        unsafe { EnvoyMutBuffer::new(&raw mut BUF2[1]) },
        unsafe { EnvoyMutBuffer::new(&raw mut BUF2[2]) },
      ])
    })
    .times(2);

  envoy_filter
    .expect_drain_received_response_body()
    .return_const(true)
    .once();
  envoy_filter
    .expect_drain_buffered_response_body()
    .return_const(true)
    .once();

  envoy_filter
    .expect_append_received_response_body()
    .return_const(true)
    .times(2);
  envoy_filter
    .expect_append_buffered_response_body()
    .return_const(true)
    .times(2);

  f.on_response_body(&mut envoy_filter, true);

  assert_eq!(
    std::str::from_utf8(&f.get_final_read_response_body()).unwrap(),
    "coolcoolcoolcoolcoolcool"
  );
}

#[test]
fn test_buffer_limit_callbacks() {
  use envoy_proxy_dynamic_modules_rust_sdk::*;

  let mut envoy_filter = MockEnvoyHttpFilter::default();

  // Test get_buffer_limit.
  envoy_filter
    .expect_get_buffer_limit()
    .return_const(1024u64)
    .once();

  assert_eq!(envoy_filter.get_buffer_limit(), 1024);

  // Test set_buffer_limit.
  envoy_filter
    .expect_set_buffer_limit()
    .withf(|limit| *limit == 2048)
    .return_const(())
    .once();

  envoy_filter.set_buffer_limit(2048);
}

#[test]
fn test_dynamic_metadata_callbacks_on_response_body() {
  let f = DynamicMetadataCallbacksFilter {};
  let mut envoy_filter = MockEnvoyHttpFilter::default();

  // on_request_headers expectations (number metadata).
  envoy_filter
    .expect_get_metadata_number()
    .withf(|_, ns, key| ns == "no_namespace" && key == "key")
    .returning(|_, _, _| None)
    .once();
  envoy_filter
    .expect_set_dynamic_metadata_number()
    .withf(|ns, key, val| ns == "ns_req_header" && key == "key" && *val == 123f64)
    .return_const(())
    .once();
  envoy_filter
    .expect_get_metadata_number()
    .withf(|_, ns, key| ns == "ns_req_header" && key == "key")
    .returning(|_, _, _| Some(123f64))
    .once();
  envoy_filter
    .expect_get_metadata_string()
    .withf(|_, ns, key| ns == "ns_req_header" && key == "key")
    .returning(|_, _, _| None)
    .once();
  // String-batch metadata with one populated namespace and one empty no-op batch.
  envoy_filter
    .expect_set_dynamic_metadata_string_batch()
    .withf(|ns, entries| {
      ns == "ns_req_header_batch"
        && entries.len() == 2
        && entries[0] == ("k1", "v1")
        && entries[1] == ("k2", "v2")
    })
    .return_const(())
    .once();
  envoy_filter
    .expect_set_dynamic_metadata_string_batch()
    .withf(|ns, entries| ns == "ns_req_header_batch_empty" && entries.is_empty())
    .return_const(())
    .once();
  envoy_filter
    .expect_set_dynamic_metadata_bytes()
    .withf(|ns, key, value| {
      ns == "ns_req_header_bytes" && key == "key" && value == &[0xff, 0x00, 0xfe]
    })
    .return_const(())
    .once();
  // Whole-namespace metadata from a serialized google.protobuf.Struct.
  envoy_filter
    .expect_set_dynamic_metadata_struct()
    .withf(|ns, bytes| {
      ns == "ns_req_header_struct"
        && bytes == &[0x0a, 0x08, 0x0a, 0x01, 0x6b, 0x12, 0x03, 0x1a, 0x01, 0x76]
    })
    .return_const(())
    .once();
  // Whole-namespace typed metadata from a serialized google.protobuf.Any.
  envoy_filter
    .expect_set_dynamic_typed_metadata()
    .withf(|ns, bytes| {
      ns == "ns_req_header_typed"
        && bytes == &[0x0a, 0x03, 0x74, 0x2f, 0x78, 0x12, 0x02, 0x01, 0x02]
    })
    .return_const(())
    .once();
  envoy_filter
    .expect_get_typed_metadata()
    .withf(|source, ns| {
      *source == abi::envoy_dynamic_module_type_metadata_source::Dynamic
        && ns == "ns_req_header_typed"
    })
    .returning(|_, _| Some((EnvoyBuffer::new(b"t/x"), EnvoyBuffer::new(&[0x01, 0x02]))))
    .once();
  envoy_filter
    .expect_get_typed_metadata()
    .withf(|source, ns| {
      *source == abi::envoy_dynamic_module_type_metadata_source::Dynamic && ns == "missing"
    })
    .returning(|_, _| None)
    .once();
  // Route/Cluster/Host metadata.
  envoy_filter
    .expect_get_metadata_string()
    .withf(|source, ns, key| {
      *source == abi::envoy_dynamic_module_type_metadata_source::Route
        && ns == "metadata"
        && key == "route_key"
    })
    .returning(|_, _, _| Some(EnvoyBuffer::new(b"route")))
    .once();
  envoy_filter
    .expect_get_metadata_string()
    .withf(|source, ns, key| {
      *source == abi::envoy_dynamic_module_type_metadata_source::Cluster
        && ns == "metadata"
        && key == "cluster_key"
    })
    .returning(|_, _, _| Some(EnvoyBuffer::new(b"cluster")))
    .once();
  envoy_filter
    .expect_get_metadata_string()
    .withf(|source, ns, key| {
      *source == abi::envoy_dynamic_module_type_metadata_source::Host
        && ns == "metadata"
        && key == "host_key"
    })
    .returning(|_, _, _| Some(EnvoyBuffer::new(b"host")))
    .once();
  assert_eq!(
    f.on_request_headers(&mut envoy_filter, false),
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  );

  // on_request_body expectations (string metadata).
  envoy_filter
    .expect_get_metadata_string()
    .withf(|_, ns, key| ns == "ns_req_body" && key == "key")
    .returning(|_, _, _| None)
    .once();
  envoy_filter
    .expect_set_dynamic_metadata_string()
    .withf(|ns, key, val| ns == "ns_req_body" && key == "key" && val == "value")
    .return_const(())
    .once();
  envoy_filter
    .expect_get_metadata_string()
    .withf(|_, ns, key| ns == "ns_req_body" && key == "key")
    .returning(|_, _, _| Some(EnvoyBuffer::new(b"value")))
    .once();
  envoy_filter
    .expect_set_dynamic_metadata_string()
    .withf(|ns, key, val| ns == "ns_req_body" && key == "empty_key" && val.is_empty())
    .return_const(())
    .once();
  envoy_filter
    .expect_get_metadata_string()
    .withf(|_, ns, key| ns == "ns_req_body" && key == "empty_key")
    .returning(|_, _, _| Some(EnvoyBuffer::new(b"")))
    .once();
  envoy_filter
    .expect_get_metadata_number()
    .withf(|_, ns, key| ns == "ns_req_body" && key == "key")
    .returning(|_, _, _| None)
    .once();
  assert_eq!(
    f.on_request_body(&mut envoy_filter, false),
    abi::envoy_dynamic_module_type_on_http_filter_request_body_status::Continue
  );

  // on_response_headers expectations (number metadata).
  envoy_filter
    .expect_get_metadata_string()
    .withf(|_, ns, key| ns == "ns_res_header" && key == "key")
    .returning(|_, _, _| None)
    .once();
  envoy_filter
    .expect_set_dynamic_metadata_number()
    .withf(|ns, key, val| ns == "ns_res_header" && key == "key" && *val == 123f64)
    .return_const(())
    .once();
  envoy_filter
    .expect_get_metadata_number()
    .withf(|_, ns, key| ns == "ns_res_header" && key == "key")
    .returning(|_, _, _| Some(123f64))
    .once();
  envoy_filter
    .expect_get_metadata_string()
    .withf(|_, ns, key| ns == "ns_res_header" && key == "key")
    .returning(|_, _, _| None)
    .once();
  assert_eq!(
    f.on_response_headers(&mut envoy_filter, false),
    abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  );

  // on_response_body expectations (string + bool + keys + namespaces).
  envoy_filter
    .expect_get_metadata_string()
    .withf(|_, ns, key| ns == "ns_res_body" && key == "key")
    .returning(|_, _, _| None)
    .once();
  envoy_filter
    .expect_set_dynamic_metadata_string()
    .withf(|ns, key, val| ns == "ns_res_body" && key == "key" && val == "value")
    .return_const(())
    .once();
  envoy_filter
    .expect_get_metadata_string()
    .withf(|_, ns, key| ns == "ns_res_body" && key == "key")
    .returning(|_, _, _| Some(EnvoyBuffer::new(b"value")))
    .once();
  envoy_filter
    .expect_get_metadata_number()
    .withf(|_, ns, key| ns == "ns_res_body" && key == "key")
    .returning(|_, _, _| None)
    .once();

  // Bool metadata expectations.
  envoy_filter
    .expect_set_dynamic_metadata_bool()
    .withf(|ns, key, val| ns == "ns_res_body_bool" && key == "bool_key" && *val == true)
    .return_const(())
    .once();
  envoy_filter
    .expect_get_metadata_bool()
    .withf(|_, ns, key| ns == "ns_res_body_bool" && key == "bool_key")
    .returning(|_, _, _| Some(true))
    .once();
  envoy_filter
    .expect_set_dynamic_metadata_bool()
    .withf(|ns, key, val| ns == "ns_res_body_bool" && key == "bool_key" && *val == false)
    .return_const(())
    .once();
  envoy_filter
    .expect_get_metadata_bool()
    .withf(|_, ns, key| ns == "ns_res_body_bool" && key == "bool_key")
    .returning(|_, _, _| Some(false))
    .once();
  envoy_filter
    .expect_get_metadata_string()
    .withf(|_, ns, key| ns == "ns_res_body_bool" && key == "bool_key")
    .returning(|_, _, _| None)
    .once();
  envoy_filter
    .expect_get_metadata_number()
    .withf(|_, ns, key| ns == "ns_res_body_bool" && key == "bool_key")
    .returning(|_, _, _| None)
    .once();

  // Keys expectations.
  envoy_filter
    .expect_set_dynamic_metadata_string()
    .withf(|ns, key, val| ns == "ns_keys_test" && key == "k1" && val == "v1")
    .return_const(())
    .once();
  envoy_filter
    .expect_set_dynamic_metadata_number()
    .withf(|ns, key, val| ns == "ns_keys_test" && key == "k2" && *val == 2.0)
    .return_const(())
    .once();
  envoy_filter
    .expect_set_dynamic_metadata_bool()
    .withf(|ns, key, val| ns == "ns_keys_test" && key == "k3" && *val == true)
    .return_const(())
    .once();
  envoy_filter
    .expect_get_metadata_keys()
    .withf(|_, ns| ns == "ns_keys_test")
    .returning(|_, _| {
      Some(vec![
        EnvoyBuffer::new(b"k1"),
        EnvoyBuffer::new(b"k2"),
        EnvoyBuffer::new(b"k3"),
      ])
    })
    .once();
  envoy_filter
    .expect_get_metadata_keys()
    .withf(|_, ns| ns == "non_existing_ns")
    .returning(|_, _| None)
    .once();

  // Namespaces expectations.
  envoy_filter
    .expect_get_metadata_namespaces()
    .returning(|_| {
      Some(vec![
        EnvoyBuffer::new(b"ns_keys_test"),
        EnvoyBuffer::new(b"ns_res_body_bool"),
        EnvoyBuffer::new(b"ns_res_body"),
      ])
    })
    .once();

  // List metadata expectations: number list.
  envoy_filter
    .expect_add_dynamic_metadata_list_number()
    .withf(|ns, key, val| ns == "ns_list" && key == "list_key" && *val == 1.0)
    .return_const(true)
    .once();
  envoy_filter
    .expect_add_dynamic_metadata_list_number()
    .withf(|ns, key, val| ns == "ns_list" && key == "list_key" && *val == 2.0)
    .return_const(true)
    .once();
  envoy_filter
    .expect_add_dynamic_metadata_list_number()
    .withf(|ns, key, val| ns == "ns_list" && key == "list_key" && *val == 3.0)
    .return_const(true)
    .once();
  envoy_filter
    .expect_get_metadata_list_size()
    .withf(|_, ns, key| ns == "ns_list" && key == "list_key")
    .returning(|_, _, _| Some(3))
    .once();
  envoy_filter
    .expect_get_metadata_list_number()
    .withf(|_, ns, key, idx| ns == "ns_list" && key == "list_key" && *idx == 0)
    .returning(|_, _, _, _| Some(1.0))
    .once();
  envoy_filter
    .expect_get_metadata_list_number()
    .withf(|_, ns, key, idx| ns == "ns_list" && key == "list_key" && *idx == 2)
    .returning(|_, _, _, _| Some(3.0))
    .once();
  // Out-of-range index.
  envoy_filter
    .expect_get_metadata_list_number()
    .withf(|_, ns, key, idx| ns == "ns_list" && key == "list_key" && *idx == 3)
    .returning(|_, _, _, _| None)
    .once();

  // List metadata expectations: string list.
  envoy_filter
    .expect_add_dynamic_metadata_list_string()
    .withf(|ns, key, val| ns == "ns_list" && key == "str_list_key" && val == "hello")
    .return_const(true)
    .once();
  envoy_filter
    .expect_add_dynamic_metadata_list_string()
    .withf(|ns, key, val| ns == "ns_list" && key == "str_list_key" && val == "world")
    .return_const(true)
    .once();
  envoy_filter
    .expect_get_metadata_list_string()
    .withf(|_, ns, key, idx| ns == "ns_list" && key == "str_list_key" && *idx == 0)
    .returning(|_, _, _, _| Some(EnvoyBuffer::new(b"hello")))
    .once();
  envoy_filter
    .expect_get_metadata_list_string()
    .withf(|_, ns, key, idx| ns == "ns_list" && key == "str_list_key" && *idx == 1)
    .returning(|_, _, _, _| Some(EnvoyBuffer::new(b"world")))
    .once();

  // List metadata expectations: bool list.
  envoy_filter
    .expect_add_dynamic_metadata_list_bool()
    .withf(|ns, key, val| ns == "ns_list" && key == "bool_list_key" && *val == true)
    .return_const(true)
    .once();
  envoy_filter
    .expect_add_dynamic_metadata_list_bool()
    .withf(|ns, key, val| ns == "ns_list" && key == "bool_list_key" && *val == false)
    .return_const(true)
    .once();
  envoy_filter
    .expect_get_metadata_list_bool()
    .withf(|_, ns, key, idx| ns == "ns_list" && key == "bool_list_key" && *idx == 0)
    .returning(|_, _, _, _| Some(true))
    .once();
  envoy_filter
    .expect_get_metadata_list_bool()
    .withf(|_, ns, key, idx| ns == "ns_list" && key == "bool_list_key" && *idx == 1)
    .returning(|_, _, _, _| Some(false))
    .once();

  // Non-list key conflict: set_dynamic_metadata_number then add_dynamic_metadata_list_number fails.
  envoy_filter
    .expect_set_dynamic_metadata_number()
    .withf(|ns, key, val| ns == "ns_list" && key == "not_a_list" && *val == 42.0)
    .return_const(())
    .once();
  envoy_filter
    .expect_add_dynamic_metadata_list_number()
    .withf(|ns, key, val| ns == "ns_list" && key == "not_a_list" && *val == 1.0)
    .return_const(false)
    .once();
  envoy_filter
    .expect_get_metadata_list_size()
    .withf(|_, ns, key| ns == "ns_list" && key == "not_a_list")
    .returning(|_, _, _| None)
    .once();

  assert_eq!(
    f.on_response_body(&mut envoy_filter, false),
    abi::envoy_dynamic_module_type_on_http_filter_response_body_status::Continue
  );
}

#[test]
fn test_response_flags_callbacks_filter() {
  let f = ResponseFlagsCallbacksFilter {};
  let mut envoy_filter = MockEnvoyHttpFilter::default();

  // Craft a bitmask with NoHealthyUpstream (bit 1), UpstreamOverflow (bit 7) and
  // DnsResolutionFailed (bit 26) set. The unset bits must not produce any header.
  envoy_filter
    .expect_get_attribute_int()
    .withf(|id| *id == abi::envoy_dynamic_module_type_attribute_id::ResponseFlags)
    .return_const(Some((1i64 << 1) | (1i64 << 7) | (1i64 << 26)))
    .once();

  // Only the three set flags should be surfaced as response headers.
  envoy_filter
    .expect_set_response_header()
    .withf(|key, value| key == "x-response-flag-no-healthy-upstream" && value == b"true")
    .return_const(true)
    .once();
  envoy_filter
    .expect_set_response_header()
    .withf(|key, value| key == "x-response-flag-upstream-overflow" && value == b"true")
    .return_const(true)
    .once();
  envoy_filter
    .expect_set_response_header()
    .withf(|key, value| key == "x-response-flag-dns-resolution-failed" && value == b"true")
    .return_const(true)
    .once();

  assert_eq!(
    f.on_response_headers(&mut envoy_filter, false),
    abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  );
}

#[test]
fn test_map_response_flags_none_when_unavailable() {
  let mut envoy_filter = MockEnvoyHttpFilter::default();

  // When the attribute is unavailable the getter returns None, which must map to all-false flags.
  envoy_filter
    .expect_get_attribute_int()
    .withf(|id| *id == abi::envoy_dynamic_module_type_attribute_id::ResponseFlags)
    .returning(|_| None)
    .once();

  let flags = map_response_flags(&envoy_filter);
  assert!(flags.as_headers().iter().all(|(_, is_set)| !is_set));
}

static FAKE_SPAN_SET_TAGS_CALLED: std::sync::atomic::AtomicBool =
  std::sync::atomic::AtomicBool::new(false);

struct FakeSpan;

impl envoy_proxy_dynamic_modules_rust_sdk::EnvoySpan for FakeSpan {
  fn set_tag(&self, _key: &str, _value: &str) {}
  fn set_tags(&self, tags: &[(&str, &str)]) {
    assert_eq!(tags.len(), 2);
    assert_eq!(tags[0], ("batch.key1", "batch.value1"));
    assert_eq!(tags[1], ("batch.key2", "batch.value2"));
    FAKE_SPAN_SET_TAGS_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
  }
  fn set_operation(&self, _operation: &str) {}
  fn log(&self, _event: &str) {}
  fn set_sampled(&self, _sampled: bool) {}
  fn disable_local_decision(&self) {}
  fn get_baggage(&self, _key: &str) -> Option<String> {
    None
  }
  fn set_baggage(&self, _key: &str, _value: &str) {}
  fn get_trace_id(&self) -> Option<String> {
    None
  }
  fn get_span_id(&self) -> Option<String> {
    None
  }
  fn is_sampled(&self) -> bool {
    false
  }
  fn spawn_child(
    &self,
    _operation_name: &str,
  ) -> Option<Box<dyn envoy_proxy_dynamic_modules_rust_sdk::EnvoyChildSpan>> {
    None
  }
}

#[test]
fn test_span_callbacks_filter_calls_set_tags() {
  FAKE_SPAN_SET_TAGS_CALLED.store(false, std::sync::atomic::Ordering::SeqCst);

  let f = SpanCallbacksFilter {};
  let mut envoy_filter = MockEnvoyHttpFilter::default();

  envoy_filter.expect_get_active_span().returning(|| {
    Some(Box::new(FakeSpan) as Box<dyn envoy_proxy_dynamic_modules_rust_sdk::EnvoySpan>)
  });

  envoy_filter
    .expect_set_request_header()
    .withf(|name, _| name == "x-span-callbacks")
    .return_const(true)
    .once();
  envoy_filter
    .expect_set_request_header()
    .withf(|name, value| name == "x-span-sampled" && value == b"false")
    .return_const(true)
    .once();

  let status = f.on_request_headers(&mut envoy_filter, false);
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  );
  assert!(FAKE_SPAN_SET_TAGS_CALLED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_filter_state_callbacks_on_request_headers() {
  let f = FilterStateCallbacksFilter {};
  let mut envoy_filter = MockEnvoyHttpFilter::default();

  envoy_filter
    .expect_get_filter_state_typed()
    .withf(|key| key == b"envoy.test.http_typed_object_for_sdk")
    .returning(|_| None)
    .once();
  envoy_filter
    .expect_set_filter_state_typed()
    .withf(|key, _| key == b"envoy.test.http_typed_object_for_sdk")
    .return_const(true)
    .once();
  envoy_filter
    .expect_get_filter_state_typed()
    .withf(|key| key == b"envoy.test.http_typed_object_for_sdk")
    .returning(|_| Some(EnvoyBuffer::new(b"typed_value")))
    .once();
  let typed_key = b"envoy.test.http_typed_object_for_sdk";
  envoy_filter
    .expect_get_filter_state_field_string()
    .withf(move |key, field| key == typed_key && field == b"value")
    .returning(|_, _| Some(EnvoyBuffer::new(b"typed_value")))
    .once();
  envoy_filter
    .expect_get_filter_state_field_int()
    .withf(move |key, field| key == typed_key && field == b"length")
    .return_const(Some(b"typed_value".len() as i64))
    .once();
  envoy_filter
    .expect_get_filter_state_field_int()
    .withf(move |key, field| key == typed_key && field == b"value")
    .return_const(None::<i64>)
    .once();
  envoy_filter
    .expect_get_filter_state_field_string()
    .withf(move |key, field| key == typed_key && field == b"missing")
    .returning(|_, _| None)
    .once();
  envoy_filter
    .expect_set_filter_state_typed()
    .withf(|key, _| key == b"no.such.factory")
    .return_const(false)
    .once();
  envoy_filter
    .expect_has_filter_state()
    .withf(|key| key == b"envoy.test.http_typed_object_for_sdk")
    .return_const(true)
    .once();
  envoy_filter
    .expect_has_filter_state()
    .withf(|key| key == b"nonexistent_key")
    .return_const(false)
    .once();
  envoy_filter
    .expect_set_filter_state_bytes()
    .withf(|key, value| key == b"req_header_key" && value == b"req_header_value")
    .return_const(true)
    .once();
  envoy_filter
    .expect_has_filter_state()
    .withf(|key| key == b"req_header_key")
    .return_const(true)
    .once();
  envoy_filter
    .expect_get_filter_state_bytes()
    .withf(|key| key == b"req_header_key")
    .returning(|_| Some(EnvoyBuffer::new(b"req_header_value")))
    .once();
  envoy_filter
    .expect_set_filter_state_value()
    .withf(|key, value, life_span, stream_sharing| {
      use abi::envoy_dynamic_module_type_filter_state_stream_sharing::SharedWithUpstreamConnection;

      key == b"shared_filter_state_key"
        && value == b"shared_filter_state_value"
        && *life_span == abi::envoy_dynamic_module_type_filter_state_life_span::Connection
        && *stream_sharing == SharedWithUpstreamConnection
    })
    .return_const(true)
    .once();
  envoy_filter
    .expect_get_filter_state_bytes()
    .withf(|key| key == b"shared_filter_state_key")
    .returning(|_| Some(EnvoyBuffer::new(b"shared_filter_state_value")))
    .once();
  envoy_filter
    .expect_get_filter_state_bytes()
    .withf(|key| key == b"key")
    .returning(|_| None)
    .once();

  let status = f.on_request_headers(&mut envoy_filter, false);
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  );
}
