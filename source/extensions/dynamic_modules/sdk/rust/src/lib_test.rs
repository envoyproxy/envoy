#![allow(clippy::unnecessary_cast)]
use crate::*;
use std::num::NonZero;
#[cfg(test)]
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicUsize};

// The tests in this file run in parallel, each on its own thread, so a process-wide static that a
// mock callback reads or writes is shared by every test that reaches that callback. Keep new mock
// state in `thread_local!`. State that a test hands to another thread cannot be per thread: guard
// it with a lock, as STAT_SINK_TEST_LOCK does, or key it by an ID that only one test holds, as
// RESOURCE_MONITOR_SCHEDULER_EVENTS does.

#[test]
fn test_loggers() {
  // Test that the loggers are defined and can be used during the unit tests, i.e., not trying to
  // find the symbol implemented by Envoy.
  envoy_log_trace!("message with an argument: {}", "argument");
  envoy_log_debug!("message with an argument: {}", "argument");
  envoy_log_info!("message with an argument: {}", "argument");
  envoy_log_warn!("message with an argument: {}", "argument");
  envoy_log_error!("message with an argument: {}", "argument");
}

// Mock storage backing the log level callbacks so the unit tests can exercise the SDK wrappers
// without the Envoy host symbols.
static MOCK_LOG_LEVEL: std::sync::Mutex<abi::envoy_dynamic_module_type_log_level> =
  std::sync::Mutex::new(abi::envoy_dynamic_module_type_log_level::Info);

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_get_log_level(
) -> abi::envoy_dynamic_module_type_log_level {
  *MOCK_LOG_LEVEL.lock().unwrap()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_log_enabled(
  level: abi::envoy_dynamic_module_type_log_level,
) -> bool {
  // A level is enabled when it is at or above the currently configured level.
  (*MOCK_LOG_LEVEL.lock().unwrap() as u32) <= (level as u32)
}

#[test]
fn test_log_level_callbacks() {
  use abi::envoy_dynamic_module_type_log_level as Level;

  *MOCK_LOG_LEVEL.lock().unwrap() = Level::Warn;
  assert_eq!(get_log_level(), Level::Warn);
  assert!(!is_log_enabled(Level::Info));
  assert!(is_log_enabled(Level::Warn));
  assert!(is_log_enabled(Level::Error));

  *MOCK_LOG_LEVEL.lock().unwrap() = Level::Trace;
  assert_eq!(get_log_level(), Level::Trace);
  assert!(is_log_enabled(Level::Trace));
}

#[test]
fn test_socket_interface_ready_handle_mock() {
  // The readiness handle is a trait so module authors can unit test their off-thread logic with
  // a mock.
  use crate::socket_interface::EnvoySocketIoReadyHandle;
  let mut mock_handle = socket_interface::MockEnvoySocketIoReadyHandle::new();
  mock_handle.expect_ready().times(1).return_const(());
  mock_handle.ready(socket_interface::SocketIoEvents::READ);
}

// Mock readiness-handle callbacks so the socket interface unit tests can exercise the SDK
// wrappers without the Envoy host symbols. The calls are recorded per handle value so parallel
// tests with distinct handles do not interfere.
pub static MOCK_SOCKET_IO_READY_CALLS: std::sync::Mutex<Vec<(usize, u32)>> =
  std::sync::Mutex::new(Vec::new());
pub static MOCK_SOCKET_IO_READY_DELETES: std::sync::Mutex<Vec<usize>> =
  std::sync::Mutex::new(Vec::new());

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_socket_interface_io_ready(
  handle: abi::envoy_dynamic_module_type_socket_interface_io_ready_handle_module_ptr,
  events: u32,
) {
  MOCK_SOCKET_IO_READY_CALLS
    .lock()
    .unwrap()
    .push((handle as usize, events));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_socket_interface_io_ready_delete(
  handle: abi::envoy_dynamic_module_type_socket_interface_io_ready_handle_module_ptr,
) {
  MOCK_SOCKET_IO_READY_DELETES
    .lock()
    .unwrap()
    .push(handle as usize);
}

thread_local! {
  static MOCK_LOCAL_INFO_NODE_NAME: std::cell::Cell<Option<&'static [u8]>> = const {
    std::cell::Cell::new(None)
  };
  static MOCK_LOCAL_INFO_NODE_CLUSTER_NAME: std::cell::Cell<Option<&'static [u8]>> = const {
    std::cell::Cell::new(None)
  };
}

fn write_local_info_result(
  value: Option<&'static [u8]>,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  unsafe {
    *result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    if let Some(value) = value {
      if !value.is_empty() {
        (*result).ptr = value.as_ptr() as *const _;
        (*result).length = value.len();
      }
    }
  }
  value.is_some()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_get_local_info_node_name(
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  write_local_info_result(MOCK_LOCAL_INFO_NODE_NAME.get(), result)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_get_local_info_node_cluster_name(
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  write_local_info_result(MOCK_LOCAL_INFO_NODE_CLUSTER_NAME.get(), result)
}

#[test]
fn test_local_info_node_name_callback() {
  MOCK_LOCAL_INFO_NODE_NAME.set(None);
  assert_eq!(unsafe { get_local_info_node_name() }, None);
  MOCK_LOCAL_INFO_NODE_NAME.set(Some(b""));
  assert_eq!(unsafe { get_local_info_node_name() }.as_deref(), Some(""));
  MOCK_LOCAL_INFO_NODE_NAME.set(Some(b"node-1"));
  let name = unsafe { get_local_info_node_name() }.unwrap();
  assert_eq!(name, "node-1");
  MOCK_LOCAL_INFO_NODE_NAME.set(Some(b"node\0\xff"));
  assert_eq!(
    unsafe { get_local_info_node_name() }.as_deref(),
    Some("node\0\u{fffd}")
  );
  assert_eq!(name, "node-1");
}

#[test]
fn test_local_info_node_cluster_name_callback() {
  MOCK_LOCAL_INFO_NODE_CLUSTER_NAME.set(None);
  assert_eq!(unsafe { get_local_info_node_cluster_name() }, None);
  MOCK_LOCAL_INFO_NODE_CLUSTER_NAME.set(Some(b""));
  assert_eq!(
    unsafe { get_local_info_node_cluster_name() }.as_deref(),
    Some("")
  );
  MOCK_LOCAL_INFO_NODE_CLUSTER_NAME.set(Some(b"cluster-1"));
  let cluster = unsafe { get_local_info_node_cluster_name() }.unwrap();
  assert_eq!(cluster, "cluster-1");
  MOCK_LOCAL_INFO_NODE_CLUSTER_NAME.set(Some(b"cluster\0\xff"));
  assert_eq!(
    unsafe { get_local_info_node_cluster_name() }.as_deref(),
    Some("cluster\0\u{fffd}")
  );
  assert_eq!(cluster, "cluster-1");
}

// Mock runtime backing the runtime callbacks so the unit tests can exercise the SDK wrappers
// without the Envoy host symbols. Keys absent from the map fall back to the caller's default,
// mirroring the host behavior for an unknown key or an unreachable runtime.
static MOCK_RUNTIME_BOOLS: std::sync::Mutex<Option<std::collections::HashMap<String, bool>>> =
  std::sync::Mutex::new(None);
static MOCK_RUNTIME_INTEGERS: std::sync::Mutex<Option<std::collections::HashMap<String, u64>>> =
  std::sync::Mutex::new(None);
static MOCK_RUNTIME_NUMBERS: std::sync::Mutex<Option<std::collections::HashMap<String, f64>>> =
  std::sync::Mutex::new(None);

// Reconstructs the key the SDK wrapper passed across the ABI boundary, honoring the explicit
// length rather than assuming the buffer is null terminated.
fn module_buffer_to_string(key: abi::envoy_dynamic_module_type_module_buffer) -> String {
  let bytes = unsafe { std::slice::from_raw_parts(key.ptr as *const u8, key.length) };
  String::from_utf8(bytes.to_vec()).unwrap()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_get_runtime_bool(
  key: abi::envoy_dynamic_module_type_module_buffer,
  default_value: bool,
) -> bool {
  MOCK_RUNTIME_BOOLS
    .lock()
    .unwrap()
    .as_ref()
    .and_then(|values| values.get(&module_buffer_to_string(key)).copied())
    .unwrap_or(default_value)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_get_runtime_int(
  key: abi::envoy_dynamic_module_type_module_buffer,
  default_value: u64,
) -> u64 {
  MOCK_RUNTIME_INTEGERS
    .lock()
    .unwrap()
    .as_ref()
    .and_then(|values| values.get(&module_buffer_to_string(key)).copied())
    .unwrap_or(default_value)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_get_runtime_number(
  key: abi::envoy_dynamic_module_type_module_buffer,
  default_value: f64,
) -> f64 {
  MOCK_RUNTIME_NUMBERS
    .lock()
    .unwrap()
    .as_ref()
    .and_then(|values| values.get(&module_buffer_to_string(key)).copied())
    .unwrap_or(default_value)
}

static MOCK_RUNTIME_STRINGS: std::sync::Mutex<Option<std::collections::HashMap<String, String>>> =
  std::sync::Mutex::new(None);
// Keeps the text last handed out alive, as Envoy's buffer is until the end of the hook. A later
// call replaces it, so nothing is leaked.
static MOCK_RUNTIME_STRING_RESULT: std::sync::Mutex<String> = std::sync::Mutex::new(String::new());

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_get_runtime_string(
  key: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  let guard = MOCK_RUNTIME_STRINGS.lock().unwrap();
  let Some(value) = guard
    .as_ref()
    .and_then(|values| values.get(&module_buffer_to_string(key)))
  else {
    return false;
  };
  let mut stored = MOCK_RUNTIME_STRING_RESULT.lock().unwrap();
  *stored = value.clone();
  unsafe {
    (*result).ptr = stored.as_ptr() as *const _;
    (*result).length = stored.len();
  }
  true
}

#[test]
fn test_runtime_string_callback() {
  *MOCK_RUNTIME_STRINGS.lock().unwrap() = Some(std::collections::HashMap::from([
    (
      "some.mapping".to_string(),
      "80:15100,8080:15101".to_string(),
    ),
    ("some.empty".to_string(), String::new()),
  ]));
  assert_eq!(
    get_runtime_string("some.mapping").as_deref(),
    Some("80:15100,8080:15101")
  );
  // A key that exists with an empty text is not a missing key.
  assert_eq!(get_runtime_string("some.empty").as_deref(), Some(""));
  assert_eq!(get_runtime_string("missing.key"), None);
}

#[test]
fn test_runtime_callbacks() {
  *MOCK_RUNTIME_BOOLS.lock().unwrap() = Some(std::collections::HashMap::from([
    ("some.flag".to_string(), true),
    ("other.flag".to_string(), false),
  ]));
  *MOCK_RUNTIME_INTEGERS.lock().unwrap() = Some(std::collections::HashMap::from([(
    "some.limit".to_string(),
    42,
  )]));
  // A fractional value, which `get_runtime_int` would truncate toward zero, and a negative one,
  // which it stores no integer for and would answer with its default.
  *MOCK_RUNTIME_NUMBERS.lock().unwrap() = Some(std::collections::HashMap::from([
    ("some.ratio".to_string(), 0.25),
    ("other.ratio".to_string(), -1.5),
  ]));

  // Known keys return the configured value regardless of the default passed in.
  assert!(get_runtime_bool("some.flag", false));
  assert!(!get_runtime_bool("other.flag", true));
  assert_eq!(get_runtime_int("some.limit", 7), 42);
  assert_eq!(get_runtime_number("some.ratio", 0.5), 0.25);
  assert_eq!(get_runtime_number("other.ratio", 0.5), -1.5);

  // Unknown keys return the caller's default rather than a fixed value.
  assert!(get_runtime_bool("missing.flag", true));
  assert!(!get_runtime_bool("missing.flag", false));
  assert_eq!(get_runtime_int("missing.limit", 1234), 1234);
  assert_eq!(get_runtime_number("missing.ratio", 2.5), 2.5);
}

// A value hook defined through `ffi_export!` returns its fallback when the body panics.
crate::ffi_export! {
  fn ffi_export_test_value_hook() -> u32 {
    panic!("boom");
  }
  on_panic = 7
}

// A void hook defined through `ffi_export!` swallows the panic without unwinding.
crate::ffi_export! {
  fn ffi_export_test_void_hook() {
    panic!("boom");
  }
}

// The unsafe arms must fail closed the same way as the safe arms.
crate::ffi_export! {
  unsafe fn ffi_export_test_unsafe_value_hook() -> u32 {
    panic!("boom");
  }
  on_panic = 9
}

crate::ffi_export! {
  unsafe fn ffi_export_test_unsafe_void_hook() {
    panic!("boom");
  }
}

#[test]
fn test_ffi_export_fails_closed_on_panic() {
  assert_eq!(ffi_export_test_value_hook(), 7);
  ffi_export_test_void_hook();
  assert_eq!(unsafe { ffi_export_test_unsafe_value_hook() }, 9);
  unsafe { ffi_export_test_unsafe_void_hook() };
}

#[test]
fn test_envoy_dynamic_module_on_http_filter_config_new_impl() {
  struct TestHttpFilterConfig;
  impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for TestHttpFilterConfig {}

  let mut envoy_filter_config = EnvoyHttpFilterConfigImpl {
    raw_ptr: std::ptr::null_mut(),
  };
  let mut new_fn: NewHttpFilterConfigFunction<EnvoyHttpFilterConfigImpl, EnvoyHttpFilterImpl> =
    |_, _, _| Some(Box::new(TestHttpFilterConfig));
  let result = envoy_dynamic_module_on_http_filter_config_new_impl(
    &mut envoy_filter_config,
    "test_name",
    b"test_config",
    &new_fn,
  );
  assert!(!result.is_null());

  unsafe {
    envoy_dynamic_module_on_http_filter_config_destroy(result);
  }

  // None should result in null pointer.
  new_fn = |_, _, _| None;
  let result = envoy_dynamic_module_on_http_filter_config_new_impl(
    &mut envoy_filter_config,
    "test_name",
    b"test_config",
    &new_fn,
  );
  assert!(result.is_null());
}

#[test]
fn test_envoy_dynamic_module_on_http_filter_config_destroy() {
  // This test is mainly to check if the drop is called correctly after wrapping/unwrapping the
  // Box.
  static DROPPED: AtomicBool = AtomicBool::new(false);
  struct TestHttpFilterConfig;
  impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for TestHttpFilterConfig {}
  impl Drop for TestHttpFilterConfig {
    fn drop(&mut self) {
      DROPPED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  // This is a sort of round-trip to ensure the same control flow as the actual usage.
  let new_fn: NewHttpFilterConfigFunction<EnvoyHttpFilterConfigImpl, EnvoyHttpFilterImpl> =
    |_, _, _| Some(Box::new(TestHttpFilterConfig));
  let config_ptr = envoy_dynamic_module_on_http_filter_config_new_impl(
    &mut EnvoyHttpFilterConfigImpl {
      raw_ptr: std::ptr::null_mut(),
    },
    "test_name",
    b"test_config",
    &new_fn,
  );

  unsafe {
    envoy_dynamic_module_on_http_filter_config_destroy(config_ptr);
  }
  // Now that the drop is called, DROPPED must be set to true.
  assert!(DROPPED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_envoy_dynamic_module_on_http_filter_config_scheduled() {
  // The hook receives the config object the event was scheduled on, so it can emit the metrics
  // defined on it.
  static SCHEDULED: std::sync::Mutex<Vec<(usize, u64)>> = std::sync::Mutex::new(Vec::new());
  struct TestHttpFilterConfig;
  impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for TestHttpFilterConfig {
    fn on_scheduled(&self, envoy_config: &mut EnvoyHttpFilterConfigImpl, event_id: u64) {
      SCHEDULED
        .lock()
        .unwrap()
        .push((envoy_config.raw_ptr as usize, event_id));
    }
  }

  let new_fn: NewHttpFilterConfigFunction<EnvoyHttpFilterConfigImpl, EnvoyHttpFilterImpl> =
    |_, _, _| Some(Box::new(TestHttpFilterConfig));
  let config_ptr = envoy_dynamic_module_on_http_filter_config_new_impl(
    &mut EnvoyHttpFilterConfigImpl {
      raw_ptr: std::ptr::null_mut(),
    },
    "test_name",
    b"test_config",
    &new_fn,
  );
  // Only handed on, never dereferenced.
  let envoy_config_ptr = 0x1234 as abi::envoy_dynamic_module_type_http_filter_config_envoy_ptr;

  unsafe {
    envoy_dynamic_module_on_http_filter_config_scheduled(envoy_config_ptr, config_ptr, 7);
    envoy_dynamic_module_on_http_filter_config_destroy(config_ptr);
  }
  assert_eq!(*SCHEDULED.lock().unwrap(), vec![(0x1234, 7)]);
}

#[test]
fn test_assert_disabled_hooks_are_no_ops() {
  use abi::envoy_dynamic_module_type_http_filter_skippable_hook as Hook;
  const HOOKS: [Hook; 6] = [
    Hook::RequestBody,
    Hook::RequestTrailers,
    Hook::ResponseHeaders,
    Hook::ResponseBody,
    Hook::ResponseTrailers,
    Hook::StreamComplete,
  ];
  let every_hook = HOOKS.iter().fold(0, |hooks, hook| hooks | *hook as u64);

  // A filter that keeps every default may disable every hook.
  struct DefaultFilter;
  impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for DefaultFilter {}
  assert_disabled_hooks_are_no_ops(every_hook, &DefaultFilter);

  // A filter that does work in one hook only, which stops iteration at the end of the stream or
  // reads from Envoy, and keeps the default of every other hook.
  struct OneHookFilter(Hook);
  impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for OneHookFilter {
    fn on_request_body(
      &self,
      _envoy_filter: &mut EHF,
      end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_request_body_status {
      if self.0 == Hook::RequestBody && end_of_stream {
        abi::envoy_dynamic_module_type_on_http_filter_request_body_status::StopIterationAndBuffer
      } else {
        abi::envoy_dynamic_module_type_on_http_filter_request_body_status::Continue
      }
    }
    fn on_request_trailers(
      &self,
      envoy_filter: &mut EHF,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status {
      if self.0 == Hook::RequestTrailers {
        let _ = envoy_filter.get_request_trailer_value("checksum");
      }
      abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status::Continue
    }
    fn on_response_headers(
      &self,
      _envoy_filter: &mut EHF,
      end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
      if self.0 == Hook::ResponseHeaders && end_of_stream {
        abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::StopIteration
      } else {
        abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
      }
    }
    fn on_response_body(
      &self,
      _envoy_filter: &mut EHF,
      end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_response_body_status {
      if self.0 == Hook::ResponseBody && end_of_stream {
        abi::envoy_dynamic_module_type_on_http_filter_response_body_status::StopIterationAndBuffer
      } else {
        abi::envoy_dynamic_module_type_on_http_filter_response_body_status::Continue
      }
    }
    fn on_response_trailers(
      &self,
      envoy_filter: &mut EHF,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_response_trailers_status {
      if self.0 == Hook::ResponseTrailers {
        let _ = envoy_filter.get_response_trailer_value("checksum");
      }
      abi::envoy_dynamic_module_type_on_http_filter_response_trailers_status::Continue
    }
    fn on_stream_complete(&self, envoy_filter: &mut EHF) {
      if self.0 == Hook::StreamComplete {
        let _ = envoy_filter.get_response_trailer_value("checksum");
      }
    }
  }
  for hook in HOOKS {
    // Disabling the one hook that does work fails the check, so each bit checks its own hook.
    let result = std::panic::catch_unwind(|| {
      assert_disabled_hooks_are_no_ops(hook as u64, &OneHookFilter(hook));
    });
    assert!(
      result.is_err(),
      "{hook:?} does work, so disabling it must fail the check"
    );
    // Disabling every other hook passes.
    assert_disabled_hooks_are_no_ops(every_hook & !(hook as u64), &OneHookFilter(hook));
  }

  // A bit the helper does not know fails the check, so a hook added to the enum but not to the
  // helper is never disabled unchecked.
  let result = std::panic::catch_unwind(|| {
    assert_disabled_hooks_are_no_ops(every_hook + 1, &DefaultFilter);
  });
  assert!(
    result.is_err(),
    "a bit the helper does not check must fail the check"
  );
}

#[test]
// This tests the round-trip of the envoy_dynamic_module_on_http_filter_new_impl and
// envoy_dynamic_module_on_http_filter_destroy.
fn test_envoy_dynamic_module_on_http_filter_new_destroy() {
  static DROPPED: AtomicBool = AtomicBool::new(false);
  struct TestHttpFilterConfig;
  impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for TestHttpFilterConfig {
    fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
      Box::new(TestHttpFilter)
    }
  }

  struct TestHttpFilter;
  impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for TestHttpFilter {}
  impl Drop for TestHttpFilter {
    fn drop(&mut self) {
      DROPPED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let mut filter_config = TestHttpFilterConfig;
  let result = envoy_dynamic_module_on_http_filter_new_impl(
    &mut EnvoyHttpFilterImpl {
      raw_ptr: std::ptr::null_mut(),
    },
    &mut filter_config,
  );
  assert!(!result.is_null());

  unsafe {
    envoy_dynamic_module_on_http_filter_destroy(result);
  }

  assert!(DROPPED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
// A hook that triggers a synchronous `on_http_filter_destroy` (as `recreate_stream` does) must not
// have its filter freed while the hook is still on the stack; the `Rc` clone keeps it alive.
fn test_reentrant_destroy_during_hook_defers_drop() {
  thread_local! {
    static FILTER_PTR: std::cell::Cell<abi::envoy_dynamic_module_type_http_filter_module_ptr> =
      const { std::cell::Cell::new(std::ptr::null()) };
    static DROPPED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
    static DROPPED_OBSERVED_IN_HOOK: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
  }

  struct TestHttpFilterConfig;
  impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for TestHttpFilterConfig {
    fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
      Box::new(TestHttpFilter)
    }
  }

  struct TestHttpFilter;
  impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for TestHttpFilter {
    fn on_request_headers(
      &self,
      _envoy_filter: &mut EHF,
      _end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
      // Destroy this filter mid-hook, as a successful recreate_stream would.
      let ptr = FILTER_PTR.with(|p| p.get());
      unsafe { envoy_dynamic_module_on_http_filter_destroy(ptr) };
      DROPPED_OBSERVED_IN_HOOK.with(|c| c.set(DROPPED.with(std::cell::Cell::get)));
      abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
    }
  }
  impl Drop for TestHttpFilter {
    fn drop(&mut self) {
      DROPPED.with(|c| c.set(true));
    }
  }

  let mut filter_config = TestHttpFilterConfig;
  let filter = envoy_dynamic_module_on_http_filter_new_impl(
    &mut EnvoyHttpFilterImpl {
      raw_ptr: std::ptr::null_mut(),
    },
    &mut filter_config,
  );
  assert!(!filter.is_null());
  FILTER_PTR.with(|p| p.set(filter));

  let status = unsafe {
    envoy_dynamic_module_on_http_filter_request_headers(std::ptr::null_mut(), filter, false)
  };
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration,
  );

  assert!(
    !DROPPED_OBSERVED_IN_HOOK.with(std::cell::Cell::get),
    "filter Drop must be deferred while its hook is still on the stack",
  );
  assert!(
    DROPPED.with(std::cell::Cell::get),
    "filter must be dropped once the trampoline releases its clone",
  );
}

#[test]
// A hook that destroys its own filter leaves the trampoline holding the last reference, so the
// filter is dropped as the hook returns. If that drop ran while the hook's panic was still
// unwinding, a panicking Drop would be a panic during unwind and abort the process, taking Envoy
// with it. The trampoline releases the reference in its own guarded frame, so both panics are
// merely logged. A panicking Drop is documented as forbidden; this only ensures a buggy module
// cannot abort Envoy.
fn test_panicking_hook_and_drop_after_reentrant_destroy_does_not_abort() {
  thread_local! {
    static FILTER_PTR: std::cell::Cell<abi::envoy_dynamic_module_type_http_filter_module_ptr> =
      const { std::cell::Cell::new(std::ptr::null()) };
  }

  struct TestHttpFilterConfig;
  impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for TestHttpFilterConfig {
    fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
      Box::new(TestHttpFilter)
    }
  }

  struct TestHttpFilter;
  impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for TestHttpFilter {
    fn on_request_headers(
      &self,
      _envoy_filter: &mut EHF,
      _end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
      // Release Envoy's reference, as a successful recreate_stream would, so the trampoline's clone
      // is now the only one, then panic while it is still held.
      let ptr = FILTER_PTR.with(|p| p.get());
      unsafe { envoy_dynamic_module_on_http_filter_destroy(ptr) };
      panic!("panic from the hook");
    }
  }
  impl Drop for TestHttpFilter {
    fn drop(&mut self) {
      panic!("panic from Drop");
    }
  }

  let mut filter_config = TestHttpFilterConfig;
  let filter = envoy_dynamic_module_on_http_filter_new_impl(
    &mut EnvoyHttpFilterImpl {
      raw_ptr: std::ptr::null_mut(),
    },
    &mut filter_config,
  );
  assert!(!filter.is_null());
  FILTER_PTR.with(|p| p.set(filter));

  let status = unsafe {
    envoy_dynamic_module_on_http_filter_request_headers(std::ptr::null_mut(), filter, false)
  };
  // Reaching this at all is the assertion: an abort would have killed the test process.
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration,
  );
}

// Trampoline tests for a panicking in-module HTTP filter. The probe filter records each hook that
// reaches it and panics in the one named by `PROBE_PANIC_ON`, and the stubs of `send_response` and
// `reset_stream` record what the SDK did to the stream.
thread_local! {
  static PROBE_LOG: std::cell::RefCell<Vec<&'static str>> =
    const { std::cell::RefCell::new(Vec::new()) };
  static PROBE_PANIC_ON: std::cell::Cell<&'static str> = const { std::cell::Cell::new("") };
  static PROBE_PTR: std::cell::Cell<abi::envoy_dynamic_module_type_http_filter_module_ptr> =
    const { std::cell::Cell::new(std::ptr::null()) };
  // Makes the probe's request headers hook run its request body hook first, as Envoy does when a
  // call a hook makes re-enters the filter.
  static PROBE_NESTED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

fn probe_hit(name: &'static str) {
  PROBE_LOG.with(|log| log.borrow_mut().push(name));
  let panic_on = PROBE_PANIC_ON.with(std::cell::Cell::get);
  let both_request_hooks =
    panic_on == "both_request_hooks" && (name == "on_request_headers" || name == "on_request_body");
  if panic_on == name || both_request_hooks {
    panic!("probe panic in {name}");
  }
}

struct ProbeHttpFilterConfig;
impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for ProbeHttpFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(ProbeHttpFilter)
  }
}

struct ProbeHttpFilter;
impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for ProbeHttpFilter {
  fn on_request_headers(
    &self,
    _envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    if PROBE_NESTED.with(|nested| nested.replace(false)) {
      unsafe {
        envoy_dynamic_module_on_http_filter_request_body(
          std::ptr::null_mut(),
          PROBE_PTR.with(std::cell::Cell::get),
          false,
        );
      }
    }
    probe_hit("on_request_headers");
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }

  fn on_request_body(
    &self,
    _envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_body_status {
    probe_hit("on_request_body");
    abi::envoy_dynamic_module_type_on_http_filter_request_body_status::Continue
  }

  fn on_request_trailers(
    &self,
    _envoy_filter: &mut EHF,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status {
    probe_hit("on_request_trailers");
    abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status::Continue
  }

  fn on_response_headers(
    &self,
    _envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
    probe_hit("on_response_headers");
    abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }

  fn on_response_body(
    &self,
    _envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_body_status {
    probe_hit("on_response_body");
    abi::envoy_dynamic_module_type_on_http_filter_response_body_status::Continue
  }

  fn on_response_trailers(
    &self,
    _envoy_filter: &mut EHF,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_trailers_status {
    probe_hit("on_response_trailers");
    abi::envoy_dynamic_module_type_on_http_filter_response_trailers_status::Continue
  }

  fn on_stream_complete(&self, _envoy_filter: &mut EHF) {
    probe_hit("on_stream_complete");
  }

  fn on_scheduled(&self, _envoy_filter: &mut EHF, _event_id: u64) {
    probe_hit("on_scheduled");
  }

  fn on_http_callout_done(
    &self,
    _envoy_filter: &mut EHF,
    _callout_id: u64,
    _result: abi::envoy_dynamic_module_type_http_callout_result,
    _response_headers: Option<&[(EnvoyBuffer, EnvoyBuffer)]>,
    _response_body: Option<&[EnvoyBuffer]>,
  ) {
    probe_hit("on_http_callout_done");
  }

  fn on_http_stream_headers(
    &self,
    _envoy_filter: &mut EHF,
    _stream_handle: u64,
    _response_headers: &[(EnvoyBuffer, EnvoyBuffer)],
    _end_stream: bool,
  ) {
    probe_hit("on_http_stream_headers");
  }

  fn on_http_stream_data(
    &self,
    _envoy_filter: &mut EHF,
    _stream_handle: u64,
    _response_data: &[EnvoyBuffer],
    _end_stream: bool,
  ) {
    probe_hit("on_http_stream_data");
  }

  fn on_http_stream_trailers(
    &self,
    _envoy_filter: &mut EHF,
    _stream_handle: u64,
    _response_trailers: &[(EnvoyBuffer, EnvoyBuffer)],
  ) {
    probe_hit("on_http_stream_trailers");
  }

  fn on_http_stream_complete(&self, _envoy_filter: &mut EHF, _stream_handle: u64) {
    probe_hit("on_http_stream_complete");
  }

  fn on_http_stream_reset(
    &self,
    _envoy_filter: &mut EHF,
    _stream_handle: u64,
    _reset_reason: abi::envoy_dynamic_module_type_http_stream_reset_reason,
  ) {
    probe_hit("on_http_stream_reset");
  }

  fn on_downstream_above_write_buffer_high_watermark(&self, _envoy_filter: &mut EHF) {
    probe_hit("on_downstream_above_write_buffer_high_watermark");
  }

  fn on_local_reply(
    &self,
    _envoy_filter: &mut EHF,
    _response_code: u32,
    _details: EnvoyBuffer,
    _reset_imminent: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_local_reply_status {
    probe_hit("on_local_reply");
    abi::envoy_dynamic_module_type_on_http_filter_local_reply_status::Continue
  }
}

// Creates a probe filter that panics in `panic_on` and clears what this thread recorded so far.
fn new_probe_filter(
  panic_on: &'static str,
) -> abi::envoy_dynamic_module_type_http_filter_module_ptr {
  PROBE_LOG.with(|log| log.borrow_mut().clear());
  PROBE_PANIC_ON.with(|name| name.set(panic_on));
  PROBE_MODE.with(|mode| mode.set(true));
  PROBE_NESTED.with(|nested| nested.set(false));
  SEND_RESPONSE_CALLS.with(|calls| calls.borrow_mut().clear());
  SEND_RESPONSE_DETAILS.with(|all| all.borrow_mut().clear());
  RESET_STREAM_CALLS.with(|calls| calls.set(0));
  ON_SEND_RESPONSE.with(|hook| hook.set(None));
  let filter = envoy_dynamic_module_on_http_filter_new_impl(
    &mut EnvoyHttpFilterImpl {
      raw_ptr: std::ptr::null_mut(),
    },
    &mut ProbeHttpFilterConfig,
  );
  PROBE_PTR.with(|ptr| ptr.set(filter));
  filter
}

fn probe_log() -> Vec<&'static str> {
  PROBE_LOG.with(|log| log.borrow().clone())
}

fn send_response_calls() -> Vec<u32> {
  SEND_RESPONSE_CALLS.with(|calls| calls.borrow().clone())
}

fn reset_stream_calls() -> u32 {
  RESET_STREAM_CALLS.with(std::cell::Cell::get)
}

// What Envoy does when a local reply is sent: it tells every filter of the stream, synchronously.
fn deliver_local_reply(filter: abi::envoy_dynamic_module_type_http_filter_module_ptr, code: u32) {
  let details = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: b"details".as_ptr() as *const _,
    length: 7,
  };
  let status = unsafe {
    envoy_dynamic_module_on_http_filter_local_reply(
      std::ptr::null_mut(),
      filter,
      code,
      details,
      false,
    )
  };
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_on_http_filter_local_reply_status::Continue
  );
}

fn reenter_local_reply() {
  deliver_local_reply(PROBE_PTR.with(std::cell::Cell::get), 500);
}

#[test]
// A request header hook that panics stops the request and answers it with a 500 at once, and the
// filter is not called again, so a body hook that would default to `Continue` cannot release the
// stopped headers upstream. Envoy's synchronous local reply hook, which the 500 triggers, is
// skipped on the poisoned filter.
fn test_http_request_headers_panic_sends_500_and_stops_the_filter() {
  let filter = new_probe_filter("on_request_headers");
  ON_SEND_RESPONSE.with(|hook| hook.set(Some(reenter_local_reply)));

  unsafe {
    assert_eq!(
      envoy_dynamic_module_on_http_filter_request_headers(std::ptr::null_mut(), filter, false),
      abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
    );
    assert_eq!(send_response_calls(), vec![500]);
    assert_eq!(reset_stream_calls(), 0);

    // Envoy keeps calling the filter with the request's body and trailers.
    assert_eq!(
      envoy_dynamic_module_on_http_filter_request_body(std::ptr::null_mut(), filter, true),
      abi::envoy_dynamic_module_type_on_http_filter_request_body_status::StopIterationNoBuffer
    );
    assert_eq!(
      envoy_dynamic_module_on_http_filter_request_trailers(std::ptr::null_mut(), filter),
      abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status::StopIteration
    );
    envoy_dynamic_module_on_http_filter_stream_complete(std::ptr::null_mut(), filter);
    envoy_dynamic_module_on_http_filter_destroy(filter);
  }

  // Only the panicking hook ever reached the module. The 500 was sent once.
  assert_eq!(probe_log(), vec!["on_request_headers"]);
  assert_eq!(send_response_calls(), vec![500]);
  // The 500 says that a panic caused it, so oncall can tell it from a reply that a module chose.
  assert_eq!(
    SEND_RESPONSE_DETAILS.with(|all| all.borrow().clone()),
    vec!["dynamic_module_filter_panic".to_string()]
  );
  assert_eq!(reset_stream_calls(), 0);
}

#[test]
// A request body or trailers hook that panics answers the request with a 500 too.
fn test_http_request_body_and_trailers_panic_send_500() {
  for panic_on in ["on_request_body", "on_request_trailers"] {
    let filter = new_probe_filter(panic_on);
    unsafe {
      if panic_on == "on_request_body" {
        assert_eq!(
          envoy_dynamic_module_on_http_filter_request_body(std::ptr::null_mut(), filter, false),
          abi::envoy_dynamic_module_type_on_http_filter_request_body_status::StopIterationNoBuffer
        );
      } else {
        assert_eq!(
          envoy_dynamic_module_on_http_filter_request_trailers(std::ptr::null_mut(), filter),
          abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status::StopIteration
        );
      }
      assert_eq!(
        envoy_dynamic_module_on_http_filter_request_headers(std::ptr::null_mut(), filter, false),
        abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
      );
      envoy_dynamic_module_on_http_filter_destroy(filter);
    }
    assert_eq!(probe_log(), vec![panic_on], "{panic_on}");
    assert_eq!(send_response_calls(), vec![500], "{panic_on}");
  }
}

#[test]
// A response hook that panics resets the stream, since the response may already be on its way, and
// stops the filter the same way.
fn test_http_response_headers_panic_resets_the_stream_and_stops_the_filter() {
  let filter = new_probe_filter("on_response_headers");
  unsafe {
    assert_eq!(
      envoy_dynamic_module_on_http_filter_response_headers(std::ptr::null_mut(), filter, false),
      abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::StopIteration
    );
    assert_eq!(reset_stream_calls(), 1);
    assert_eq!(
      envoy_dynamic_module_on_http_filter_response_body(std::ptr::null_mut(), filter, false),
      abi::envoy_dynamic_module_type_on_http_filter_response_body_status::StopIterationNoBuffer
    );
    assert_eq!(
      envoy_dynamic_module_on_http_filter_response_trailers(std::ptr::null_mut(), filter),
      abi::envoy_dynamic_module_type_on_http_filter_response_trailers_status::StopIteration
    );
    envoy_dynamic_module_on_http_filter_destroy(filter);
  }
  assert_eq!(probe_log(), vec!["on_response_headers"]);
  assert_eq!(reset_stream_calls(), 1);
  assert!(send_response_calls().is_empty());
}

#[test]
// A panic in an asynchronous hook, such as the one a module continues a stopped request from,
// resets the stream instead of leaving the request waiting for the filter.
fn test_http_scheduled_panic_resets_the_stream() {
  let filter = new_probe_filter("on_scheduled");
  unsafe {
    envoy_dynamic_module_on_http_filter_scheduled(std::ptr::null_mut(), filter, 7);
    assert_eq!(reset_stream_calls(), 1);
    // A later hook is skipped, and does not reset the stream a second time.
    envoy_dynamic_module_on_http_filter_scheduled(std::ptr::null_mut(), filter, 8);
    envoy_dynamic_module_on_http_filter_destroy(filter);
  }
  assert_eq!(probe_log(), vec!["on_scheduled"]);
  assert_eq!(reset_stream_calls(), 1);
}

#[test]
// A panic after a local reply was reported for the stream sends no second one, which Envoy would
// answer by resetting the stream whose response has started.
fn test_http_request_panic_after_a_local_reply_sends_no_second_reply() {
  let filter = new_probe_filter("on_request_headers");
  deliver_local_reply(filter, 403);
  assert_eq!(probe_log(), vec!["on_local_reply"]);
  unsafe {
    assert_eq!(
      envoy_dynamic_module_on_http_filter_request_headers(std::ptr::null_mut(), filter, false),
      abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
    );
    envoy_dynamic_module_on_http_filter_destroy(filter);
  }
  assert_eq!(probe_log(), vec!["on_local_reply", "on_request_headers"]);
  assert!(send_response_calls().is_empty());
  assert_eq!(reset_stream_calls(), 0);
}

#[test]
// A panic in the local reply hook sends no reply, which Envoy forbids while it runs that hook, and
// no reset, so the planned reply goes out as it was. The hook only notifies, so the filter stays
// live and the response hooks that follow reach the module, as they did before the SDK stopped
// filters.
fn test_http_local_reply_panic_takes_no_action_and_leaves_the_filter_live() {
  let filter = new_probe_filter("on_local_reply");
  deliver_local_reply(filter, 503);
  unsafe {
    assert_eq!(
      envoy_dynamic_module_on_http_filter_response_headers(std::ptr::null_mut(), filter, false),
      abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
    );
    assert_eq!(
      envoy_dynamic_module_on_http_filter_request_headers(std::ptr::null_mut(), filter, false),
      abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
    );
    envoy_dynamic_module_on_http_filter_destroy(filter);
  }
  assert_eq!(
    probe_log(),
    vec![
      "on_local_reply",
      "on_response_headers",
      "on_request_headers"
    ]
  );
  assert!(send_response_calls().is_empty());
  assert_eq!(reset_stream_calls(), 0);
}

#[test]
// A hook that re-enters the filter can panic in the nested hook and again in its own. The nested
// panic ends the stream, so the outer one finds the filter stopped and sends no second reply.
fn test_http_nested_panics_end_the_stream_once() {
  let filter = new_probe_filter("both_request_hooks");
  PROBE_NESTED.with(|nested| nested.set(true));
  unsafe {
    assert_eq!(
      envoy_dynamic_module_on_http_filter_request_headers(std::ptr::null_mut(), filter, false),
      abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
    );
    envoy_dynamic_module_on_http_filter_destroy(filter);
  }
  assert_eq!(probe_log(), vec!["on_request_body", "on_request_headers"]);
  assert_eq!(send_response_calls(), vec![500]);
  assert_eq!(reset_stream_calls(), 0);
}

#[test]
// A panic in a notification hook, such as a watermark, only logs. The filter stays live, so a
// request hook that follows reaches the module and nothing ends the stream.
fn test_http_notification_panic_only_logs() {
  let filter = new_probe_filter("on_downstream_above_write_buffer_high_watermark");
  unsafe {
    envoy_dynamic_module_on_http_filter_downstream_above_write_buffer_high_watermark(
      std::ptr::null_mut(),
      filter,
    );
    assert_eq!(
      envoy_dynamic_module_on_http_filter_request_headers(std::ptr::null_mut(), filter, false),
      abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
    );
    envoy_dynamic_module_on_http_filter_destroy(filter);
  }
  assert_eq!(
    probe_log(),
    vec![
      "on_downstream_above_write_buffer_high_watermark",
      "on_request_headers"
    ]
  );
  assert!(send_response_calls().is_empty());
  assert_eq!(reset_stream_calls(), 0);
}

#[test]
// Every hook that ends the stream does it once, by its own action, and then stops the filter. The
// request hooks send a 500 and the response and asynchronous hooks reset the stream.
fn test_http_each_hook_that_ends_the_stream_takes_its_action() {
  type Call = fn(abi::envoy_dynamic_module_type_http_filter_module_ptr);
  let calls: [(&'static str, Call, bool); 13] = [
    (
      "on_request_headers",
      |f| unsafe {
        envoy_dynamic_module_on_http_filter_request_headers(std::ptr::null_mut(), f, false);
      },
      true,
    ),
    (
      "on_request_body",
      |f| unsafe {
        envoy_dynamic_module_on_http_filter_request_body(std::ptr::null_mut(), f, false);
      },
      true,
    ),
    (
      "on_request_trailers",
      |f| unsafe {
        envoy_dynamic_module_on_http_filter_request_trailers(std::ptr::null_mut(), f);
      },
      true,
    ),
    (
      "on_response_headers",
      |f| unsafe {
        envoy_dynamic_module_on_http_filter_response_headers(std::ptr::null_mut(), f, false);
      },
      false,
    ),
    (
      "on_response_body",
      |f| unsafe {
        envoy_dynamic_module_on_http_filter_response_body(std::ptr::null_mut(), f, false);
      },
      false,
    ),
    (
      "on_response_trailers",
      |f| unsafe {
        envoy_dynamic_module_on_http_filter_response_trailers(std::ptr::null_mut(), f);
      },
      false,
    ),
    (
      "on_scheduled",
      |f| unsafe {
        envoy_dynamic_module_on_http_filter_scheduled(std::ptr::null_mut(), f, 1);
      },
      false,
    ),
    (
      "on_http_callout_done",
      |f| unsafe {
        envoy_dynamic_module_on_http_filter_http_callout_done(
          std::ptr::null_mut(),
          f,
          1,
          abi::envoy_dynamic_module_type_http_callout_result::Success,
          std::ptr::null(),
          0,
          std::ptr::null(),
          0,
        );
      },
      false,
    ),
    (
      "on_http_stream_headers",
      |f| unsafe {
        envoy_dynamic_module_on_http_filter_http_stream_headers(
          std::ptr::null_mut(),
          f,
          1,
          std::ptr::null(),
          0,
          false,
        );
      },
      false,
    ),
    (
      "on_http_stream_data",
      |f| unsafe {
        envoy_dynamic_module_on_http_filter_http_stream_data(
          std::ptr::null_mut(),
          f,
          1,
          std::ptr::null(),
          0,
          false,
        );
      },
      false,
    ),
    (
      "on_http_stream_trailers",
      |f| unsafe {
        envoy_dynamic_module_on_http_filter_http_stream_trailers(
          std::ptr::null_mut(),
          f,
          1,
          std::ptr::null(),
          0,
        );
      },
      false,
    ),
    (
      "on_http_stream_complete",
      |f| unsafe {
        envoy_dynamic_module_on_http_filter_http_stream_complete(std::ptr::null_mut(), f, 1);
      },
      false,
    ),
    (
      "on_http_stream_reset",
      |f| unsafe {
        envoy_dynamic_module_on_http_filter_http_stream_reset(
          std::ptr::null_mut(),
          f,
          1,
          abi::envoy_dynamic_module_type_http_stream_reset_reason::ConnectionFailure,
        );
      },
      false,
    ),
  ];
  for (name, call, sends_500) in calls {
    let filter = new_probe_filter(name);
    call(filter);
    // A second call finds the filter stopped and does nothing more.
    call(filter);
    unsafe { envoy_dynamic_module_on_http_filter_destroy(filter) };
    assert_eq!(probe_log(), vec![name], "{name}");
    if sends_500 {
      assert_eq!(send_response_calls(), vec![500], "{name}");
      assert_eq!(reset_stream_calls(), 0, "{name}");
    } else {
      assert!(send_response_calls().is_empty(), "{name}");
      assert_eq!(reset_stream_calls(), 1, "{name}");
    }
  }
}

#[test]
// A filter whose hooks do not panic is untouched: every status is the module's own, and no reply or
// reset is sent.
fn test_http_hooks_without_a_panic_are_untouched() {
  let filter = new_probe_filter("");
  unsafe {
    assert_eq!(
      envoy_dynamic_module_on_http_filter_request_headers(std::ptr::null_mut(), filter, false),
      abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
    );
    assert_eq!(
      envoy_dynamic_module_on_http_filter_request_body(std::ptr::null_mut(), filter, false),
      abi::envoy_dynamic_module_type_on_http_filter_request_body_status::Continue
    );
    envoy_dynamic_module_on_http_filter_destroy(filter);
  }
  assert_eq!(probe_log(), vec!["on_request_headers", "on_request_body"]);
  assert!(send_response_calls().is_empty());
  assert_eq!(reset_stream_calls(), 0);
}

#[test]
// This tests all the on_* methods on the HttpFilter trait through the actual entry points.
fn test_envoy_dynamic_module_on_http_filter_callbacks() {
  struct TestHttpFilterConfig;
  impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for TestHttpFilterConfig {
    fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
      Box::new(TestHttpFilter)
    }
  }

  static ON_REQUEST_HEADERS_CALLED: AtomicBool = AtomicBool::new(false);
  static ON_REQUEST_BODY_CALLED: AtomicBool = AtomicBool::new(false);
  static ON_REQUEST_TRAILERS_CALLED: AtomicBool = AtomicBool::new(false);
  static ON_RESPONSE_HEADERS_CALLED: AtomicBool = AtomicBool::new(false);
  static ON_RESPONSE_BODY_CALLED: AtomicBool = AtomicBool::new(false);
  static ON_RESPONSE_TRAILERS_CALLED: AtomicBool = AtomicBool::new(false);
  static ON_STREAM_COMPLETE_CALLED: AtomicBool = AtomicBool::new(false);

  struct TestHttpFilter;
  impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for TestHttpFilter {
    fn on_request_headers(
      &self,
      _envoy_filter: &mut EHF,
      _end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
      ON_REQUEST_HEADERS_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
      abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
    }

    fn on_request_body(
      &self,
      _envoy_filter: &mut EHF,
      _end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_request_body_status {
      ON_REQUEST_BODY_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
      abi::envoy_dynamic_module_type_on_http_filter_request_body_status::Continue
    }

    fn on_request_trailers(
      &self,
      _envoy_filter: &mut EHF,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status {
      ON_REQUEST_TRAILERS_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
      abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status::Continue
    }

    fn on_response_headers(
      &self,
      _envoy_filter: &mut EHF,
      _end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
      ON_RESPONSE_HEADERS_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
      abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
    }

    fn on_response_body(
      &self,
      _envoy_filter: &mut EHF,
      _end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_response_body_status {
      ON_RESPONSE_BODY_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
      abi::envoy_dynamic_module_type_on_http_filter_response_body_status::Continue
    }

    fn on_response_trailers(
      &self,
      _envoy_filter: &mut EHF,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_response_trailers_status {
      ON_RESPONSE_TRAILERS_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
      abi::envoy_dynamic_module_type_on_http_filter_response_trailers_status::Continue
    }

    fn on_stream_complete(&self, _envoy_filter: &mut EHF) {
      ON_STREAM_COMPLETE_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let mut filter_config = TestHttpFilterConfig;
  let filter = envoy_dynamic_module_on_http_filter_new_impl(
    &mut EnvoyHttpFilterImpl {
      raw_ptr: std::ptr::null_mut(),
    },
    &mut filter_config,
  );

  unsafe {
    assert_eq!(
      envoy_dynamic_module_on_http_filter_request_headers(std::ptr::null_mut(), filter, false),
      abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
    );
    assert_eq!(
      envoy_dynamic_module_on_http_filter_request_body(std::ptr::null_mut(), filter, false),
      abi::envoy_dynamic_module_type_on_http_filter_request_body_status::Continue
    );
    assert_eq!(
      envoy_dynamic_module_on_http_filter_request_trailers(std::ptr::null_mut(), filter),
      abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status::Continue
    );
    assert_eq!(
      envoy_dynamic_module_on_http_filter_response_headers(std::ptr::null_mut(), filter, false),
      abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
    );
    assert_eq!(
      envoy_dynamic_module_on_http_filter_response_body(std::ptr::null_mut(), filter, false),
      abi::envoy_dynamic_module_type_on_http_filter_response_body_status::Continue
    );
    assert_eq!(
      envoy_dynamic_module_on_http_filter_response_trailers(std::ptr::null_mut(), filter),
      abi::envoy_dynamic_module_type_on_http_filter_response_trailers_status::Continue
    );
    envoy_dynamic_module_on_http_filter_stream_complete(std::ptr::null_mut(), filter);
    envoy_dynamic_module_on_http_filter_destroy(filter);
  }

  assert!(ON_REQUEST_HEADERS_CALLED.load(std::sync::atomic::Ordering::SeqCst));
  assert!(ON_REQUEST_BODY_CALLED.load(std::sync::atomic::Ordering::SeqCst));
  assert!(ON_REQUEST_TRAILERS_CALLED.load(std::sync::atomic::Ordering::SeqCst));
  assert!(ON_RESPONSE_HEADERS_CALLED.load(std::sync::atomic::Ordering::SeqCst));
  assert!(ON_RESPONSE_BODY_CALLED.load(std::sync::atomic::Ordering::SeqCst));
  assert!(ON_RESPONSE_TRAILERS_CALLED.load(std::sync::atomic::Ordering::SeqCst));
  assert!(ON_STREAM_COMPLETE_CALLED.load(std::sync::atomic::Ordering::SeqCst));
}

// =============================================================================
// Listener Filter Tests
// =============================================================================

#[test]
fn test_envoy_dynamic_module_on_listener_filter_config_new_impl() {
  struct TestListenerFilterConfig;
  impl<ELF: EnvoyListenerFilter> ListenerFilterConfig<ELF> for TestListenerFilterConfig {
    fn new_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn ListenerFilter<ELF>> {
      Box::new(TestListenerFilter)
    }
  }

  struct TestListenerFilter;
  impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for TestListenerFilter {}

  let mut envoy_filter_config = EnvoyListenerFilterConfigImpl {
    raw: std::ptr::null_mut(),
  };
  let mut new_fn: NewListenerFilterConfigFunction<
    EnvoyListenerFilterConfigImpl,
    EnvoyListenerFilterImpl,
  > = |_, _, _| Some(Box::new(TestListenerFilterConfig));
  let result = listener::init_listener_filter_config(
    &mut envoy_filter_config,
    "test_name",
    b"test_config",
    &new_fn,
  );
  assert!(!result.is_null());

  unsafe {
    envoy_dynamic_module_on_listener_filter_config_destroy(result);
  }

  // None should result in null pointer.
  new_fn = |_, _, _| None;
  let result = listener::init_listener_filter_config(
    &mut envoy_filter_config,
    "test_name",
    b"test_config",
    &new_fn,
  );
  assert!(result.is_null());
}

#[test]
fn test_envoy_dynamic_module_on_listener_filter_config_destroy() {
  static DROPPED: AtomicBool = AtomicBool::new(false);
  struct TestListenerFilterConfig;
  impl<ELF: EnvoyListenerFilter> ListenerFilterConfig<ELF> for TestListenerFilterConfig {
    fn new_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn ListenerFilter<ELF>> {
      Box::new(TestListenerFilter)
    }
  }
  impl Drop for TestListenerFilterConfig {
    fn drop(&mut self) {
      DROPPED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  struct TestListenerFilter;
  impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for TestListenerFilter {}

  let new_fn: NewListenerFilterConfigFunction<
    EnvoyListenerFilterConfigImpl,
    EnvoyListenerFilterImpl,
  > = |_, _, _| Some(Box::new(TestListenerFilterConfig));
  let config_ptr = listener::init_listener_filter_config(
    &mut EnvoyListenerFilterConfigImpl {
      raw: std::ptr::null_mut(),
    },
    "test_name",
    b"test_config",
    &new_fn,
  );

  unsafe {
    envoy_dynamic_module_on_listener_filter_config_destroy(config_ptr);
  }
  // Now that the drop is called, DROPPED must be set to true.
  assert!(DROPPED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_envoy_dynamic_module_on_listener_filter_new_destroy() {
  static DROPPED: AtomicBool = AtomicBool::new(false);
  struct TestListenerFilterConfig;
  impl<ELF: EnvoyListenerFilter> ListenerFilterConfig<ELF> for TestListenerFilterConfig {
    fn new_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn ListenerFilter<ELF>> {
      Box::new(TestListenerFilter)
    }
  }

  struct TestListenerFilter;
  impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for TestListenerFilter {}
  impl Drop for TestListenerFilter {
    fn drop(&mut self) {
      DROPPED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let mut filter_config = TestListenerFilterConfig;
  let result = listener::envoy_dynamic_module_on_listener_filter_new_impl(
    &mut EnvoyListenerFilterImpl {
      raw: std::ptr::null_mut(),
    },
    &mut filter_config,
  );
  assert!(!result.is_null());

  envoy_dynamic_module_on_listener_filter_destroy(result);

  assert!(DROPPED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_envoy_dynamic_module_on_listener_filter_callbacks() {
  struct TestListenerFilterConfig;
  impl<ELF: EnvoyListenerFilter> ListenerFilterConfig<ELF> for TestListenerFilterConfig {
    fn new_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn ListenerFilter<ELF>> {
      Box::new(TestListenerFilter)
    }
  }

  static ON_ACCEPT_CALLED: AtomicBool = AtomicBool::new(false);
  static ON_DATA_CALLED: AtomicBool = AtomicBool::new(false);
  static ON_CLOSE_CALLED: AtomicBool = AtomicBool::new(false);

  struct TestListenerFilter;
  impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for TestListenerFilter {
    fn on_accept(
      &self,
      _envoy_filter: &mut ELF,
    ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
      ON_ACCEPT_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
      abi::envoy_dynamic_module_type_on_listener_filter_status::Continue
    }

    fn on_data(
      &self,
      _envoy_filter: &mut ELF,
      _data_length: usize,
    ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
      ON_DATA_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
      abi::envoy_dynamic_module_type_on_listener_filter_status::Continue
    }

    fn max_read_bytes(&self, _envoy_filter: &mut ELF) -> usize {
      128
    }

    fn on_close(&self, _envoy_filter: &mut ELF) {
      ON_CLOSE_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let mut filter_config = TestListenerFilterConfig;
  let filter = listener::envoy_dynamic_module_on_listener_filter_new_impl(
    &mut EnvoyListenerFilterImpl {
      raw: std::ptr::null_mut(),
    },
    &mut filter_config,
  );

  assert_eq!(
    envoy_dynamic_module_on_listener_filter_on_accept(std::ptr::null_mut(), filter),
    abi::envoy_dynamic_module_type_on_listener_filter_status::Continue
  );
  assert_eq!(
    envoy_dynamic_module_on_listener_filter_on_data(std::ptr::null_mut(), filter, 0),
    abi::envoy_dynamic_module_type_on_listener_filter_status::Continue
  );
  assert_eq!(
    envoy_dynamic_module_on_listener_filter_get_max_read_bytes(std::ptr::null_mut(), filter),
    128
  );
  envoy_dynamic_module_on_listener_filter_on_close(std::ptr::null_mut(), filter);
  envoy_dynamic_module_on_listener_filter_destroy(filter);

  assert!(ON_ACCEPT_CALLED.load(std::sync::atomic::Ordering::SeqCst));
  assert!(ON_DATA_CALLED.load(std::sync::atomic::Ordering::SeqCst));
  assert!(ON_CLOSE_CALLED.load(std::sync::atomic::Ordering::SeqCst));
}

// Envoy answers `EnvoyListenerFilter::max_read_bytes` with the module's own `max_read_bytes` hook
// on the same filter, so a hook that asks Envoy for the limit runs another hook of the filter it is
// already in. The hooks take a shared reference, so the nested hook does not make a second mutable
// reference to the filter, and the outer hook reads what the nested one wrote. Run under Miri this
// test also checks that no hook aliases another's reference to the filter.
#[test]
fn test_listener_reentrant_max_read_bytes_is_observed_by_the_outer_hook() {
  thread_local! {
    static FILTER_PTR: std::cell::Cell<abi::envoy_dynamic_module_type_listener_filter_module_ptr> =
      const { std::cell::Cell::new(std::ptr::null()) };
    static OUTER_SAW: std::cell::Cell<usize> = const { std::cell::Cell::new(usize::MAX) };
  }

  struct ReentrantFilter {
    limit: std::cell::Cell<usize>,
  }
  impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for ReentrantFilter {
    fn on_data(
      &self,
      _envoy_filter: &mut ELF,
      _data_length: usize,
    ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
      self.limit.set(0);
      // Re-enter through the FFI trampoline, as Envoy does for `max_read_bytes`.
      let from_envoy = envoy_dynamic_module_on_listener_filter_get_max_read_bytes(
        std::ptr::null_mut(),
        FILTER_PTR.with(std::cell::Cell::get),
      );
      assert_eq!(from_envoy, 1);
      OUTER_SAW.set(self.limit.get());
      abi::envoy_dynamic_module_type_on_listener_filter_status::Continue
    }

    fn max_read_bytes(&self, _envoy_filter: &mut ELF) -> usize {
      self.limit.set(self.limit.get() + 1);
      self.limit.get()
    }
  }

  struct ReentrantFilterConfig;
  impl<ELF: EnvoyListenerFilter> ListenerFilterConfig<ELF> for ReentrantFilterConfig {
    fn new_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn ListenerFilter<ELF>> {
      Box::new(ReentrantFilter {
        limit: std::cell::Cell::new(usize::MAX),
      })
    }
  }

  let mut filter_config = ReentrantFilterConfig;
  let filter = listener::envoy_dynamic_module_on_listener_filter_new_impl(
    &mut EnvoyListenerFilterImpl {
      raw: std::ptr::null_mut(),
    },
    &mut filter_config,
  );
  FILTER_PTR.set(filter);

  assert_eq!(
    envoy_dynamic_module_on_listener_filter_on_data(std::ptr::null_mut(), filter, 4),
    abi::envoy_dynamic_module_type_on_listener_filter_status::Continue
  );
  envoy_dynamic_module_on_listener_filter_destroy(filter);

  // The nested hook's write, not the zero the outer hook stored before the call.
  assert_eq!(OUTER_SAW.with(std::cell::Cell::get), 1);
}

// =============================================================================
// Listener Filter Metrics FFI stubs for testing.
// =============================================================================

/// Tracks the metrics defined and manipulated by listener filter metrics stubs.
struct ListenerFilterMetricEntry {
  name: String,
  value: u64,
}

thread_local! {
  // Per thread, so tests running in parallel do not see each other's metrics.
  static LISTENER_FILTER_COUNTERS: std::cell::RefCell<Vec<ListenerFilterMetricEntry>> =
    const { std::cell::RefCell::new(Vec::new()) };
  static LISTENER_FILTER_GAUGES: std::cell::RefCell<Vec<ListenerFilterMetricEntry>> =
    const { std::cell::RefCell::new(Vec::new()) };
  static LISTENER_FILTER_HISTOGRAMS: std::cell::RefCell<Vec<ListenerFilterMetricEntry>> =
    const { std::cell::RefCell::new(Vec::new()) };
}

fn reset_listener_filter_metrics() {
  LISTENER_FILTER_COUNTERS.with_borrow_mut(Vec::clear);
  LISTENER_FILTER_GAUGES.with_borrow_mut(Vec::clear);
  LISTENER_FILTER_HISTOGRAMS.with_borrow_mut(Vec::clear);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_listener_filter_config_define_counter(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_listener_filter_config_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
  counter_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  let name_str = unsafe {
    std::str::from_utf8_unchecked(std::slice::from_raw_parts(
      name.ptr as *const u8,
      name.length,
    ))
  };
  let id = LISTENER_FILTER_COUNTERS.with_borrow_mut(|counters| {
    let id = counters.len();
    counters.push(ListenerFilterMetricEntry {
      name: name_str.to_string(),
      value: 0,
    });
    id
  });
  unsafe {
    *counter_id_ptr = id;
  }
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_listener_filter_increment_counter(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_listener_filter_envoy_ptr,
  id: usize,
  value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  LISTENER_FILTER_COUNTERS.with_borrow_mut(|counters| {
    if id >= counters.len() {
      return abi::envoy_dynamic_module_type_metrics_result::MetricNotFound;
    }
    counters[id].value += value;
    abi::envoy_dynamic_module_type_metrics_result::Success
  })
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_listener_filter_config_define_gauge(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_listener_filter_config_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
  gauge_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  let name_str = unsafe {
    std::str::from_utf8_unchecked(std::slice::from_raw_parts(
      name.ptr as *const u8,
      name.length,
    ))
  };
  let id = LISTENER_FILTER_GAUGES.with_borrow_mut(|gauges| {
    let id = gauges.len();
    gauges.push(ListenerFilterMetricEntry {
      name: name_str.to_string(),
      value: 0,
    });
    id
  });
  unsafe {
    *gauge_id_ptr = id;
  }
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_listener_filter_set_gauge(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_listener_filter_envoy_ptr,
  id: usize,
  value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  LISTENER_FILTER_GAUGES.with_borrow_mut(|gauges| {
    if id >= gauges.len() {
      return abi::envoy_dynamic_module_type_metrics_result::MetricNotFound;
    }
    gauges[id].value = value;
    abi::envoy_dynamic_module_type_metrics_result::Success
  })
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_listener_filter_increment_gauge(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_listener_filter_envoy_ptr,
  id: usize,
  value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  LISTENER_FILTER_GAUGES.with_borrow_mut(|gauges| {
    if id >= gauges.len() {
      return abi::envoy_dynamic_module_type_metrics_result::MetricNotFound;
    }
    gauges[id].value += value;
    abi::envoy_dynamic_module_type_metrics_result::Success
  })
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_listener_filter_decrement_gauge(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_listener_filter_envoy_ptr,
  id: usize,
  value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  LISTENER_FILTER_GAUGES.with_borrow_mut(|gauges| {
    if id >= gauges.len() {
      return abi::envoy_dynamic_module_type_metrics_result::MetricNotFound;
    }
    gauges[id].value = gauges[id].value.saturating_sub(value);
    abi::envoy_dynamic_module_type_metrics_result::Success
  })
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_listener_filter_config_define_histogram(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_listener_filter_config_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
  histogram_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  let name_str = unsafe {
    std::str::from_utf8_unchecked(std::slice::from_raw_parts(
      name.ptr as *const u8,
      name.length,
    ))
  };
  let id = LISTENER_FILTER_HISTOGRAMS.with_borrow_mut(|histograms| {
    let id = histograms.len();
    histograms.push(ListenerFilterMetricEntry {
      name: name_str.to_string(),
      value: 0,
    });
    id
  });
  unsafe {
    *histogram_id_ptr = id;
  }
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_listener_filter_record_histogram_value(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_listener_filter_envoy_ptr,
  id: usize,
  value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  LISTENER_FILTER_HISTOGRAMS.with_borrow_mut(|histograms| {
    if id >= histograms.len() {
      return abi::envoy_dynamic_module_type_metrics_result::MetricNotFound;
    }
    histograms[id].value = value;
    abi::envoy_dynamic_module_type_metrics_result::Success
  })
}

// =============================================================================
// Listener Filter Metrics Tests
// =============================================================================

#[test]
fn test_listener_filter_config_define_and_increment_counter() {
  reset_listener_filter_metrics();
  let mut config = EnvoyListenerFilterConfigImpl {
    raw: std::ptr::null_mut(),
  };

  let counter_id = config.define_counter("test_counter");
  assert!(counter_id.is_ok());
  let counter_id = counter_id.unwrap();

  // Verify the counter was registered with the correct name.
  LISTENER_FILTER_COUNTERS.with_borrow(|counters| {
    assert_eq!(1, counters.len());
    assert_eq!("test_counter", counters[0].name);
    assert_eq!(0, counters[0].value);
  });

  // Increment the counter via the filter.
  let filter = EnvoyListenerFilterImpl {
    raw: std::ptr::null_mut(),
  };
  let result = filter.increment_counter(counter_id, 5);
  assert!(result.is_ok());

  // Verify the counter value was incremented.
  LISTENER_FILTER_COUNTERS.with_borrow(|counters| {
    assert_eq!(5, counters[0].value);
  });

  // Increment again.
  let result = filter.increment_counter(counter_id, 3);
  assert!(result.is_ok());

  LISTENER_FILTER_COUNTERS.with_borrow(|counters| {
    assert_eq!(8, counters[0].value);
  });
}

#[test]
fn test_listener_filter_config_define_multiple_counters() {
  reset_listener_filter_metrics();
  let mut config = EnvoyListenerFilterConfigImpl {
    raw: std::ptr::null_mut(),
  };

  let id1 = config.define_counter("counter_a").unwrap();
  let id2 = config.define_counter("counter_b").unwrap();

  let filter = EnvoyListenerFilterImpl {
    raw: std::ptr::null_mut(),
  };
  filter.increment_counter(id1, 10).unwrap();
  filter.increment_counter(id2, 20).unwrap();

  LISTENER_FILTER_COUNTERS.with_borrow(|counters| {
    assert_eq!(2, counters.len());
    assert_eq!(10, counters[0].value);
    assert_eq!(20, counters[1].value);
  });
}

#[test]
fn test_listener_filter_counter_invalid_id() {
  reset_listener_filter_metrics();
  let filter = EnvoyListenerFilterImpl {
    raw: std::ptr::null_mut(),
  };

  // Incrementing a counter with an invalid ID should return an error.
  let result = filter.increment_counter(EnvoyCounterId(999), 1);
  assert!(result.is_err());
}

#[test]
fn test_listener_get_dynamic_metadata_string() {
  let mut mock = listener::MockEnvoyListenerFilter::new();
  mock
    .expect_get_dynamic_metadata_string()
    .withf(|namespace, key| namespace == "my.namespace" && key == "my_key")
    .returning(|_, _| Some(EnvoyBuffer::new(b"my_value")));
  assert_eq!(
    mock
      .get_dynamic_metadata_string("my.namespace", "my_key")
      .unwrap(),
    b"my_value"
  );
}

#[test]
fn test_listener_get_dynamic_metadata_string_none() {
  let mut mock = listener::MockEnvoyListenerFilter::new();
  mock
    .expect_get_dynamic_metadata_string()
    .returning(|_, _| None);
  assert!(mock.get_dynamic_metadata_string("missing", "key").is_none());
}

#[test]
fn test_listener_filter_config_define_and_manipulate_gauge() {
  reset_listener_filter_metrics();
  let mut config = EnvoyListenerFilterConfigImpl {
    raw: std::ptr::null_mut(),
  };

  let gauge_id = config.define_gauge("test_gauge").unwrap();

  let filter = EnvoyListenerFilterImpl {
    raw: std::ptr::null_mut(),
  };

  // Set gauge value.
  filter.set_gauge(gauge_id, 42).unwrap();
  LISTENER_FILTER_GAUGES.with_borrow(|gauges| {
    assert_eq!(42, gauges[0].value);
  });

  // Increase gauge.
  filter.increase_gauge(gauge_id, 8).unwrap();
  LISTENER_FILTER_GAUGES.with_borrow(|gauges| {
    assert_eq!(50, gauges[0].value);
  });

  // Decrease gauge.
  filter.decrease_gauge(gauge_id, 10).unwrap();
  LISTENER_FILTER_GAUGES.with_borrow(|gauges| {
    assert_eq!(40, gauges[0].value);
  });

  // Set gauge to a new value.
  filter.set_gauge(gauge_id, 0).unwrap();
  LISTENER_FILTER_GAUGES.with_borrow(|gauges| {
    assert_eq!(0, gauges[0].value);
  });
}

#[test]
fn test_listener_filter_gauge_invalid_id() {
  reset_listener_filter_metrics();
  let filter = EnvoyListenerFilterImpl {
    raw: std::ptr::null_mut(),
  };

  // All gauge operations with an invalid ID should return an error.
  assert!(filter.set_gauge(EnvoyGaugeId(999), 1).is_err());
  assert!(filter.increase_gauge(EnvoyGaugeId(999), 1).is_err());
  assert!(filter.decrease_gauge(EnvoyGaugeId(999), 1).is_err());
}

#[test]
fn test_listener_filter_gauge_decrease_saturates_at_zero() {
  reset_listener_filter_metrics();
  let mut config = EnvoyListenerFilterConfigImpl {
    raw: std::ptr::null_mut(),
  };

  let gauge_id = config.define_gauge("saturating_gauge").unwrap();

  let filter = EnvoyListenerFilterImpl {
    raw: std::ptr::null_mut(),
  };

  // Set gauge to 5 and decrease by 10 - should saturate at 0.
  filter.set_gauge(gauge_id, 5).unwrap();
  filter.decrease_gauge(gauge_id, 10).unwrap();
  LISTENER_FILTER_GAUGES.with_borrow(|gauges| {
    assert_eq!(0, gauges[0].value);
  });
}

#[test]
fn test_listener_filter_config_define_and_record_histogram() {
  reset_listener_filter_metrics();
  let mut config = EnvoyListenerFilterConfigImpl {
    raw: std::ptr::null_mut(),
  };

  let histogram_id = config.define_histogram("test_histogram").unwrap();

  let filter = EnvoyListenerFilterImpl {
    raw: std::ptr::null_mut(),
  };

  // Record a value in the histogram.
  filter.record_histogram_value(histogram_id, 100).unwrap();
  LISTENER_FILTER_HISTOGRAMS.with_borrow(|histograms| {
    assert_eq!(100, histograms[0].value);
  });

  // Record another value.
  filter.record_histogram_value(histogram_id, 250).unwrap();
  LISTENER_FILTER_HISTOGRAMS.with_borrow(|histograms| {
    assert_eq!(250, histograms[0].value);
  });
}

#[test]
fn test_listener_filter_histogram_invalid_id() {
  reset_listener_filter_metrics();
  let filter = EnvoyListenerFilterImpl {
    raw: std::ptr::null_mut(),
  };

  // Recording a histogram value with an invalid ID should return an error.
  let result = filter.record_histogram_value(EnvoyHistogramId(999), 1);
  assert!(result.is_err());
}

#[test]
fn test_listener_filter_define_all_metric_types() {
  reset_listener_filter_metrics();
  let mut config = EnvoyListenerFilterConfigImpl {
    raw: std::ptr::null_mut(),
  };

  // Define one of each metric type.
  let counter_id = config.define_counter("my_counter").unwrap();
  let gauge_id = config.define_gauge("my_gauge").unwrap();
  let histogram_id = config.define_histogram("my_histogram").unwrap();

  let filter = EnvoyListenerFilterImpl {
    raw: std::ptr::null_mut(),
  };

  // Exercise all metric types.
  filter.increment_counter(counter_id, 1).unwrap();
  filter.set_gauge(gauge_id, 42).unwrap();
  filter.record_histogram_value(histogram_id, 100).unwrap();

  // Verify all values.
  LISTENER_FILTER_COUNTERS.with_borrow(|counters| {
    assert_eq!(1, counters[0].value);
    assert_eq!("my_counter", counters[0].name);
  });
  LISTENER_FILTER_GAUGES.with_borrow(|gauges| {
    assert_eq!(42, gauges[0].value);
    assert_eq!("my_gauge", gauges[0].name);
  });
  LISTENER_FILTER_HISTOGRAMS.with_borrow(|histograms| {
    assert_eq!(100, histograms[0].value);
    assert_eq!("my_histogram", histograms[0].name);
  });
}

// =============================================================================
// Network Filter Tests
// =============================================================================

#[test]
fn test_envoy_dynamic_module_on_network_filter_config_new_impl() {
  struct TestNetworkFilterConfig;
  impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for TestNetworkFilterConfig {
    fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
      Box::new(TestNetworkFilter)
    }
  }

  struct TestNetworkFilter;
  impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for TestNetworkFilter {}

  let mut envoy_filter_config = EnvoyNetworkFilterConfigImpl {
    raw: std::ptr::null_mut(),
  };
  let mut new_fn: NewNetworkFilterConfigFunction<
    EnvoyNetworkFilterConfigImpl,
    EnvoyNetworkFilterImpl,
  > = |_, _, _| Some(Box::new(TestNetworkFilterConfig));
  let result = network::init_network_filter_config(
    &mut envoy_filter_config,
    "test_name",
    b"test_config",
    &new_fn,
  );
  assert!(!result.is_null());

  unsafe {
    envoy_dynamic_module_on_network_filter_config_destroy(result);
  }

  // None should result in null pointer.
  new_fn = |_, _, _| None;
  let result = network::init_network_filter_config(
    &mut envoy_filter_config,
    "test_name",
    b"test_config",
    &new_fn,
  );
  assert!(result.is_null());
}

#[test]
fn test_envoy_dynamic_module_on_network_filter_config_destroy() {
  static DROPPED: AtomicBool = AtomicBool::new(false);
  struct TestNetworkFilterConfig;
  impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for TestNetworkFilterConfig {
    fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
      Box::new(TestNetworkFilter)
    }
  }
  impl Drop for TestNetworkFilterConfig {
    fn drop(&mut self) {
      DROPPED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  struct TestNetworkFilter;
  impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for TestNetworkFilter {}

  let new_fn: NewNetworkFilterConfigFunction<EnvoyNetworkFilterConfigImpl, EnvoyNetworkFilterImpl> =
    |_, _, _| Some(Box::new(TestNetworkFilterConfig));
  let config_ptr = network::init_network_filter_config(
    &mut EnvoyNetworkFilterConfigImpl {
      raw: std::ptr::null_mut(),
    },
    "test_name",
    b"test_config",
    &new_fn,
  );

  unsafe {
    envoy_dynamic_module_on_network_filter_config_destroy(config_ptr);
  }
  // Now that the drop is called, DROPPED must be set to true.
  assert!(DROPPED.load(std::sync::atomic::Ordering::SeqCst));
}

// Recorded state of the network filter config timer stubs. The timer pointer is a fixed address
// that the stubs never dereference.
static MOCK_CONFIG_TIMER_DELAY_MS: std::sync::atomic::AtomicU64 =
  std::sync::atomic::AtomicU64::new(0);
static MOCK_CONFIG_TIMER_ENABLED: AtomicBool = AtomicBool::new(false);
static MOCK_CONFIG_TIMER_DELETED: AtomicBool = AtomicBool::new(false);
static MOCK_CONFIG_TIMER_BYTE: u8 = 0;
static CONFIG_TIMER_TEST_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

fn reset_config_timer_mocks() {
  MOCK_CONFIG_TIMER_DELAY_MS.store(0, std::sync::atomic::Ordering::SeqCst);
  MOCK_CONFIG_TIMER_ENABLED.store(false, std::sync::atomic::Ordering::SeqCst);
  MOCK_CONFIG_TIMER_DELETED.store(false, std::sync::atomic::Ordering::SeqCst);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_config_timer_new(
  _filter_config_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_config_envoy_ptr,
) -> abi::envoy_dynamic_module_type_network_filter_config_timer_module_ptr {
  &MOCK_CONFIG_TIMER_BYTE as *const u8 as *mut std::ffi::c_void
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_config_timer_enable(
  _timer_ptr: abi::envoy_dynamic_module_type_network_filter_config_timer_module_ptr,
  delay_milliseconds: u64,
) {
  MOCK_CONFIG_TIMER_DELAY_MS.store(delay_milliseconds, std::sync::atomic::Ordering::SeqCst);
  MOCK_CONFIG_TIMER_ENABLED.store(true, std::sync::atomic::Ordering::SeqCst);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_config_timer_disable(
  _timer_ptr: abi::envoy_dynamic_module_type_network_filter_config_timer_module_ptr,
) {
  MOCK_CONFIG_TIMER_ENABLED.store(false, std::sync::atomic::Ordering::SeqCst);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_config_timer_enabled(
  _timer_ptr: abi::envoy_dynamic_module_type_network_filter_config_timer_module_ptr,
) -> bool {
  MOCK_CONFIG_TIMER_ENABLED.load(std::sync::atomic::Ordering::SeqCst)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_config_timer_delete(
  _timer_ptr: abi::envoy_dynamic_module_type_network_filter_config_timer_module_ptr,
) {
  MOCK_CONFIG_TIMER_DELETED.store(true, std::sync::atomic::Ordering::SeqCst);
}

#[test]
fn test_network_filter_config_new_timer_enable_disable_drop() {
  let _guard = CONFIG_TIMER_TEST_LOCK
    .lock()
    .unwrap_or_else(|e| e.into_inner());
  reset_config_timer_mocks();
  let config = EnvoyNetworkFilterConfigImpl {
    raw: std::ptr::null_mut(),
  };
  let timer = config.new_timer();
  assert_ne!(timer.id(), 0);
  assert!(!timer.enabled());
  timer.enable(std::time::Duration::from_millis(250));
  assert!(timer.enabled());
  assert_eq!(
    MOCK_CONFIG_TIMER_DELAY_MS.load(std::sync::atomic::Ordering::SeqCst),
    250
  );
  timer.disable();
  assert!(!timer.enabled());
  assert!(!MOCK_CONFIG_TIMER_DELETED.load(std::sync::atomic::Ordering::SeqCst));
  drop(timer);
  assert!(MOCK_CONFIG_TIMER_DELETED.load(std::sync::atomic::Ordering::SeqCst));
  reset_config_timer_mocks();
}

#[test]
fn test_network_filter_config_timer_enable_saturates_huge_delay() {
  let _guard = CONFIG_TIMER_TEST_LOCK
    .lock()
    .unwrap_or_else(|e| e.into_inner());
  reset_config_timer_mocks();
  let config = EnvoyNetworkFilterConfigImpl {
    raw: std::ptr::null_mut(),
  };
  let timer = config.new_timer();
  timer.enable(std::time::Duration::from_secs(u64::MAX));
  assert_eq!(
    MOCK_CONFIG_TIMER_DELAY_MS.load(std::sync::atomic::Ordering::SeqCst),
    u64::MAX
  );
  drop(timer);
  reset_config_timer_mocks();
}

#[test]
fn test_network_filter_config_timer_fired_callback() {
  let _guard = CONFIG_TIMER_TEST_LOCK
    .lock()
    .unwrap_or_else(|e| e.into_inner());
  reset_config_timer_mocks();
  static FIRED_TIMER_ID: AtomicUsize = AtomicUsize::new(0);
  static FIRED_CONFIG_ENVOY_PTR: AtomicUsize = AtomicUsize::new(0);
  struct TestNetworkFilterConfig;
  impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for TestNetworkFilterConfig {
    fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
      Box::new(TestNetworkFilter)
    }

    fn on_config_timer_fired(
      &self,
      envoy_config: &mut EnvoyNetworkFilterConfigImpl,
      timer: &dyn EnvoyNetworkFilterConfigTimer,
    ) {
      FIRED_CONFIG_ENVOY_PTR.store(
        envoy_config.raw as usize,
        std::sync::atomic::Ordering::SeqCst,
      );
      FIRED_TIMER_ID.store(timer.id(), std::sync::atomic::Ordering::SeqCst);
      // Re-arming through the non-owning reference keeps the timer periodic.
      timer.enable(std::time::Duration::from_millis(40));
    }
  }
  struct TestNetworkFilter;
  impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for TestNetworkFilter {}

  let new_fn: NewNetworkFilterConfigFunction<EnvoyNetworkFilterConfigImpl, EnvoyNetworkFilterImpl> =
    |_, _, _| Some(Box::new(TestNetworkFilterConfig));
  let config_ptr = network::init_network_filter_config(
    &mut EnvoyNetworkFilterConfigImpl {
      raw: std::ptr::null_mut(),
    },
    "test_name",
    b"test_config",
    &new_fn,
  );
  let timer_ptr = &MOCK_CONFIG_TIMER_BYTE as *const u8 as *mut std::ffi::c_void;
  let config_envoy_ptr = 0x1234usize as *mut std::ffi::c_void;
  envoy_dynamic_module_on_network_filter_config_timer_fired(
    config_envoy_ptr,
    config_ptr,
    timer_ptr,
  );
  assert_eq!(
    FIRED_TIMER_ID.load(std::sync::atomic::Ordering::SeqCst),
    timer_ptr as usize
  );
  // The hook gets the Envoy config handle, so it can emit metrics or create timers.
  assert_eq!(
    FIRED_CONFIG_ENVOY_PTR.load(std::sync::atomic::Ordering::SeqCst),
    config_envoy_ptr as usize
  );
  assert!(MOCK_CONFIG_TIMER_ENABLED.load(std::sync::atomic::Ordering::SeqCst));
  assert_eq!(
    MOCK_CONFIG_TIMER_DELAY_MS.load(std::sync::atomic::Ordering::SeqCst),
    40
  );
  // The non-owning reference must not delete the timer.
  assert!(!MOCK_CONFIG_TIMER_DELETED.load(std::sync::atomic::Ordering::SeqCst));
  unsafe {
    envoy_dynamic_module_on_network_filter_config_destroy(config_ptr);
  }
  reset_config_timer_mocks();
}

#[test]
fn test_network_filter_config_timer_fired_default_is_noop() {
  struct TestNetworkFilterConfig;
  impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for TestNetworkFilterConfig {
    fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
      Box::new(TestNetworkFilter)
    }
  }
  struct TestNetworkFilter;
  impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for TestNetworkFilter {}

  let new_fn: NewNetworkFilterConfigFunction<EnvoyNetworkFilterConfigImpl, EnvoyNetworkFilterImpl> =
    |_, _, _| Some(Box::new(TestNetworkFilterConfig));
  let config_ptr = network::init_network_filter_config(
    &mut EnvoyNetworkFilterConfigImpl {
      raw: std::ptr::null_mut(),
    },
    "test_name",
    b"test_config",
    &new_fn,
  );
  envoy_dynamic_module_on_network_filter_config_timer_fired(
    std::ptr::null_mut(),
    config_ptr,
    std::ptr::null_mut(),
  );
  unsafe {
    envoy_dynamic_module_on_network_filter_config_destroy(config_ptr);
  }
}

#[test]
fn test_envoy_dynamic_module_on_network_filter_new_destroy() {
  static DROPPED: AtomicBool = AtomicBool::new(false);
  struct TestNetworkFilterConfig;
  impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for TestNetworkFilterConfig {
    fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
      Box::new(TestNetworkFilter)
    }
  }

  struct TestNetworkFilter;
  impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for TestNetworkFilter {}
  impl Drop for TestNetworkFilter {
    fn drop(&mut self) {
      DROPPED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let mut filter_config = TestNetworkFilterConfig;
  let result = network::envoy_dynamic_module_on_network_filter_new_impl(
    &mut EnvoyNetworkFilterImpl {
      raw: std::ptr::null_mut(),
    },
    &mut filter_config,
  );
  assert!(!result.is_null());

  envoy_dynamic_module_on_network_filter_destroy(result);

  assert!(DROPPED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_envoy_dynamic_module_on_network_filter_callbacks() {
  struct TestNetworkFilterConfig;
  impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for TestNetworkFilterConfig {
    fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
      Box::new(TestNetworkFilter)
    }
  }

  static ON_NEW_CONNECTION_CALLED: AtomicBool = AtomicBool::new(false);
  static ON_READ_CALLED: AtomicBool = AtomicBool::new(false);
  static ON_WRITE_CALLED: AtomicBool = AtomicBool::new(false);
  static ON_EVENT_CALLED: AtomicBool = AtomicBool::new(false);

  struct TestNetworkFilter;
  impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for TestNetworkFilter {
    fn on_new_connection(
      &self,
      _envoy_filter: &mut ENF,
    ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
      ON_NEW_CONNECTION_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
      abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
    }

    fn on_read(
      &self,
      _envoy_filter: &mut ENF,
      _data_length: usize,
      _end_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
      ON_READ_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
      abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
    }

    fn on_write(
      &self,
      _envoy_filter: &mut ENF,
      _data_length: usize,
      _end_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
      ON_WRITE_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
      abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
    }

    fn on_event(
      &self,
      _envoy_filter: &mut ENF,
      _event: abi::envoy_dynamic_module_type_network_connection_event,
    ) {
      ON_EVENT_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let mut filter_config = TestNetworkFilterConfig;
  let filter = network::envoy_dynamic_module_on_network_filter_new_impl(
    &mut EnvoyNetworkFilterImpl {
      raw: std::ptr::null_mut(),
    },
    &mut filter_config,
  );

  assert_eq!(
    envoy_dynamic_module_on_network_filter_new_connection(std::ptr::null_mut(), filter),
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  );
  assert_eq!(
    envoy_dynamic_module_on_network_filter_read(std::ptr::null_mut(), filter, 100, false),
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  );
  assert_eq!(
    envoy_dynamic_module_on_network_filter_write(std::ptr::null_mut(), filter, 100, false),
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  );
  envoy_dynamic_module_on_network_filter_event(
    std::ptr::null_mut(),
    filter,
    abi::envoy_dynamic_module_type_network_connection_event::RemoteClose,
  );
  envoy_dynamic_module_on_network_filter_destroy(filter);

  assert!(ON_NEW_CONNECTION_CALLED.load(std::sync::atomic::Ordering::SeqCst));
  assert!(ON_READ_CALLED.load(std::sync::atomic::Ordering::SeqCst));
  assert!(ON_WRITE_CALLED.load(std::sync::atomic::Ordering::SeqCst));
  assert!(ON_EVENT_CALLED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
// Envoy calls `on_event` on a network filter from inside another hook when the module closes the
// connection with an aborting close type, and `on_write` the same way when the module writes,
// since the write runs the filter chain from the first filter. Both trampolines then hold a
// reference to the same module filter at once, so the hooks take a shared reference and the
// filter keeps what they change in cells. The trait signature is what keeps this sound. Miri
// reports undefined behavior for the same nesting on the original `&mut self` signature, and
// none here.
fn test_network_filter_hook_reentered_from_another_hook() {
  thread_local! {
    static FILTER_PTR: std::cell::Cell<abi::envoy_dynamic_module_type_network_filter_module_ptr> =
      const { std::cell::Cell::new(std::ptr::null()) };
  }

  struct NestedConfig;
  impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for NestedConfig {
    fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
      Box::new(NestedFilter {
        state: std::cell::Cell::new(0),
      })
    }
  }

  // The hooks below pass a null Envoy pointer, so the filter must never call back into Envoy.
  struct NestedFilter {
    state: std::cell::Cell<u32>,
  }
  impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for NestedFilter {
    fn on_new_connection(
      &self,
      _envoy_filter: &mut ENF,
    ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
      self.state.set(1);
      // Envoy's re-entry, as `write` triggers it through the filter chain.
      let status = envoy_dynamic_module_on_network_filter_write(
        std::ptr::null_mut(),
        FILTER_PTR.with(std::cell::Cell::get),
        100,
        false,
      );
      assert_eq!(
        status,
        abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
      );
      // The nested hook's change is visible here.
      assert_eq!(self.state.get(), 2);
      // And the event that an aborting `close` raises before it returns.
      envoy_dynamic_module_on_network_filter_event(
        std::ptr::null_mut(),
        FILTER_PTR.with(std::cell::Cell::get),
        abi::envoy_dynamic_module_type_network_connection_event::LocalClose,
      );
      assert_eq!(self.state.get(), 3);
      self.state.set(4);
      abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
    }

    fn on_write(
      &self,
      _envoy_filter: &mut ENF,
      _data_length: usize,
      _end_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
      assert_eq!(self.state.get(), 1);
      self.state.set(2);
      abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
    }

    fn on_event(
      &self,
      _envoy_filter: &mut ENF,
      _event: abi::envoy_dynamic_module_type_network_connection_event,
    ) {
      assert_eq!(self.state.get(), 2);
      self.state.set(3);
    }
  }

  let filter_config = NestedConfig;
  let filter = network::envoy_dynamic_module_on_network_filter_new_impl(
    &mut EnvoyNetworkFilterImpl {
      raw: std::ptr::null_mut(),
    },
    &filter_config,
  );
  FILTER_PTR.with(|ptr| ptr.set(filter));

  assert_eq!(
    envoy_dynamic_module_on_network_filter_new_connection(std::ptr::null_mut(), filter),
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  );
  envoy_dynamic_module_on_network_filter_destroy(filter);
}

// =============================================================================
// Socket option FFI stubs for testing.
// =============================================================================

#[derive(Clone)]
struct StoredOption {
  level: i64,
  name: i64,
  state: abi::envoy_dynamic_module_type_socket_option_state,
  value: Option<Vec<u8>>,
  int_value: Option<i64>,
}

thread_local! {
  // Per thread, so tests running in parallel do not see each other's socket options.
  static STORED_OPTIONS: std::cell::RefCell<Vec<StoredOption>> =
    const { std::cell::RefCell::new(Vec::new()) };
}

fn reset_socket_options() {
  STORED_OPTIONS.with_borrow_mut(Vec::clear);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_set_socket_option_int(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  level: i64,
  name: i64,
  state: abi::envoy_dynamic_module_type_socket_option_state,
  value: i64,
) -> bool {
  STORED_OPTIONS.with_borrow_mut(|options| {
    options.push(StoredOption {
      level,
      name,
      state,
      value: None,
      int_value: Some(value),
    });
  });
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_set_socket_option_bytes(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  level: i64,
  name: i64,
  state: abi::envoy_dynamic_module_type_socket_option_state,
  value: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  let slice = unsafe { std::slice::from_raw_parts(value.ptr as *const u8, value.length) };
  STORED_OPTIONS.with_borrow_mut(|options| {
    options.push(StoredOption {
      level,
      name,
      state,
      value: Some(slice.to_vec()),
      int_value: None,
    });
  });
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_get_socket_option_int(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  level: i64,
  name: i64,
  state: abi::envoy_dynamic_module_type_socket_option_state,
  value_out: *mut i64,
) -> bool {
  STORED_OPTIONS.with_borrow(|options| {
    options.iter().any(|opt| {
      if opt.level == level && opt.name == name && opt.state == state {
        if let Some(v) = opt.int_value {
          if !value_out.is_null() {
            unsafe {
              *value_out = v;
            }
          }
          return true;
        }
      }
      false
    })
  })
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_get_socket_option_bytes(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  level: i64,
  name: i64,
  state: abi::envoy_dynamic_module_type_socket_option_state,
  value_out: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  STORED_OPTIONS.with_borrow(|options| {
    options.iter().any(|opt| {
      if opt.level == level && opt.name == name && opt.state == state {
        if let Some(ref bytes) = opt.value {
          if !value_out.is_null() {
            unsafe {
              (*value_out).ptr = bytes.as_ptr() as *const _;
              (*value_out).length = bytes.len();
            }
          }
          return true;
        }
      }
      false
    })
  })
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_get_socket_options_size(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
) -> usize {
  STORED_OPTIONS.with_borrow(Vec::len)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_get_socket_options(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  options_out: *mut abi::envoy_dynamic_module_type_socket_option,
) {
  if options_out.is_null() {
    return;
  }
  STORED_OPTIONS.with_borrow(|options| {
    let mut written = 0usize;
    for opt in options.iter() {
      unsafe {
        let out = options_out.add(written);
        (*out).level = opt.level;
        (*out).name = opt.name;
        (*out).state = opt.state;
        match opt.int_value {
          Some(v) => {
            (*out).value_type = abi::envoy_dynamic_module_type_socket_option_value_type::Int;
            (*out).int_value = v;
            (*out).byte_value.ptr = std::ptr::null();
            (*out).byte_value.length = 0;
          },
          None => {
            (*out).value_type = abi::envoy_dynamic_module_type_socket_option_value_type::Bytes;
            if let Some(ref bytes) = opt.value {
              (*out).byte_value.ptr = bytes.as_ptr() as *const _;
              (*out).byte_value.length = bytes.len();
            } else {
              (*out).byte_value.ptr = std::ptr::null();
              (*out).byte_value.length = 0;
            }
            (*out).int_value = 0;
          },
        }
      }
      written += 1;
    }
  })
}

#[test]
fn test_socket_option_int_round_trip() {
  reset_socket_options();
  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  filter.set_socket_option_int(
    1,
    2,
    abi::envoy_dynamic_module_type_socket_option_state::Prebind,
    42,
  );
  let value = filter.get_socket_option_int(
    1,
    2,
    abi::envoy_dynamic_module_type_socket_option_state::Prebind,
  );
  assert_eq!(Some(42), value);
}

#[test]
fn test_socket_option_bytes_round_trip() {
  reset_socket_options();
  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  filter.set_socket_option_bytes(
    3,
    4,
    abi::envoy_dynamic_module_type_socket_option_state::Bound,
    b"bytes-val",
  );
  let value = filter.get_socket_option_bytes(
    3,
    4,
    abi::envoy_dynamic_module_type_socket_option_state::Bound,
  );
  assert_eq!(Some(b"bytes-val".to_vec()), value);
}

#[test]
fn test_socket_option_list() {
  reset_socket_options();
  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  filter.set_socket_option_int(
    5,
    6,
    abi::envoy_dynamic_module_type_socket_option_state::Prebind,
    11,
  );
  filter.set_socket_option_bytes(
    7,
    8,
    abi::envoy_dynamic_module_type_socket_option_state::Listening,
    b"data",
  );

  let options = filter.get_socket_options();
  assert_eq!(2, options.len());
  match &options[0].value {
    SocketOptionValue::Int(v) => assert_eq!(&11, v),
    _ => panic!("expected int"),
  }
  match &options[1].value {
    SocketOptionValue::Bytes(bytes) => assert_eq!(b"data".to_vec(), *bytes),
    _ => panic!("expected bytes"),
  }
}

// =============================================================================
// UDP Listener Filter Tests
// =============================================================================

#[test]
fn test_envoy_dynamic_module_on_udp_listener_filter_config_new_impl() {
  struct TestUdpListenerFilterConfig;
  impl<ELF: EnvoyUdpListenerFilter> UdpListenerFilterConfig<ELF> for TestUdpListenerFilterConfig {
    fn new_udp_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn UdpListenerFilter<ELF>> {
      Box::new(TestUdpListenerFilter)
    }
  }

  struct TestUdpListenerFilter;
  impl<ELF: EnvoyUdpListenerFilter> UdpListenerFilter<ELF> for TestUdpListenerFilter {}

  let mut envoy_filter_config = EnvoyUdpListenerFilterConfigImpl {
    raw: std::ptr::null_mut(),
  };
  let mut new_fn: NewUdpListenerFilterConfigFunction<
    EnvoyUdpListenerFilterConfigImpl,
    EnvoyUdpListenerFilterImpl,
  > = |_, _, _| Some(Box::new(TestUdpListenerFilterConfig));
  let result = udp_listener::init_udp_listener_filter_config(
    &mut envoy_filter_config,
    "test_name",
    b"test_config",
    &new_fn,
  );
  assert!(!result.is_null());

  unsafe {
    envoy_dynamic_module_on_udp_listener_filter_config_destroy(result);
  }

  // None should result in null pointer.
  new_fn = |_, _, _| None;
  let result = udp_listener::init_udp_listener_filter_config(
    &mut envoy_filter_config,
    "test_name",
    b"test_config",
    &new_fn,
  );
  assert!(result.is_null());
}

#[test]
fn test_envoy_dynamic_module_on_udp_listener_filter_config_destroy() {
  static DROPPED: AtomicBool = AtomicBool::new(false);
  struct TestUdpListenerFilterConfig;
  impl<ELF: EnvoyUdpListenerFilter> UdpListenerFilterConfig<ELF> for TestUdpListenerFilterConfig {
    fn new_udp_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn UdpListenerFilter<ELF>> {
      Box::new(TestUdpListenerFilter)
    }
  }
  impl Drop for TestUdpListenerFilterConfig {
    fn drop(&mut self) {
      DROPPED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  struct TestUdpListenerFilter;
  impl<ELF: EnvoyUdpListenerFilter> UdpListenerFilter<ELF> for TestUdpListenerFilter {}

  let new_fn: NewUdpListenerFilterConfigFunction<
    EnvoyUdpListenerFilterConfigImpl,
    EnvoyUdpListenerFilterImpl,
  > = |_, _, _| Some(Box::new(TestUdpListenerFilterConfig));
  let config_ptr = udp_listener::init_udp_listener_filter_config(
    &mut EnvoyUdpListenerFilterConfigImpl {
      raw: std::ptr::null_mut(),
    },
    "test_name",
    b"test_config",
    &new_fn,
  );

  unsafe {
    envoy_dynamic_module_on_udp_listener_filter_config_destroy(config_ptr);
  }
  // Now that the drop is called, DROPPED must be set to true.
  assert!(DROPPED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_envoy_dynamic_module_on_udp_listener_filter_new_destroy() {
  static DROPPED: AtomicBool = AtomicBool::new(false);
  struct TestUdpListenerFilterConfig;
  impl<ELF: EnvoyUdpListenerFilter> UdpListenerFilterConfig<ELF> for TestUdpListenerFilterConfig {
    fn new_udp_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn UdpListenerFilter<ELF>> {
      Box::new(TestUdpListenerFilter)
    }
  }

  struct TestUdpListenerFilter;
  impl<ELF: EnvoyUdpListenerFilter> UdpListenerFilter<ELF> for TestUdpListenerFilter {}
  impl Drop for TestUdpListenerFilter {
    fn drop(&mut self) {
      DROPPED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let mut filter_config = TestUdpListenerFilterConfig;
  let result = udp_listener::envoy_dynamic_module_on_udp_listener_filter_new_impl(
    &mut EnvoyUdpListenerFilterImpl {
      raw: std::ptr::null_mut(),
    },
    &mut filter_config,
  );
  assert!(!result.is_null());

  envoy_dynamic_module_on_udp_listener_filter_destroy(result);

  assert!(DROPPED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_envoy_dynamic_module_on_udp_listener_filter_callbacks() {
  struct TestUdpListenerFilterConfig;
  impl<ELF: EnvoyUdpListenerFilter> UdpListenerFilterConfig<ELF> for TestUdpListenerFilterConfig {
    fn new_udp_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn UdpListenerFilter<ELF>> {
      Box::new(TestUdpListenerFilter)
    }
  }

  static ON_DATA_CALLED: AtomicBool = AtomicBool::new(false);

  struct TestUdpListenerFilter;
  impl<ELF: EnvoyUdpListenerFilter> UdpListenerFilter<ELF> for TestUdpListenerFilter {
    fn on_data(
      &mut self,
      _envoy_filter: &mut ELF,
    ) -> abi::envoy_dynamic_module_type_on_udp_listener_filter_status {
      ON_DATA_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
      abi::envoy_dynamic_module_type_on_udp_listener_filter_status::Continue
    }
  }

  let mut filter_config = TestUdpListenerFilterConfig;
  let filter = udp_listener::envoy_dynamic_module_on_udp_listener_filter_new_impl(
    &mut EnvoyUdpListenerFilterImpl {
      raw: std::ptr::null_mut(),
    },
    &mut filter_config,
  );

  assert_eq!(
    envoy_dynamic_module_on_udp_listener_filter_on_data(std::ptr::null_mut(), filter),
    abi::envoy_dynamic_module_type_on_udp_listener_filter_status::Continue
  );
  envoy_dynamic_module_on_udp_listener_filter_destroy(filter);

  assert!(ON_DATA_CALLED.load(std::sync::atomic::Ordering::SeqCst));
}

// =============================================================================
// Cluster Host Count FFI stubs and tests.
// =============================================================================

struct MockClusterHostCount {
  total: usize,
  healthy: usize,
  degraded: usize,
}

thread_local! {
  // Per thread, so tests running in parallel do not see each other's host counts.
  static MOCK_CLUSTER_HOST_COUNT: std::cell::RefCell<Option<MockClusterHostCount>> =
    const { std::cell::RefCell::new(None) };
}

fn reset_cluster_host_count_mock() {
  MOCK_CLUSTER_HOST_COUNT.set(None);
}

fn set_cluster_host_count_mock(count: MockClusterHostCount) {
  MOCK_CLUSTER_HOST_COUNT.set(Some(count));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_get_cluster_host_count(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  _cluster_name: abi::envoy_dynamic_module_type_module_buffer,
  _priority: u32,
  total_count: *mut usize,
  healthy_count: *mut usize,
  degraded_count: *mut usize,
) -> bool {
  MOCK_CLUSTER_HOST_COUNT.with_borrow(|mock| match mock {
    Some(count) => {
      if !total_count.is_null() {
        unsafe {
          *total_count = count.total;
        }
      }
      if !healthy_count.is_null() {
        unsafe {
          *healthy_count = count.healthy;
        }
      }
      if !degraded_count.is_null() {
        unsafe {
          *degraded_count = count.degraded;
        }
      }
      true
    },
    None => false,
  })
}

#[test]
fn test_get_cluster_host_count_success() {
  reset_cluster_host_count_mock();
  set_cluster_host_count_mock(MockClusterHostCount {
    total: 10,
    healthy: 8,
    degraded: 1,
  });

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  let result = filter.get_cluster_host_count("test_cluster", 0);
  assert!(result.is_some());
  let count = result.unwrap();
  assert_eq!(count.total, 10);
  assert_eq!(count.healthy, 8);
  assert_eq!(count.degraded, 1);
}

#[test]
fn test_get_cluster_host_count_not_found() {
  reset_cluster_host_count_mock();

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  let result = filter.get_cluster_host_count("nonexistent_cluster", 0);
  assert!(result.is_none());
}

// =============================================================================
// Upstream Host Access and StartTLS FFI stubs for testing.
// =============================================================================

#[derive(Clone, Default)]
struct MockUpstreamHost {
  address: Option<String>,
  port: u32,
  hostname: Option<String>,
  cluster_name: Option<String>,
}

thread_local! {
  // Per thread, so tests running in parallel do not see each other's upstream host.
  static MOCK_UPSTREAM_HOST: std::cell::RefCell<Option<MockUpstreamHost>> =
    const { std::cell::RefCell::new(None) };
  static MOCK_UPSTREAM_CONNECTION_ID: std::cell::Cell<u64> = const { std::cell::Cell::new(0) };
  static MOCK_START_TLS_RESULT: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

fn reset_upstream_host_mock() {
  MOCK_UPSTREAM_HOST.set(None);
  MOCK_UPSTREAM_CONNECTION_ID.set(0);
  MOCK_START_TLS_RESULT.set(false);
}

fn set_upstream_host_mock(host: MockUpstreamHost) {
  MOCK_UPSTREAM_HOST.set(Some(host));
}

fn set_start_tls_result(result: bool) {
  MOCK_START_TLS_RESULT.set(result);
}

// Keep a buffer for the address string to ensure it remains valid.
thread_local! {
  static MOCK_ADDRESS_BUFFER: std::cell::RefCell<String> =
    const { std::cell::RefCell::new(String::new()) };
  static MOCK_HOSTNAME_BUFFER: std::cell::RefCell<String> =
    const { std::cell::RefCell::new(String::new()) };
  static MOCK_CLUSTER_BUFFER: std::cell::RefCell<String> =
    const { std::cell::RefCell::new(String::new()) };
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_get_upstream_host_address(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  address_out: *mut abi::envoy_dynamic_module_type_envoy_buffer,
  port_out: *mut u32,
) -> bool {
  let mock = MOCK_UPSTREAM_HOST.with_borrow(Clone::clone);
  match &mock {
    Some(host) => match &host.address {
      Some(addr) => {
        // Store address in static buffer to maintain lifetime.
        MOCK_ADDRESS_BUFFER.with_borrow_mut(|buf| {
          *buf = addr.clone();
          unsafe {
            (*address_out).ptr = buf.as_ptr() as *const _;
            (*address_out).length = buf.len();
            *port_out = host.port;
          }
        });
        true
      },
      None => {
        unsafe {
          (*address_out).ptr = std::ptr::null();
          (*address_out).length = 0;
          *port_out = 0;
        }
        false
      },
    },
    None => {
      unsafe {
        (*address_out).ptr = std::ptr::null();
        (*address_out).length = 0;
        *port_out = 0;
      }
      false
    },
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_get_upstream_host_hostname(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  hostname_out: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  let mock = MOCK_UPSTREAM_HOST.with_borrow(Clone::clone);
  match &mock {
    Some(host) => match &host.hostname {
      Some(hostname) if !hostname.is_empty() => {
        // Store hostname in static buffer to maintain lifetime.
        MOCK_HOSTNAME_BUFFER.with_borrow_mut(|buf| {
          *buf = hostname.clone();
          unsafe {
            (*hostname_out).ptr = buf.as_ptr() as *const _;
            (*hostname_out).length = buf.len();
          }
        });
        true
      },
      _ => {
        unsafe {
          (*hostname_out).ptr = std::ptr::null();
          (*hostname_out).length = 0;
        }
        false
      },
    },
    None => {
      unsafe {
        (*hostname_out).ptr = std::ptr::null();
        (*hostname_out).length = 0;
      }
      false
    },
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_get_upstream_host_cluster(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  cluster_name_out: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  let mock = MOCK_UPSTREAM_HOST.with_borrow(Clone::clone);
  match &mock {
    Some(host) => match &host.cluster_name {
      Some(cluster) => {
        // Store cluster name in static buffer to maintain lifetime.
        MOCK_CLUSTER_BUFFER.with_borrow_mut(|buf| {
          *buf = cluster.clone();
          unsafe {
            (*cluster_name_out).ptr = buf.as_ptr() as *const _;
            (*cluster_name_out).length = buf.len();
          }
        });
        true
      },
      None => {
        unsafe {
          (*cluster_name_out).ptr = std::ptr::null();
          (*cluster_name_out).length = 0;
        }
        false
      },
    },
    None => {
      unsafe {
        (*cluster_name_out).ptr = std::ptr::null();
        (*cluster_name_out).length = 0;
      }
      false
    },
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_has_upstream_host(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
) -> bool {
  MOCK_UPSTREAM_HOST.with_borrow(Option::is_some)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_get_upstream_connection_id(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
) -> u64 {
  MOCK_UPSTREAM_CONNECTION_ID.get()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_start_downstream_secure_transport(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
) -> bool {
  MOCK_START_TLS_RESULT.get()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_start_upstream_secure_transport(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
) -> bool {
  MOCK_START_TLS_RESULT.get()
}

// =============================================================================
// Upstream Host Access Tests
// =============================================================================

#[test]
fn test_get_upstream_host_address_with_host() {
  reset_upstream_host_mock();
  set_upstream_host_mock(MockUpstreamHost {
    address: Some("192.168.1.100".to_string()),
    port: 8080,
    hostname: Some("backend.local".to_string()),
    cluster_name: Some("my_cluster".to_string()),
  });

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  let result = filter.get_upstream_host_address();
  assert!(result.is_some());
  let (addr, port) = result.unwrap();
  assert_eq!(addr, b"192.168.1.100");
  assert_eq!(port, 8080);
}

#[test]
fn test_get_upstream_host_address_no_host() {
  reset_upstream_host_mock();

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  let result = filter.get_upstream_host_address();
  assert!(result.is_none());
}

#[test]
fn test_get_upstream_host_address_no_ip() {
  reset_upstream_host_mock();
  set_upstream_host_mock(MockUpstreamHost {
    address: None, // No IP address (e.g., pipe address).
    port: 0,
    hostname: Some("backend.local".to_string()),
    cluster_name: Some("my_cluster".to_string()),
  });

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  let result = filter.get_upstream_host_address();
  assert!(result.is_none());
}

#[test]
fn test_get_upstream_host_hostname_with_host() {
  reset_upstream_host_mock();
  set_upstream_host_mock(MockUpstreamHost {
    address: Some("10.0.0.1".to_string()),
    port: 443,
    hostname: Some("api.example.com".to_string()),
    cluster_name: Some("api_cluster".to_string()),
  });

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  let result = filter.get_upstream_host_hostname();
  assert!(result.is_some());
  assert_eq!(result.unwrap(), b"api.example.com");
}

#[test]
fn test_get_upstream_host_hostname_no_host() {
  reset_upstream_host_mock();

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  let result = filter.get_upstream_host_hostname();
  assert!(result.is_none());
}

#[test]
fn test_get_upstream_host_hostname_empty() {
  reset_upstream_host_mock();
  set_upstream_host_mock(MockUpstreamHost {
    address: Some("10.0.0.1".to_string()),
    port: 443,
    hostname: Some("".to_string()), // Empty hostname.
    cluster_name: Some("api_cluster".to_string()),
  });

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  let result = filter.get_upstream_host_hostname();
  assert!(result.is_none());
}

#[test]
fn test_get_upstream_host_cluster_with_host() {
  reset_upstream_host_mock();
  set_upstream_host_mock(MockUpstreamHost {
    address: Some("172.16.0.50".to_string()),
    port: 9000,
    hostname: Some("service.internal".to_string()),
    cluster_name: Some("backend_cluster".to_string()),
  });

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  let result = filter.get_upstream_host_cluster();
  assert!(result.is_some());
  assert_eq!(result.unwrap(), b"backend_cluster");
}

#[test]
fn test_get_upstream_host_cluster_no_host() {
  reset_upstream_host_mock();

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  let result = filter.get_upstream_host_cluster();
  assert!(result.is_none());
}

#[test]
fn test_has_upstream_host_true() {
  reset_upstream_host_mock();
  set_upstream_host_mock(MockUpstreamHost {
    address: Some("10.0.0.1".to_string()),
    port: 80,
    hostname: None,
    cluster_name: Some("test_cluster".to_string()),
  });

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  assert!(filter.has_upstream_host());
}

#[test]
fn test_has_upstream_host_false() {
  reset_upstream_host_mock();

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  assert!(!filter.has_upstream_host());
}

#[test]
fn test_get_upstream_connection_id() {
  reset_upstream_host_mock();
  MOCK_UPSTREAM_CONNECTION_ID.set(54321);

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  assert_eq!(filter.get_upstream_connection_id(), NonZero::new(54321));
}

#[test]
fn test_get_upstream_connection_id_unavailable() {
  reset_upstream_host_mock();

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  assert_eq!(filter.get_upstream_connection_id(), None);
}

thread_local! {
  // Per thread, so tests running in parallel do not see each other's connection ID.
  static MOCK_HTTP_UPSTREAM_CONNECTION_ID: std::cell::Cell<u64> = const { std::cell::Cell::new(0) };
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_get_upstream_connection_id(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
) -> u64 {
  MOCK_HTTP_UPSTREAM_CONNECTION_ID.get()
}

#[test]
fn test_http_get_upstream_connection_id() {
  MOCK_HTTP_UPSTREAM_CONNECTION_ID.set(98765);

  let filter = http::EnvoyHttpFilterImpl {
    raw_ptr: std::ptr::null_mut(),
  };

  assert_eq!(filter.get_upstream_connection_id(), NonZero::new(98765));
  MOCK_HTTP_UPSTREAM_CONNECTION_ID.set(0);
}

#[test]
fn test_http_get_upstream_connection_id_unavailable() {
  MOCK_HTTP_UPSTREAM_CONNECTION_ID.set(0);

  let filter = http::EnvoyHttpFilterImpl {
    raw_ptr: std::ptr::null_mut(),
  };

  assert_eq!(filter.get_upstream_connection_id(), None);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_get_timing_info(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  timing_out: *mut abi::envoy_dynamic_module_type_timing_info_v2,
) {
  unsafe {
    *timing_out = abi::envoy_dynamic_module_type_timing_info_v2 {
      start_time_unix_ns: 1_000,
      downstream_connection_begin_ns: -4,
      downstream_handshake_start_ns: -3,
      downstream_handshake_complete_ns: -2,
      last_downstream_header_rx_byte_received_ns: 0,
      last_downstream_rx_byte_received_ns: 1,
      upstream_connect_start_ns: 2,
      upstream_connect_complete_ns: 3,
      upstream_handshake_complete_ns: 4,
      first_upstream_tx_byte_sent_ns: 5,
      last_upstream_tx_byte_sent_ns: 6,
      first_upstream_rx_byte_received_ns: 7,
      first_upstream_rx_body_byte_received_ns: 8,
      last_upstream_rx_byte_received_ns: 9,
      first_downstream_tx_byte_sent_ns: 10,
      last_downstream_tx_byte_sent_ns: 11,
      last_downstream_ack_received_ns: 12,
      request_complete_duration_ns: 13,
      downstream_connection_end_ns: 14,
      has_start_time: true,
      has_downstream_connection_begin: true,
      has_downstream_handshake_start: true,
      has_downstream_handshake_complete: true,
      has_last_downstream_header_rx_byte_received: true,
      has_last_downstream_rx_byte_received: true,
      has_upstream_connect_start: true,
      has_upstream_connect_complete: true,
      has_upstream_handshake_complete: true,
      has_first_upstream_tx_byte_sent: true,
      has_last_upstream_tx_byte_sent: true,
      has_first_upstream_rx_byte_received: true,
      has_first_upstream_rx_body_byte_received: true,
      has_last_upstream_rx_byte_received: true,
      has_first_downstream_tx_byte_sent: true,
      has_last_downstream_tx_byte_sent: true,
      has_last_downstream_ack_received: true,
      has_request_complete: true,
      has_downstream_connection_end: true,
    };
  }
}

#[test]
fn test_http_get_timing_info() {
  let filter = http::EnvoyHttpFilterImpl {
    raw_ptr: std::ptr::null_mut(),
  };

  let timing: access_log::TimingInfo = filter.get_timing_info();
  assert_eq!(
    timing,
    access_log::TimingInfo {
      start_time_unix_ns: Some(1_000),
      downstream_connection_begin_ns: Some(-4),
      downstream_handshake_start_ns: Some(-3),
      downstream_handshake_complete_ns: Some(-2),
      last_downstream_header_rx_byte_received_ns: Some(0),
      last_downstream_rx_byte_received_ns: Some(1),
      upstream_connect_start_ns: Some(2),
      upstream_connect_complete_ns: Some(3),
      upstream_handshake_complete_ns: Some(4),
      first_upstream_tx_byte_sent_ns: Some(5),
      last_upstream_tx_byte_sent_ns: Some(6),
      first_upstream_rx_byte_received_ns: Some(7),
      first_upstream_rx_body_byte_received_ns: Some(8),
      last_upstream_rx_byte_received_ns: Some(9),
      first_downstream_tx_byte_sent_ns: Some(10),
      last_downstream_tx_byte_sent_ns: Some(11),
      last_downstream_ack_received_ns: Some(12),
      request_complete_duration_ns: Some(13),
      downstream_connection_end_ns: Some(14),
    }
  );
}

const HTTP_UPSTREAM_ATTEMPTS_AVAILABLE: usize = 1;
const HTTP_UPSTREAM_ATTEMPTS_EMPTY: usize = 2;
const HTTP_UPSTREAM_ATTEMPTS_DATA_FAILURE: usize = 3;
const HTTP_UPSTREAM_REMOTE_ADDRESS: &[u8] = b"10.0.0.3:9443";
const HTTP_UPSTREAM_HOSTS_ATTEMPTED: [&[u8]; 2] = [b"10.0.0.1:443", b"10.0.0.2:8443"];
const HTTP_UPSTREAM_CONNECTION_IDS_ATTEMPTED: [u64; 3] = [10, 20, 30];

const HTTP_DOWNSTREAM_DIRECT_REMOTE_ADDRESS_AVAILABLE: usize = 4;
const HTTP_DOWNSTREAM_DIRECT_REMOTE_ADDRESS_NULL: usize = 5;
const HTTP_DOWNSTREAM_DIRECT_REMOTE_ADDRESS: &[u8] = b"[2001:db8::40]:54321";

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_get_downstream_direct_remote_address(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  match filter_envoy_ptr as usize {
    HTTP_DOWNSTREAM_DIRECT_REMOTE_ADDRESS_AVAILABLE => {
      unsafe {
        *result = abi::envoy_dynamic_module_type_envoy_buffer {
          ptr: HTTP_DOWNSTREAM_DIRECT_REMOTE_ADDRESS.as_ptr() as *mut _,
          length: HTTP_DOWNSTREAM_DIRECT_REMOTE_ADDRESS.len(),
        };
      }
      true
    },
    HTTP_DOWNSTREAM_DIRECT_REMOTE_ADDRESS_NULL => true,
    _ => false,
  }
}

#[test]
fn test_http_get_downstream_direct_remote_address() {
  let filter = http::EnvoyHttpFilterImpl {
    raw_ptr: HTTP_DOWNSTREAM_DIRECT_REMOTE_ADDRESS_AVAILABLE as *mut _,
  };
  assert_eq!(
    filter.get_downstream_direct_remote_address().unwrap(),
    HTTP_DOWNSTREAM_DIRECT_REMOTE_ADDRESS
  );
}

#[test]
fn test_http_get_downstream_direct_remote_address_unavailable() {
  for raw_ptr in [0, HTTP_DOWNSTREAM_DIRECT_REMOTE_ADDRESS_NULL] {
    let filter = http::EnvoyHttpFilterImpl {
      raw_ptr: raw_ptr as *mut _,
    };
    assert!(filter.get_downstream_direct_remote_address().is_none());
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_get_upstream_remote_address(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  if filter_envoy_ptr as usize != HTTP_UPSTREAM_ATTEMPTS_AVAILABLE {
    return false;
  }
  unsafe {
    *result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: HTTP_UPSTREAM_REMOTE_ADDRESS.as_ptr() as *mut _,
      length: HTTP_UPSTREAM_REMOTE_ADDRESS.len(),
    };
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_get_upstream_hosts_attempted_size(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
) -> usize {
  match filter_envoy_ptr as usize {
    HTTP_UPSTREAM_ATTEMPTS_AVAILABLE | HTTP_UPSTREAM_ATTEMPTS_DATA_FAILURE => {
      HTTP_UPSTREAM_HOSTS_ATTEMPTED.len()
    },
    _ => 0,
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_get_upstream_hosts_attempted(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  hosts_out: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  if filter_envoy_ptr as usize != HTTP_UPSTREAM_ATTEMPTS_AVAILABLE {
    return false;
  }
  for (index, host) in HTTP_UPSTREAM_HOSTS_ATTEMPTED.iter().enumerate() {
    unsafe {
      *hosts_out.add(index) = abi::envoy_dynamic_module_type_envoy_buffer {
        ptr: host.as_ptr() as *mut _,
        length: host.len(),
      };
    }
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_get_upstream_connection_ids_attempted_size(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
) -> usize {
  match filter_envoy_ptr as usize {
    HTTP_UPSTREAM_ATTEMPTS_AVAILABLE | HTTP_UPSTREAM_ATTEMPTS_DATA_FAILURE => {
      HTTP_UPSTREAM_CONNECTION_IDS_ATTEMPTED.len()
    },
    _ => 0,
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_get_upstream_connection_ids_attempted(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  connection_ids_out: *mut u64,
) -> bool {
  if filter_envoy_ptr as usize != HTTP_UPSTREAM_ATTEMPTS_AVAILABLE {
    return false;
  }
  unsafe {
    connection_ids_out.copy_from_nonoverlapping(
      HTTP_UPSTREAM_CONNECTION_IDS_ATTEMPTED.as_ptr(),
      HTTP_UPSTREAM_CONNECTION_IDS_ATTEMPTED.len(),
    );
  }
  true
}

#[test]
fn test_http_get_upstream_connection_attempts() {
  let filter = http::EnvoyHttpFilterImpl {
    raw_ptr: HTTP_UPSTREAM_ATTEMPTS_AVAILABLE as *mut _,
  };

  assert_eq!(
    filter.get_upstream_remote_address().unwrap(),
    HTTP_UPSTREAM_REMOTE_ADDRESS
  );
  let hosts = filter.get_upstream_hosts_attempted();
  assert_eq!(hosts.len(), 2);
  assert_eq!(hosts[0], HTTP_UPSTREAM_HOSTS_ATTEMPTED[0]);
  assert_eq!(hosts[1], HTTP_UPSTREAM_HOSTS_ATTEMPTED[1]);
  assert_eq!(
    filter.get_upstream_connection_ids_attempted(),
    HTTP_UPSTREAM_CONNECTION_IDS_ATTEMPTED
  );
}

#[test]
fn test_http_get_upstream_connection_attempts_empty() {
  let filter = http::EnvoyHttpFilterImpl {
    raw_ptr: HTTP_UPSTREAM_ATTEMPTS_EMPTY as *mut _,
  };

  assert!(filter.get_upstream_remote_address().is_none());
  assert!(filter.get_upstream_hosts_attempted().is_empty());
  assert!(filter.get_upstream_connection_ids_attempted().is_empty());
}

#[test]
fn test_http_get_upstream_connection_attempts_unavailable() {
  let filter = http::EnvoyHttpFilterImpl {
    raw_ptr: std::ptr::null_mut(),
  };

  assert!(filter.get_upstream_remote_address().is_none());
  assert!(filter.get_upstream_hosts_attempted().is_empty());
  assert!(filter.get_upstream_connection_ids_attempted().is_empty());
}

#[test]
fn test_http_get_upstream_connection_attempts_data_failure() {
  let filter = http::EnvoyHttpFilterImpl {
    raw_ptr: HTTP_UPSTREAM_ATTEMPTS_DATA_FAILURE as *mut _,
  };

  assert!(filter.get_upstream_hosts_attempted().is_empty());
  assert!(filter.get_upstream_connection_ids_attempted().is_empty());
}

// Mock storage backing the HTTP header getters so the fast path can be exercised without Envoy.
static HTTP_GET_HEADER_CALLS: AtomicUsize = AtomicUsize::new(0);
static HTTP_GET_HEADER_VALUES_CALLS: AtomicUsize = AtomicUsize::new(0);
static HTTP_HEADER_VALUE_COUNT: AtomicUsize = AtomicUsize::new(0);
static HTTP_GET_HEADER_VALUES_SUCCEEDS: AtomicBool = AtomicBool::new(true);

const HTTP_HEADER_VALUE_0: &[u8] = b"value-0";
const HTTP_HEADER_VALUE_1: &[u8] = b"value-1";

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_get_header(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  _header_type: abi::envoy_dynamic_module_type_http_header_type,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  result_buffer: *mut abi::envoy_dynamic_module_type_envoy_buffer,
  _index: usize,
  optional_size: *mut usize,
) -> bool {
  HTTP_GET_HEADER_CALLS.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
  let count = HTTP_HEADER_VALUE_COUNT.load(std::sync::atomic::Ordering::SeqCst);
  if count == 0 {
    return false;
  }
  if !optional_size.is_null() {
    unsafe { *optional_size = count };
  }
  // The SDK only ever reads the first value through this callback.
  unsafe {
    (*result_buffer).ptr = HTTP_HEADER_VALUE_0.as_ptr() as *const _;
    (*result_buffer).length = HTTP_HEADER_VALUE_0.len();
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_get_header_values(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  _header_type: abi::envoy_dynamic_module_type_http_header_type,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  result_buffer: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  HTTP_GET_HEADER_VALUES_CALLS.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
  if !HTTP_GET_HEADER_VALUES_SUCCEEDS.load(std::sync::atomic::Ordering::SeqCst) {
    return false;
  }
  let values: [&[u8]; 2] = [HTTP_HEADER_VALUE_0, HTTP_HEADER_VALUE_1];
  let count = HTTP_HEADER_VALUE_COUNT.load(std::sync::atomic::Ordering::SeqCst);
  for (i, value) in values.iter().enumerate().take(count) {
    unsafe {
      let out = result_buffer.add(i);
      (*out).ptr = value.as_ptr() as *const _;
      (*out).length = value.len();
    }
  }
  true
}

// The mock symbols above are process-wide, so the cases share one test to stay deterministic.
#[test]
fn test_http_get_header_values_fast_path() {
  let filter = http::EnvoyHttpFilterImpl {
    raw_ptr: std::ptr::null_mut(),
  };

  // A single value is served from the first crossing, so the batch getter is never called.
  HTTP_GET_HEADER_CALLS.store(0, std::sync::atomic::Ordering::SeqCst);
  HTTP_GET_HEADER_VALUES_CALLS.store(0, std::sync::atomic::Ordering::SeqCst);
  HTTP_HEADER_VALUE_COUNT.store(1, std::sync::atomic::Ordering::SeqCst);
  let single = filter.get_request_header_values("x-test");
  assert_eq!(single.len(), 1);
  assert_eq!(single[0], HTTP_HEADER_VALUE_0);
  assert_eq!(
    HTTP_GET_HEADER_CALLS.load(std::sync::atomic::Ordering::SeqCst),
    1
  );
  assert_eq!(
    HTTP_GET_HEADER_VALUES_CALLS.load(std::sync::atomic::Ordering::SeqCst),
    0
  );

  // Multiple values still take the batch crossing after the sizing call.
  HTTP_GET_HEADER_CALLS.store(0, std::sync::atomic::Ordering::SeqCst);
  HTTP_GET_HEADER_VALUES_CALLS.store(0, std::sync::atomic::Ordering::SeqCst);
  HTTP_HEADER_VALUE_COUNT.store(2, std::sync::atomic::Ordering::SeqCst);
  let multiple = filter.get_request_header_values("x-test");
  assert_eq!(multiple.len(), 2);
  assert_eq!(multiple[0], HTTP_HEADER_VALUE_0);
  assert_eq!(multiple[1], HTTP_HEADER_VALUE_1);
  assert_eq!(
    HTTP_GET_HEADER_CALLS.load(std::sync::atomic::Ordering::SeqCst),
    1
  );
  assert_eq!(
    HTTP_GET_HEADER_VALUES_CALLS.load(std::sync::atomic::Ordering::SeqCst),
    1
  );

  // An absent header returns empty without a batch call.
  HTTP_GET_HEADER_VALUES_CALLS.store(0, std::sync::atomic::Ordering::SeqCst);
  HTTP_HEADER_VALUE_COUNT.store(0, std::sync::atomic::Ordering::SeqCst);
  let absent = filter.get_request_header_values("x-missing");
  assert!(absent.is_empty());
  assert_eq!(
    HTTP_GET_HEADER_VALUES_CALLS.load(std::sync::atomic::Ordering::SeqCst),
    0
  );

  // A failed batch crossing returns empty without exposing uninitialized entries.
  HTTP_GET_HEADER_VALUES_CALLS.store(0, std::sync::atomic::Ordering::SeqCst);
  HTTP_HEADER_VALUE_COUNT.store(2, std::sync::atomic::Ordering::SeqCst);
  HTTP_GET_HEADER_VALUES_SUCCEEDS.store(false, std::sync::atomic::Ordering::SeqCst);
  let failed = filter.get_request_header_values("x-test");
  assert!(failed.is_empty());
  assert_eq!(
    HTTP_GET_HEADER_VALUES_CALLS.load(std::sync::atomic::Ordering::SeqCst),
    1
  );
  HTTP_GET_HEADER_VALUES_SUCCEEDS.store(true, std::sync::atomic::Ordering::SeqCst);
}

// =============================================================================
// Stream Info Reporting Tests
// =============================================================================

// The filter that test_stream_info_reporting reports for. The stubs fail the calls for any other
// filter, so the test sees that each method passes its filter pointer.
const REPORTING_FILTER: abi::envoy_dynamic_module_type_network_filter_envoy_ptr = 0x5e7 as *mut _;

// Holds the reporting calls in order. Only test_stream_info_reporting makes them.
static STUB_NETWORK_REPORTS: std::sync::Mutex<Vec<String>> = std::sync::Mutex::new(Vec::new());

// Records the call and returns whether it was made for REPORTING_FILTER.
fn record_network_report(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  report: String,
) -> bool {
  let reporting_filter = filter_envoy_ptr == REPORTING_FILTER;
  STUB_NETWORK_REPORTS.lock().unwrap().push(
    if reporting_filter {
      report
    } else {
      format!("{report} for another filter")
    },
  );
  reporting_filter
}

// Only the cluster "compute" exists, so a test sees both the arguments and the result.
#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_set_upstream_host(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  cluster_name: abi::envoy_dynamic_module_type_module_buffer,
  address: abi::envoy_dynamic_module_type_module_buffer,
  port: u32,
) -> bool {
  let cluster_name = module_buffer_to_string(cluster_name);
  let cluster_exists = cluster_name == "compute";
  record_network_report(
    filter_envoy_ptr,
    format!(
      "set_upstream_host {cluster_name} {} {port}",
      module_buffer_to_string(address)
    ),
  ) && cluster_exists
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_set_upstream_cluster(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  cluster_name: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  let cluster_name = module_buffer_to_string(cluster_name);
  let cluster_exists = cluster_name == "compute";
  record_network_report(
    filter_envoy_ptr,
    format!("set_upstream_cluster {cluster_name}"),
  ) && cluster_exists
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_set_upstream_local_address(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  address: abi::envoy_dynamic_module_type_module_buffer,
  port: u32,
) -> bool {
  record_network_report(
    filter_envoy_ptr,
    format!(
      "set_upstream_local_address {} {port}",
      module_buffer_to_string(address)
    ),
  ) && port <= 65535
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_set_upstream_transport_failure_reason(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  reason: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  record_network_report(
    filter_envoy_ptr,
    format!(
      "set_upstream_transport_failure_reason {}",
      module_buffer_to_string(reason)
    ),
  )
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_set_upstream_local_close_reason(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  reason: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  record_network_report(
    filter_envoy_ptr,
    format!(
      "set_upstream_local_close_reason {}",
      module_buffer_to_string(reason)
    ),
  )
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_set_upstream_detected_close_type(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  close_type: abi::envoy_dynamic_module_type_detected_close_type,
) -> bool {
  record_network_report(
    filter_envoy_ptr,
    format!("set_upstream_detected_close_type {close_type:?}"),
  )
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_set_upstream_request_attempt_count(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  attempt_count: u32,
) -> bool {
  record_network_report(
    filter_envoy_ptr,
    format!("set_upstream_request_attempt_count {attempt_count}"),
  )
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_record_upstream_timing(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  event: abi::envoy_dynamic_module_type_upstream_timing_event,
) -> bool {
  record_network_report(
    filter_envoy_ptr,
    format!("record_upstream_timing {event:?}"),
  )
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_add_upstream_wire_bytes(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  bytes_received: u64,
  bytes_sent: u64,
) -> bool {
  record_network_report(
    filter_envoy_ptr,
    format!("add_upstream_wire_bytes {bytes_received} {bytes_sent}"),
  )
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_add_downstream_wire_bytes(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  bytes_received: u64,
  bytes_sent: u64,
) -> bool {
  record_network_report(
    filter_envoy_ptr,
    format!("add_downstream_wire_bytes {bytes_received} {bytes_sent}"),
  )
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_set_response_flag(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  flag: abi::envoy_dynamic_module_type_response_flag,
) -> bool {
  record_network_report(filter_envoy_ptr, format!("set_response_flag {flag:?}"))
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_add_custom_flag(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  flag: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  let flag = module_buffer_to_string(flag);
  let valid = !flag.is_empty();
  record_network_report(filter_envoy_ptr, format!("add_custom_flag {flag}")) && valid
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_flush_access_log(
  filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  access_log_type: abi::envoy_dynamic_module_type_access_log_type,
) -> bool {
  record_network_report(
    filter_envoy_ptr,
    format!("flush_access_log {access_log_type:?}"),
  ) && access_log_type == abi::envoy_dynamic_module_type_access_log_type::TcpUpstreamConnected
}

#[test]
fn test_stream_info_reporting() {
  let mut filter = EnvoyNetworkFilterImpl {
    raw: REPORTING_FILTER,
  };
  assert!(filter.set_upstream_host("compute", "10.1.2.3", 5432));
  assert!(!filter.set_upstream_host("missing", "10.1.2.3", 5432));
  assert!(filter.set_upstream_cluster("compute"));
  assert!(!filter.set_upstream_cluster("missing"));
  assert!(filter.set_upstream_local_address("10.1.2.4", 65535));
  assert!(!filter.set_upstream_local_address("10.1.2.4", 65536));
  assert!(filter.set_upstream_transport_failure_reason("connection refused"));
  assert!(filter.set_upstream_local_close_reason("idle timeout"));
  assert!(filter.set_upstream_detected_close_type(
    abi::envoy_dynamic_module_type_detected_close_type::RemoteReset
  ));
  assert!(filter.set_upstream_request_attempt_count(2));
  assert!(filter
    .record_upstream_timing(abi::envoy_dynamic_module_type_upstream_timing_event::FirstByteSent));
  assert!(filter.add_upstream_wire_bytes(1, 2));
  assert!(filter.add_downstream_wire_bytes(3, 4));
  assert!(filter
    .set_response_flag(abi::envoy_dynamic_module_type_response_flag::UpstreamConnectionFailure));
  assert!(filter.add_custom_flag("retried"));
  assert!(!filter.add_custom_flag(""));
  assert!(
    filter.flush_access_log(abi::envoy_dynamic_module_type_access_log_type::TcpUpstreamConnected)
  );
  assert!(
    !filter.flush_access_log(abi::envoy_dynamic_module_type_access_log_type::TcpConnectionEnd)
  );

  // The stubs fail the calls for another filter, and the methods return what the stubs return.
  let mut other_filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  assert!(!other_filter.set_upstream_host("compute", "10.1.2.3", 5432));
  assert!(!other_filter.set_upstream_cluster("compute"));
  assert!(!other_filter.set_upstream_local_address("10.1.2.4", 65535));
  assert!(!other_filter.set_upstream_transport_failure_reason("connection refused"));
  assert!(!other_filter.set_upstream_local_close_reason("idle timeout"));
  assert!(!other_filter.set_upstream_detected_close_type(
    abi::envoy_dynamic_module_type_detected_close_type::RemoteReset
  ));
  assert!(!other_filter.set_upstream_request_attempt_count(2));
  assert!(!other_filter
    .record_upstream_timing(abi::envoy_dynamic_module_type_upstream_timing_event::FirstByteSent));
  assert!(!other_filter.add_upstream_wire_bytes(1, 2));
  assert!(!other_filter.add_downstream_wire_bytes(3, 4));
  assert!(!other_filter
    .set_response_flag(abi::envoy_dynamic_module_type_response_flag::UpstreamConnectionFailure));
  assert!(!other_filter.add_custom_flag("retried"));
  assert!(!other_filter
    .flush_access_log(abi::envoy_dynamic_module_type_access_log_type::TcpUpstreamConnected));

  assert_eq!(
    *STUB_NETWORK_REPORTS.lock().unwrap(),
    [
      "set_upstream_host compute 10.1.2.3 5432",
      "set_upstream_host missing 10.1.2.3 5432",
      "set_upstream_cluster compute",
      "set_upstream_cluster missing",
      "set_upstream_local_address 10.1.2.4 65535",
      "set_upstream_local_address 10.1.2.4 65536",
      "set_upstream_transport_failure_reason connection refused",
      "set_upstream_local_close_reason idle timeout",
      "set_upstream_detected_close_type RemoteReset",
      "set_upstream_request_attempt_count 2",
      "record_upstream_timing FirstByteSent",
      "add_upstream_wire_bytes 1 2",
      "add_downstream_wire_bytes 3 4",
      "set_response_flag UpstreamConnectionFailure",
      "add_custom_flag retried",
      "add_custom_flag ",
      "flush_access_log TcpUpstreamConnected",
      "flush_access_log TcpConnectionEnd",
      "set_upstream_host compute 10.1.2.3 5432 for another filter",
      "set_upstream_cluster compute for another filter",
      "set_upstream_local_address 10.1.2.4 65535 for another filter",
      "set_upstream_transport_failure_reason connection refused for another filter",
      "set_upstream_local_close_reason idle timeout for another filter",
      "set_upstream_detected_close_type RemoteReset for another filter",
      "set_upstream_request_attempt_count 2 for another filter",
      "record_upstream_timing FirstByteSent for another filter",
      "add_upstream_wire_bytes 1 2 for another filter",
      "add_downstream_wire_bytes 3 4 for another filter",
      "set_response_flag UpstreamConnectionFailure for another filter",
      "add_custom_flag retried for another filter",
      "flush_access_log TcpUpstreamConnected for another filter",
    ]
  );
}

// =============================================================================
// StartTLS Tests
// =============================================================================

#[test]
fn test_start_downstream_secure_transport_success() {
  reset_upstream_host_mock();
  set_start_tls_result(true);

  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  assert!(filter.start_downstream_secure_transport());
}

#[test]
fn test_start_downstream_secure_transport_failure() {
  reset_upstream_host_mock();
  set_start_tls_result(false);

  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  assert!(!filter.start_downstream_secure_transport());
}

#[test]
fn test_start_upstream_secure_transport_success() {
  reset_upstream_host_mock();
  set_start_tls_result(true);

  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  assert!(filter.start_upstream_secure_transport());
}

#[test]
fn test_start_upstream_secure_transport_failure() {
  reset_upstream_host_mock();
  set_start_tls_result(false);

  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  assert!(!filter.start_upstream_secure_transport());
}

// =============================================================================
// Combined Upstream Host Access Tests
// =============================================================================

#[test]
fn test_upstream_host_full_info() {
  reset_upstream_host_mock();
  set_upstream_host_mock(MockUpstreamHost {
    address: Some("10.20.30.40".to_string()),
    port: 8443,
    hostname: Some("secure-backend.example.com".to_string()),
    cluster_name: Some("secure_cluster".to_string()),
  });

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  // Verify all fields are accessible.
  assert!(filter.has_upstream_host());

  let addr_result = filter.get_upstream_host_address();
  assert!(addr_result.is_some());
  let (addr, port) = addr_result.unwrap();
  assert_eq!(addr, b"10.20.30.40");
  assert_eq!(port, 8443);

  let hostname_result = filter.get_upstream_host_hostname();
  assert!(hostname_result.is_some());
  assert_eq!(hostname_result.unwrap(), b"secure-backend.example.com");

  let cluster_result = filter.get_upstream_host_cluster();
  assert!(cluster_result.is_some());
  assert_eq!(cluster_result.unwrap(), b"secure_cluster");
}

#[test]
fn test_upstream_host_partial_info() {
  reset_upstream_host_mock();
  // Host with address but no hostname.
  set_upstream_host_mock(MockUpstreamHost {
    address: Some("192.168.0.1".to_string()),
    port: 3000,
    hostname: None,
    cluster_name: Some("partial_cluster".to_string()),
  });

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  assert!(filter.has_upstream_host());

  // Address should be available.
  let addr_result = filter.get_upstream_host_address();
  assert!(addr_result.is_some());
  let (addr, port) = addr_result.unwrap();
  assert_eq!(addr, b"192.168.0.1");
  assert_eq!(port, 3000);

  // Hostname should be None.
  assert!(filter.get_upstream_host_hostname().is_none());

  // Cluster should be available.
  let cluster_result = filter.get_upstream_host_cluster();
  assert!(cluster_result.is_some());
  assert_eq!(cluster_result.unwrap(), b"partial_cluster");
}

#[test]
fn test_upstream_host_ipv6_address() {
  reset_upstream_host_mock();
  set_upstream_host_mock(MockUpstreamHost {
    address: Some("::1".to_string()),
    port: 8080,
    hostname: Some("localhost".to_string()),
    cluster_name: Some("ipv6_cluster".to_string()),
  });

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  let addr_result = filter.get_upstream_host_address();
  assert!(addr_result.is_some());
  let (addr, port) = addr_result.unwrap();
  assert_eq!(addr, b"::1");
  assert_eq!(port, 8080);
}

#[test]
fn test_upstream_host_full_ipv6_address() {
  reset_upstream_host_mock();
  set_upstream_host_mock(MockUpstreamHost {
    address: Some("2001:0db8:85a3:0000:0000:8a2e:0370:7334".to_string()),
    port: 443,
    hostname: Some("ipv6-host.example.com".to_string()),
    cluster_name: Some("ipv6_full_cluster".to_string()),
  });

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  let addr_result = filter.get_upstream_host_address();
  assert!(addr_result.is_some());
  let (addr, port) = addr_result.unwrap();
  assert_eq!(addr, b"2001:0db8:85a3:0000:0000:8a2e:0370:7334");
  assert_eq!(port, 443);
}

// =============================================================================
// Network Dynamic Metadata String Tests
// =============================================================================

#[test]
fn test_network_get_dynamic_metadata_string() {
  let mut mock = network::MockEnvoyNetworkFilter::new();
  mock
    .expect_get_dynamic_metadata_string()
    .withf(|namespace, key| namespace == "my.namespace" && key == "my_key")
    .returning(|_, _| Some(EnvoyBuffer::new(b"my_value")));
  assert_eq!(
    mock
      .get_dynamic_metadata_string("my.namespace", "my_key")
      .unwrap(),
    b"my_value"
  );
}

#[test]
fn test_network_get_dynamic_metadata_string_none() {
  let mut mock = network::MockEnvoyNetworkFilter::new();
  mock
    .expect_get_dynamic_metadata_string()
    .returning(|_, _| None);
  assert!(mock.get_dynamic_metadata_string("missing", "key").is_none());
}

// =============================================================================
// Connection State and Flow Control FFI stubs for testing.
// =============================================================================

static MOCK_CONNECTION_WRITE_BUFFER_LENGTH: std::sync::atomic::AtomicU64 =
  std::sync::atomic::AtomicU64::new(0);
static MOCK_WRITE_BUFFER_DRAINED_EVENTS_ENABLED: AtomicBool = AtomicBool::new(false);
static WRITE_BUFFER_MOCK_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

// A test that fails while holding the lock poisons it; the mocks are reset by each test, so the
// next one can still use them.
fn lock_write_buffer_mocks() -> std::sync::MutexGuard<'static, ()> {
  WRITE_BUFFER_MOCK_LOCK
    .lock()
    .unwrap_or_else(std::sync::PoisonError::into_inner)
}

fn reset_write_buffer_mocks() {
  MOCK_CONNECTION_WRITE_BUFFER_LENGTH.store(0, std::sync::atomic::Ordering::SeqCst);
  MOCK_WRITE_BUFFER_DRAINED_EVENTS_ENABLED.store(false, std::sync::atomic::Ordering::SeqCst);
}

thread_local! {
  // Per thread, so tests running in parallel do not see each other's connection state.
  static MOCK_CONNECTION_STATE: std::cell::Cell<
    abi::envoy_dynamic_module_type_network_connection_state,
  > = const {
    std::cell::Cell::new(abi::envoy_dynamic_module_type_network_connection_state::Open)
  };
  static MOCK_HALF_CLOSE_ENABLED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
  static MOCK_READ_ENABLED: std::cell::Cell<bool> = const { std::cell::Cell::new(true) };
  static MOCK_BUFFER_LIMIT: std::cell::Cell<u32> = const { std::cell::Cell::new(0) };
  static MOCK_ABOVE_HIGH_WATERMARK: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

fn set_mock_connection_state(state: abi::envoy_dynamic_module_type_network_connection_state) {
  MOCK_CONNECTION_STATE.set(state);
}

fn reset_mock_connection_state() {
  MOCK_CONNECTION_STATE.set(abi::envoy_dynamic_module_type_network_connection_state::Open);
  MOCK_HALF_CLOSE_ENABLED.set(false);
  MOCK_READ_ENABLED.set(true);
  MOCK_BUFFER_LIMIT.set(0);
  MOCK_ABOVE_HIGH_WATERMARK.set(false);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_get_connection_state(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
) -> abi::envoy_dynamic_module_type_network_connection_state {
  MOCK_CONNECTION_STATE.get()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_is_half_close_enabled(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
) -> bool {
  MOCK_HALF_CLOSE_ENABLED.get()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_enable_half_close(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  enabled: bool,
) {
  MOCK_HALF_CLOSE_ENABLED.set(enabled);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_read_disable(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  disable: bool,
) -> abi::envoy_dynamic_module_type_network_read_disable_status {
  let was_enabled = MOCK_READ_ENABLED.get();
  MOCK_READ_ENABLED.set(!disable);
  // Return the appropriate status based on transition.
  if was_enabled && disable {
    abi::envoy_dynamic_module_type_network_read_disable_status::TransitionedToReadDisabled
  } else if !was_enabled && !disable {
    abi::envoy_dynamic_module_type_network_read_disable_status::TransitionedToReadEnabled
  } else if !was_enabled && disable {
    abi::envoy_dynamic_module_type_network_read_disable_status::StillReadDisabled
  } else {
    abi::envoy_dynamic_module_type_network_read_disable_status::NoTransition
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_read_enabled(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
) -> bool {
  MOCK_READ_ENABLED.get()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_get_buffer_limit(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
) -> u32 {
  MOCK_BUFFER_LIMIT.get()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_set_buffer_limits(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  limit: u32,
) {
  MOCK_BUFFER_LIMIT.set(limit);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_above_high_watermark(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
) -> bool {
  MOCK_ABOVE_HIGH_WATERMARK.get()
}
#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_get_connection_write_buffer_length(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  length: *mut u64,
) -> bool {
  let mocked = MOCK_CONNECTION_WRITE_BUFFER_LENGTH.load(std::sync::atomic::Ordering::SeqCst);
  if mocked == u64::MAX {
    return false;
  }
  unsafe { *length = mocked };
  true
}
#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_enable_write_buffer_drained_events(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
) -> bool {
  if MOCK_CONNECTION_WRITE_BUFFER_LENGTH.load(std::sync::atomic::Ordering::SeqCst) == u64::MAX {
    return false;
  }
  MOCK_WRITE_BUFFER_DRAINED_EVENTS_ENABLED.store(true, std::sync::atomic::Ordering::SeqCst);
  true
}

// The buffer slice stubs hand out each queued slice as a boxed `Vec<u8>`, from one queue per
// buffer, and record the bytes of every slice they free. A test may free a slice on another
// thread, so the record is process-wide, and each test looks only for bytes no other test uses.
thread_local! {
  static MOCK_READ_BUFFER_SLICES: std::cell::RefCell<std::collections::VecDeque<Vec<u8>>> =
    const { std::cell::RefCell::new(std::collections::VecDeque::new()) };
  static MOCK_WRITE_BUFFER_SLICES: std::cell::RefCell<std::collections::VecDeque<Vec<u8>>> =
    const { std::cell::RefCell::new(std::collections::VecDeque::new()) };
}
static MOCK_DELETED_BUFFER_SLICES: std::sync::Mutex<Vec<Vec<u8>>> =
  std::sync::Mutex::new(Vec::new());
// No test deletes a null slice on purpose, so a count above zero means a slice that Envoy did not
// hand over reached the delete.
static MOCK_NULL_BUFFER_SLICE_DELETES: std::sync::atomic::AtomicUsize =
  std::sync::atomic::AtomicUsize::new(0);

fn mock_buffer_slices_deleted(bytes: &[u8]) -> usize {
  MOCK_DELETED_BUFFER_SLICES
    .lock()
    .unwrap_or_else(std::sync::PoisonError::into_inner)
    .iter()
    .filter(|deleted| deleted.as_slice() == bytes)
    .count()
}

fn mock_take_front_slice(
  queue: &'static std::thread::LocalKey<std::cell::RefCell<std::collections::VecDeque<Vec<u8>>>>,
  slice_out: *mut abi::envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr,
  data: *mut abi::envoy_dynamic_module_type_network_filter_buffer_slice_data,
) -> bool {
  let Some(bytes) = queue.with(|slices| slices.borrow_mut().pop_front()) else {
    return false;
  };
  let mut slice = Box::new(bytes);
  unsafe {
    (*data).ptr = slice.as_mut_ptr() as *mut _;
    (*data).length = slice.len();
  }
  unsafe {
    *slice_out =
      Box::into_raw(slice) as abi::envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr;
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_take_read_buffer_front_slice(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  slice: *mut abi::envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr,
  data: *mut abi::envoy_dynamic_module_type_network_filter_buffer_slice_data,
) -> bool {
  mock_take_front_slice(&MOCK_READ_BUFFER_SLICES, slice, data)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_take_write_buffer_front_slice(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  slice: *mut abi::envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr,
  data: *mut abi::envoy_dynamic_module_type_network_filter_buffer_slice_data,
) -> bool {
  mock_take_front_slice(&MOCK_WRITE_BUFFER_SLICES, slice, data)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_buffer_slice_delete(
  slice: abi::envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr,
) {
  // Envoy ignores a null slice, and so does the mock.
  if slice.is_null() {
    MOCK_NULL_BUFFER_SLICE_DELETES.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
    return;
  }
  let slice = unsafe { Box::from_raw(slice as *mut Vec<u8>) };
  MOCK_DELETED_BUFFER_SLICES
    .lock()
    .unwrap_or_else(std::sync::PoisonError::into_inner)
    .push(*slice);
}

#[test]
fn test_take_read_buffer_front_slice() {
  MOCK_READ_BUFFER_SLICES.with(|slices| {
    let mut slices = slices.borrow_mut();
    slices.push_back(b"owned-slice-first".to_vec());
    slices.push_back(b"owned-slice-second".to_vec());
  });
  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  // The write buffer's queue is untouched, so a take that reached the wrong buffer fails here.
  MOCK_WRITE_BUFFER_SLICES.with(|slices| slices.borrow_mut().push_back(b"not-read".to_vec()));
  let mut first = filter.take_read_buffer_front_slice().unwrap();
  assert_eq!(&*first, b"owned-slice-first");
  first[0] = b'O';
  assert_eq!(first.as_ref(), b"Owned-slice-first");
  let second = filter.take_read_buffer_front_slice().unwrap();
  assert_eq!(&*second, b"owned-slice-second");
  assert!(filter.take_read_buffer_front_slice().is_none());
  assert_eq!(
    MOCK_WRITE_BUFFER_SLICES.with(|slices| slices.borrow_mut().pop_front()),
    Some(b"not-read".to_vec())
  );

  drop(first);
  assert_eq!(mock_buffer_slices_deleted(b"Owned-slice-first"), 1);
  assert_eq!(mock_buffer_slices_deleted(b"owned-slice-second"), 0);

  // The slice moves to another thread and is freed there, once.
  std::thread::spawn(move || drop(second)).join().unwrap();
  assert_eq!(mock_buffer_slices_deleted(b"owned-slice-second"), 1);
}

#[test]
fn test_take_write_buffer_front_slice() {
  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  assert!(filter.take_write_buffer_front_slice().is_none());

  MOCK_WRITE_BUFFER_SLICES.with(|slices| slices.borrow_mut().push_back(b"owned-write".to_vec()));
  MOCK_READ_BUFFER_SLICES.with(|slices| slices.borrow_mut().push_back(b"not-written".to_vec()));
  let slice = filter.take_write_buffer_front_slice().unwrap();
  assert_eq!(
    MOCK_READ_BUFFER_SLICES.with(|slices| slices.borrow_mut().pop_front()),
    Some(b"not-written".to_vec())
  );
  assert_eq!(&*slice, b"owned-write");
  assert_eq!(format!("{slice:?}"), "EnvoyBufferSlice { length: 11 }");
  drop(slice);
  assert_eq!(mock_buffer_slices_deleted(b"owned-write"), 1);
}

#[test]
fn test_buffer_slice_with_no_bytes() {
  // Envoy never hands over an empty slice, but one with a null pointer must still not reach
  // `from_raw_parts`.
  let raw = Box::into_raw(Box::new(b"".to_vec()))
    as abi::envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr;
  // SAFETY: `raw` is a boxed `Vec<u8>` the mock delete frees, and `data` describes no bytes.
  let mut slice = unsafe {
    EnvoyBufferSlice::from_raw(
      raw,
      abi::envoy_dynamic_module_type_network_filter_buffer_slice_data {
        ptr: std::ptr::null_mut(),
        length: 0,
      },
    )
  }
  .unwrap();
  assert!(slice.is_empty());
  assert!(slice.as_mut().is_empty());
}

#[test]
fn test_buffer_slice_for_test_owns_its_bytes() {
  let mut envoy_filter = MockEnvoyNetworkFilter::new();
  envoy_filter
    .expect_take_read_buffer_front_slice()
    .times(1)
    .returning(|| Some(EnvoyBufferSlice::new_for_test(b"mocked".to_vec())));
  let mut slice = envoy_filter.take_read_buffer_front_slice().unwrap();
  slice.make_ascii_uppercase();
  assert_eq!(&*slice, b"MOCKED");
  // Dropping it frees the test bytes and never reaches the Envoy delete, which would get the null
  // slice the test value carries.
  drop(slice);
  assert_eq!(
    MOCK_NULL_BUFFER_SLICE_DELETES.load(std::sync::atomic::Ordering::SeqCst),
    0
  );
}

#[test]
fn test_buffer_slice_is_send_and_sync() {
  fn assert_send_sync<T: Send + Sync + 'static>() {}
  assert_send_sync::<EnvoyBufferSlice>();
}

// The hand-back stubs record the range of each slice Envoy takes and keep the slice, as Envoy's
// buffers would, so a test sees a slice the SDK freed after handing it back. They refuse every
// slice while `MOCK_HAND_BACK_REFUSES` is set. The inject stubs record the bytes they copy.
type MockHandBack = (&'static str, Vec<u8>, usize, usize, bool);
thread_local! {
  static MOCK_HAND_BACK_REFUSES: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
  static MOCK_HANDED_BACK: std::cell::RefCell<Vec<MockHandBack>> =
    const { std::cell::RefCell::new(Vec::new()) };
  static MOCK_HELD_BY_ENVOY: std::cell::RefCell<
    Vec<abi::envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr>,
  > = const { std::cell::RefCell::new(Vec::new()) };
  static MOCK_INJECTED: std::cell::RefCell<Vec<(&'static str, Vec<u8>, bool)>> =
    const { std::cell::RefCell::new(Vec::new()) };
}

fn mock_inject_buffer_slice(
  chain: &'static str,
  slice: abi::envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr,
  offset: usize,
  length: usize,
  end_stream: bool,
) -> bool {
  if MOCK_HAND_BACK_REFUSES.get() {
    return false;
  }
  let bytes = unsafe { &*(slice as *const Vec<u8>) };
  let range = bytes[offset .. offset + length].to_vec();
  MOCK_HANDED_BACK.with(|handed| {
    handed
      .borrow_mut()
      .push((chain, range, offset, length, end_stream))
  });
  MOCK_HELD_BY_ENVOY.with(|held| held.borrow_mut().push(slice));
  true
}

fn mock_release_held_slices() {
  for slice in MOCK_HELD_BY_ENVOY.with(|held| std::mem::take(&mut *held.borrow_mut())) {
    envoy_dynamic_module_callback_network_filter_buffer_slice_delete(slice);
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_inject_read_buffer_slice(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  slice: abi::envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr,
  offset: usize,
  length: usize,
  end_stream: bool,
) -> bool {
  mock_inject_buffer_slice("read", slice, offset, length, end_stream)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_inject_write_buffer_slice(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  slice: abi::envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr,
  offset: usize,
  length: usize,
  end_stream: bool,
) -> bool {
  mock_inject_buffer_slice("write", slice, offset, length, end_stream)
}

fn mock_inject(
  chain: &'static str,
  data: abi::envoy_dynamic_module_type_module_buffer,
  end_stream: bool,
) {
  let bytes = unsafe { std::slice::from_raw_parts(data.ptr as *const u8, data.length) };
  MOCK_INJECTED.with(|injected| {
    injected
      .borrow_mut()
      .push((chain, bytes.to_vec(), end_stream))
  });
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_inject_read_data(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  data: abi::envoy_dynamic_module_type_module_buffer,
  end_stream: bool,
) {
  mock_inject("read", data, end_stream);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_inject_write_data(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  data: abi::envoy_dynamic_module_type_module_buffer,
  end_stream: bool,
) {
  mock_inject("write", data, end_stream);
}

#[test]
fn test_inject_read_buffer_slice_hands_back_the_range() {
  MOCK_READ_BUFFER_SLICES.with(|slices| slices.borrow_mut().push_back(b"hand-back-read".to_vec()));
  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  let slice = filter.take_read_buffer_front_slice().unwrap();
  assert!(filter.inject_read_buffer_slice(slice, 5 .. 9, true).is_ok());
  assert_eq!(
    MOCK_HANDED_BACK.with(|handed| std::mem::take(&mut *handed.borrow_mut())),
    vec![("read", b"back".to_vec(), 5, 4, true)]
  );
  // Envoy owns the slice now, so the SDK must not free it as well.
  assert_eq!(mock_buffer_slices_deleted(b"hand-back-read"), 0);
  mock_release_held_slices();
  assert_eq!(mock_buffer_slices_deleted(b"hand-back-read"), 1);
}

#[test]
fn test_inject_write_buffer_slice_hands_back_the_range() {
  MOCK_WRITE_BUFFER_SLICES
    .with(|slices| slices.borrow_mut().push_back(b"hand-back-write".to_vec()));
  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  let slice = filter.take_write_buffer_front_slice().unwrap();
  let length = slice.len();
  assert!(filter
    .inject_write_buffer_slice(slice, 0 .. length, false)
    .is_ok());
  assert_eq!(
    MOCK_HANDED_BACK.with(|handed| std::mem::take(&mut *handed.borrow_mut())),
    vec![("write", b"hand-back-write".to_vec(), 0, length, false)]
  );
  assert_eq!(mock_buffer_slices_deleted(b"hand-back-write"), 0);
  mock_release_held_slices();
  assert_eq!(mock_buffer_slices_deleted(b"hand-back-write"), 1);
}

#[test]
#[allow(clippy::reversed_empty_ranges)]
fn test_inject_buffer_slice_outside_the_slice_returns_it() {
  MOCK_READ_BUFFER_SLICES.with(|slices| slices.borrow_mut().push_back(b"out-of-range".to_vec()));
  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  let slice = filter.take_read_buffer_front_slice().unwrap();
  let slice = filter
    .inject_read_buffer_slice(slice, 4 .. 13, false)
    .unwrap_err();
  let slice = filter
    .inject_read_buffer_slice(slice, 13 .. 13, false)
    .unwrap_err();
  let slice = filter
    .inject_write_buffer_slice(slice, 4 .. 2, false)
    .unwrap_err();
  // Envoy is never asked, and the caller gets back the same bytes to use or drop.
  assert!(MOCK_HANDED_BACK.with(|handed| handed.borrow().is_empty()));
  assert_eq!(&*slice, b"out-of-range");
  assert_eq!(mock_buffer_slices_deleted(b"out-of-range"), 0);
  drop(slice);
  assert_eq!(mock_buffer_slices_deleted(b"out-of-range"), 1);
}

#[test]
fn test_inject_buffer_slice_refused_returns_it() {
  MOCK_READ_BUFFER_SLICES.with(|slices| slices.borrow_mut().push_back(b"refused-slice".to_vec()));
  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  let slice = filter.take_read_buffer_front_slice().unwrap();
  MOCK_HAND_BACK_REFUSES.set(true);
  let slice = filter
    .inject_read_buffer_slice(slice, 0 .. 7, false)
    .unwrap_err();
  let slice = filter
    .inject_write_buffer_slice(slice, 0 .. 7, false)
    .unwrap_err();
  MOCK_HAND_BACK_REFUSES.set(false);
  assert_eq!(&*slice, b"refused-slice");
  assert_eq!(mock_buffer_slices_deleted(b"refused-slice"), 0);
  drop(slice);
  assert_eq!(mock_buffer_slices_deleted(b"refused-slice"), 1);
}

#[test]
fn test_inject_buffer_slice_for_test_copies_the_range() {
  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  let slice = EnvoyBufferSlice::new_for_test(b"test-slice".to_vec());
  assert!(filter
    .inject_read_buffer_slice(slice, 5 .. 10, true)
    .is_ok());
  let slice = EnvoyBufferSlice::new_for_test(b"test-write".to_vec());
  assert!(filter
    .inject_write_buffer_slice(slice, 0 .. 4, false)
    .is_ok());
  assert_eq!(
    MOCK_INJECTED.with(|injected| std::mem::take(&mut *injected.borrow_mut())),
    vec![
      ("read", b"slice".to_vec(), true),
      ("write", b"test".to_vec(), false)
    ]
  );
  // Neither slice reaches Envoy, which has nothing behind them to take or free.
  assert!(MOCK_HANDED_BACK.with(|handed| handed.borrow().is_empty()));
  assert_eq!(
    MOCK_NULL_BUFFER_SLICE_DELETES.load(std::sync::atomic::Ordering::SeqCst),
    0
  );
}

// =============================================================================
// Connection State and Flow Control Tests
// =============================================================================

#[test]
fn test_get_connection_state() {
  reset_mock_connection_state();

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  // Default state is Open.
  assert_eq!(
    filter.get_connection_state(),
    abi::envoy_dynamic_module_type_network_connection_state::Open
  );

  // Test Closing state.
  set_mock_connection_state(abi::envoy_dynamic_module_type_network_connection_state::Closing);
  assert_eq!(
    filter.get_connection_state(),
    abi::envoy_dynamic_module_type_network_connection_state::Closing
  );

  // Test Closed state.
  set_mock_connection_state(abi::envoy_dynamic_module_type_network_connection_state::Closed);
  assert_eq!(
    filter.get_connection_state(),
    abi::envoy_dynamic_module_type_network_connection_state::Closed
  );
}

#[test]
fn test_half_close_enabled() {
  reset_mock_connection_state();

  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  // Default is disabled.
  assert!(!filter.is_half_close_enabled());

  // Enable half-close.
  filter.enable_half_close(true);
  assert!(filter.is_half_close_enabled());

  // Disable half-close.
  filter.enable_half_close(false);
  assert!(!filter.is_half_close_enabled());
}

#[test]
fn test_read_disable() {
  reset_mock_connection_state();

  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  // Default read is enabled.
  assert!(filter.read_enabled());

  // Disable reads (should transition to disabled).
  let status = filter.read_disable(true);
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_network_read_disable_status::TransitionedToReadDisabled
  );
  assert!(!filter.read_enabled());

  // Disable reads again (should indicate still disabled).
  let status = filter.read_disable(true);
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_network_read_disable_status::StillReadDisabled
  );
  assert!(!filter.read_enabled());

  // Enable reads (should transition to enabled).
  let status = filter.read_disable(false);
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_network_read_disable_status::TransitionedToReadEnabled
  );
  assert!(filter.read_enabled());

  // Enable reads again (should indicate no transition).
  let status = filter.read_disable(false);
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_network_read_disable_status::NoTransition
  );
  assert!(filter.read_enabled());
}

#[test]
fn test_buffer_limits() {
  reset_mock_connection_state();

  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  // Default buffer limit is 0.
  assert_eq!(filter.get_buffer_limit(), 0);

  // Set buffer limit.
  filter.set_buffer_limits(16384);
  assert_eq!(filter.get_buffer_limit(), 16384);

  // Set different buffer limit.
  filter.set_buffer_limits(32768);
  assert_eq!(filter.get_buffer_limit(), 32768);
}

#[test]
fn test_above_high_watermark() {
  reset_mock_connection_state();

  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  // Default is not above high watermark.
  assert!(!filter.above_high_watermark());

  // Set above high watermark.
  MOCK_ABOVE_HIGH_WATERMARK.set(true);
  assert!(filter.above_high_watermark());

  // Clear above high watermark.
  MOCK_ABOVE_HIGH_WATERMARK.set(false);
  assert!(!filter.above_high_watermark());
}

#[test]
fn test_connection_write_buffer_length() {
  let _guard = lock_write_buffer_mocks();
  reset_write_buffer_mocks();
  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  assert_eq!(filter.get_connection_write_buffer_length(), Some(0));
  MOCK_CONNECTION_WRITE_BUFFER_LENGTH.store(4096, std::sync::atomic::Ordering::SeqCst);
  assert_eq!(filter.get_connection_write_buffer_length(), Some(4096));
  // A connection that doesn't report it, such as QUIC.
  MOCK_CONNECTION_WRITE_BUFFER_LENGTH.store(u64::MAX, std::sync::atomic::Ordering::SeqCst);
  assert_eq!(filter.get_connection_write_buffer_length(), None);
  reset_write_buffer_mocks();
}

#[test]
fn test_enable_write_buffer_drained_events() {
  let _guard = lock_write_buffer_mocks();
  reset_write_buffer_mocks();
  let mut filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  assert!(filter.enable_write_buffer_drained_events());
  assert!(MOCK_WRITE_BUFFER_DRAINED_EVENTS_ENABLED.load(std::sync::atomic::Ordering::SeqCst));
  reset_write_buffer_mocks();
  MOCK_CONNECTION_WRITE_BUFFER_LENGTH.store(u64::MAX, std::sync::atomic::Ordering::SeqCst);
  assert!(!filter.enable_write_buffer_drained_events());
  assert!(!MOCK_WRITE_BUFFER_DRAINED_EVENTS_ENABLED.load(std::sync::atomic::Ordering::SeqCst));
  reset_write_buffer_mocks();
}

// Recorded state of the network filter timer stubs. A non-null `timer_new` result is a fixed
// address that the stubs never dereference.
static MOCK_NETWORK_TIMER_AVAILABLE: AtomicBool = AtomicBool::new(true);
static MOCK_NETWORK_TIMER_DELAY_MS: std::sync::atomic::AtomicU64 =
  std::sync::atomic::AtomicU64::new(0);
static MOCK_NETWORK_TIMER_ENABLED: AtomicBool = AtomicBool::new(false);
static MOCK_NETWORK_TIMER_DELETED: AtomicBool = AtomicBool::new(false);
static MOCK_NETWORK_TIMER_BYTE: u8 = 0;

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_timer_new(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
) -> abi::envoy_dynamic_module_type_network_filter_timer_module_ptr {
  if !MOCK_NETWORK_TIMER_AVAILABLE.load(std::sync::atomic::Ordering::SeqCst) {
    return std::ptr::null_mut();
  }
  &MOCK_NETWORK_TIMER_BYTE as *const u8 as *mut std::ffi::c_void
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_timer_enable(
  _timer_ptr: abi::envoy_dynamic_module_type_network_filter_timer_module_ptr,
  delay_milliseconds: u64,
) {
  MOCK_NETWORK_TIMER_DELAY_MS.store(delay_milliseconds, std::sync::atomic::Ordering::SeqCst);
  MOCK_NETWORK_TIMER_ENABLED.store(true, std::sync::atomic::Ordering::SeqCst);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_timer_disable(
  _timer_ptr: abi::envoy_dynamic_module_type_network_filter_timer_module_ptr,
) {
  MOCK_NETWORK_TIMER_ENABLED.store(false, std::sync::atomic::Ordering::SeqCst);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_timer_enabled(
  _timer_ptr: abi::envoy_dynamic_module_type_network_filter_timer_module_ptr,
) -> bool {
  MOCK_NETWORK_TIMER_ENABLED.load(std::sync::atomic::Ordering::SeqCst)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_timer_delete(
  _timer_ptr: abi::envoy_dynamic_module_type_network_filter_timer_module_ptr,
) {
  MOCK_NETWORK_TIMER_DELETED.store(true, std::sync::atomic::Ordering::SeqCst);
}

// The timer stubs share global state, so the tests that use them run one at a time.
static NETWORK_TIMER_TEST_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

fn reset_network_timer_mocks() {
  MOCK_NETWORK_TIMER_AVAILABLE.store(true, std::sync::atomic::Ordering::SeqCst);
  MOCK_NETWORK_TIMER_DELAY_MS.store(0, std::sync::atomic::Ordering::SeqCst);
  MOCK_NETWORK_TIMER_ENABLED.store(false, std::sync::atomic::Ordering::SeqCst);
  MOCK_NETWORK_TIMER_DELETED.store(false, std::sync::atomic::Ordering::SeqCst);
}

#[test]
fn test_network_filter_new_timer_enable_disable_drop() {
  let _guard = NETWORK_TIMER_TEST_LOCK
    .lock()
    .unwrap_or_else(|e| e.into_inner());
  reset_network_timer_mocks();
  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  let timer = filter.new_timer().expect("timer should be created");
  assert_ne!(timer.id(), 0);
  assert!(!timer.enabled());
  timer.enable(std::time::Duration::from_millis(250));
  assert!(timer.enabled());
  assert_eq!(
    MOCK_NETWORK_TIMER_DELAY_MS.load(std::sync::atomic::Ordering::SeqCst),
    250
  );
  timer.disable();
  assert!(!timer.enabled());
  assert!(!MOCK_NETWORK_TIMER_DELETED.load(std::sync::atomic::Ordering::SeqCst));
  drop(timer);
  assert!(MOCK_NETWORK_TIMER_DELETED.load(std::sync::atomic::Ordering::SeqCst));
  reset_network_timer_mocks();
}

#[test]
fn test_network_filter_timer_enable_saturates_huge_delay() {
  let _guard = NETWORK_TIMER_TEST_LOCK
    .lock()
    .unwrap_or_else(|e| e.into_inner());
  reset_network_timer_mocks();
  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  let timer = filter.new_timer().expect("timer should be created");
  timer.enable(std::time::Duration::from_secs(u64::MAX));
  assert_eq!(
    MOCK_NETWORK_TIMER_DELAY_MS.load(std::sync::atomic::Ordering::SeqCst),
    u64::MAX
  );
  drop(timer);
  reset_network_timer_mocks();
}

#[test]
fn test_network_filter_new_timer_returns_none_when_unavailable() {
  let _guard = NETWORK_TIMER_TEST_LOCK
    .lock()
    .unwrap_or_else(|e| e.into_inner());
  reset_network_timer_mocks();
  MOCK_NETWORK_TIMER_AVAILABLE.store(false, std::sync::atomic::Ordering::SeqCst);
  let filter = EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  assert!(filter.new_timer().is_none());
  assert!(!MOCK_NETWORK_TIMER_DELETED.load(std::sync::atomic::Ordering::SeqCst));
  reset_network_timer_mocks();
}

#[test]
fn test_network_filter_timer_fired_callback() {
  let _guard = NETWORK_TIMER_TEST_LOCK
    .lock()
    .unwrap_or_else(|e| e.into_inner());
  reset_network_timer_mocks();
  struct TestNetworkFilterConfig;
  impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for TestNetworkFilterConfig {
    fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
      Box::new(TestNetworkFilter)
    }
  }
  static FIRED_TIMER_ID: AtomicUsize = AtomicUsize::new(0);
  struct TestNetworkFilter;
  impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for TestNetworkFilter {
    fn on_timer_fired(&self, _envoy_filter: &mut ENF, timer: &dyn EnvoyNetworkFilterTimer) {
      FIRED_TIMER_ID.store(timer.id(), std::sync::atomic::Ordering::SeqCst);
      // Re-arming through the non-owning reference keeps the timer periodic.
      timer.enable(std::time::Duration::from_millis(40));
    }
  }
  let mut filter_config = TestNetworkFilterConfig;
  let filter = network::envoy_dynamic_module_on_network_filter_new_impl(
    &mut EnvoyNetworkFilterImpl {
      raw: std::ptr::null_mut(),
    },
    &mut filter_config,
  );
  let timer_ptr = &MOCK_NETWORK_TIMER_BYTE as *const u8 as *mut std::ffi::c_void;
  envoy_dynamic_module_on_network_filter_timer_fired(std::ptr::null_mut(), filter, timer_ptr);
  assert_eq!(
    FIRED_TIMER_ID.load(std::sync::atomic::Ordering::SeqCst),
    timer_ptr as usize
  );
  assert!(MOCK_NETWORK_TIMER_ENABLED.load(std::sync::atomic::Ordering::SeqCst));
  assert_eq!(
    MOCK_NETWORK_TIMER_DELAY_MS.load(std::sync::atomic::Ordering::SeqCst),
    40
  );
  // The non-owning reference must not delete the timer.
  assert!(!MOCK_NETWORK_TIMER_DELETED.load(std::sync::atomic::Ordering::SeqCst));
  envoy_dynamic_module_on_network_filter_destroy(filter);
  reset_network_timer_mocks();
}

#[test]
fn test_network_filter_timer_fired_default_is_noop() {
  struct TestNetworkFilterConfig;
  impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for TestNetworkFilterConfig {
    fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
      Box::new(TestNetworkFilter)
    }
  }
  struct TestNetworkFilter;
  impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for TestNetworkFilter {}
  let mut filter_config = TestNetworkFilterConfig;
  let filter = network::envoy_dynamic_module_on_network_filter_new_impl(
    &mut EnvoyNetworkFilterImpl {
      raw: std::ptr::null_mut(),
    },
    &mut filter_config,
  );
  envoy_dynamic_module_on_network_filter_timer_fired(
    std::ptr::null_mut(),
    filter,
    std::ptr::null_mut(),
  );
  envoy_dynamic_module_on_network_filter_destroy(filter);
}

#[test]
fn test_network_filter_write_buffer_drained_callback() {
  struct TestNetworkFilterConfig;
  impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for TestNetworkFilterConfig {
    fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
      Box::new(TestNetworkFilter)
    }
  }
  static ON_WRITE_BUFFER_DRAINED_CALLED: AtomicBool = AtomicBool::new(false);
  struct TestNetworkFilter;
  impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for TestNetworkFilter {
    fn on_write_buffer_drained(&self, _envoy_filter: &mut ENF) {
      ON_WRITE_BUFFER_DRAINED_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }
  let mut filter_config = TestNetworkFilterConfig;
  let filter = network::envoy_dynamic_module_on_network_filter_new_impl(
    &mut EnvoyNetworkFilterImpl {
      raw: std::ptr::null_mut(),
    },
    &mut filter_config,
  );
  envoy_dynamic_module_on_network_filter_write_buffer_drained(std::ptr::null_mut(), filter);
  envoy_dynamic_module_on_network_filter_destroy(filter);
  assert!(ON_WRITE_BUFFER_DRAINED_CALLED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_network_filter_watermark_callbacks() {
  struct TestNetworkFilterConfig;
  impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for TestNetworkFilterConfig {
    fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
      Box::new(TestNetworkFilter)
    }
  }

  static ON_ABOVE_HIGH_WATERMARK_CALLED: AtomicBool = AtomicBool::new(false);
  static ON_BELOW_LOW_WATERMARK_CALLED: AtomicBool = AtomicBool::new(false);

  struct TestNetworkFilter;
  impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for TestNetworkFilter {
    fn on_above_write_buffer_high_watermark(&self, _envoy_filter: &mut ENF) {
      ON_ABOVE_HIGH_WATERMARK_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
    }

    fn on_below_write_buffer_low_watermark(&self, _envoy_filter: &mut ENF) {
      ON_BELOW_LOW_WATERMARK_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let mut filter_config = TestNetworkFilterConfig;
  let filter = network::envoy_dynamic_module_on_network_filter_new_impl(
    &mut EnvoyNetworkFilterImpl {
      raw: std::ptr::null_mut(),
    },
    &mut filter_config,
  );

  // Call the watermark event hooks.
  envoy_dynamic_module_on_network_filter_above_write_buffer_high_watermark(
    std::ptr::null_mut(),
    filter,
  );
  envoy_dynamic_module_on_network_filter_below_write_buffer_low_watermark(
    std::ptr::null_mut(),
    filter,
  );

  envoy_dynamic_module_on_network_filter_destroy(filter);

  assert!(ON_ABOVE_HIGH_WATERMARK_CALLED.load(std::sync::atomic::Ordering::SeqCst));
  assert!(ON_BELOW_LOW_WATERMARK_CALLED.load(std::sync::atomic::Ordering::SeqCst));
}

// =============================================================================
// Bootstrap Extension FFI stubs for testing.
// =============================================================================

pub mod config_snapshot_stubs {
  use super::*;
  use crate::abi::envoy_dynamic_module_type_bootstrap_config_snapshot_result as SnapshotResult;
  use std::sync::atomic::Ordering;
  use std::sync::Arc;

  #[derive(Default)]
  pub struct TestHost {
    pub providers: Vec<String>,
    pub name_regex: Option<String>,
    pub snapshot: Option<TestSnapshot>,
    pub result: Option<SnapshotResult>,
  }

  pub struct TestSnapshot {
    pub json: Option<Vec<u8>>,
    pub drops: Arc<AtomicUsize>,
  }

  impl Drop for TestSnapshot {
    fn drop(&mut self) {
      self.drops.fetch_add(1, Ordering::Relaxed);
    }
  }

  #[no_mangle]
  extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_new(
    host: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    providers: *const abi::envoy_dynamic_module_type_module_buffer,
    count: usize,
    name_regex: abi::envoy_dynamic_module_type_module_buffer,
    output: *mut abi::envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr,
  ) -> SnapshotResult {
    let host = unsafe { &mut *host.cast::<TestHost>() };
    let providers = unsafe { crate::ffi_helpers::slice_from_raw_or_empty(providers, count) };
    host.providers = providers
      .iter()
      .map(|provider| {
        let bytes = unsafe {
          crate::ffi_helpers::slice_from_raw_or_empty(provider.ptr.cast::<u8>(), provider.length)
        };
        std::str::from_utf8(bytes).unwrap().to_owned()
      })
      .collect();
    host.name_regex = if name_regex.ptr.is_null() {
      None
    } else {
      let bytes = unsafe {
        crate::ffi_helpers::slice_from_raw_or_empty(name_regex.ptr.cast::<u8>(), name_regex.length)
      };
      Some(std::str::from_utf8(bytes).unwrap().to_owned())
    };
    unsafe { *output = std::ptr::null_mut() };
    if let Some(result) = host.result {
      return result;
    }
    let Some(snapshot) = host.snapshot.take() else {
      return SnapshotResult::Unavailable;
    };
    unsafe { *output = Box::into_raw(Box::new(snapshot)).cast() };
    SnapshotResult::Success
  }

  #[no_mangle]
  extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_serialize(
    raw: abi::envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr,
    callback: abi::envoy_dynamic_module_type_bootstrap_extension_config_snapshot_json_fn,
    user_data: *mut std::ffi::c_void,
  ) -> bool {
    let snapshot = unsafe { &*raw.cast::<TestSnapshot>() };
    let Some(json) = &snapshot.json else {
      return false;
    };
    unsafe {
      callback.unwrap()(
        abi::envoy_dynamic_module_type_envoy_buffer {
          ptr: json.as_ptr().cast(),
          length: json.len(),
        },
        user_data,
      );
    }
    true
  }

  #[no_mangle]
  extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_config_snapshot_delete(
    raw: abi::envoy_dynamic_module_type_bootstrap_extension_config_snapshot_module_ptr,
  ) {
    drop(unsafe { Box::from_raw(raw.cast::<TestSnapshot>()) });
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_new(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
) -> abi::envoy_dynamic_module_type_bootstrap_extension_config_scheduler_module_ptr {
  std::ptr::null_mut()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_delete(
  _ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_scheduler_module_ptr,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_config_scheduler_commit(
  _ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_scheduler_module_ptr,
  _event_id: u64,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_config_signal_init_complete(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_http_callout(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  _callout_id_out: *mut u64,
  _cluster_name: abi::envoy_dynamic_module_type_module_buffer,
  _headers: *mut abi::envoy_dynamic_module_type_module_http_header,
  _headers_size: usize,
  _body: abi::envoy_dynamic_module_type_module_buffer,
  _timeout_milliseconds: u64,
) -> abi::envoy_dynamic_module_type_http_callout_init_result {
  abi::envoy_dynamic_module_type_http_callout_init_result::CannotCreateRequest
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_get_counter_value(
  _extension_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _value_ptr: *mut u64,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_get_gauge_value(
  _extension_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _value_ptr: *mut u64,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_get_histogram_summary(
  _extension_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _sample_count_ptr: *mut u64,
  _sample_sum_ptr: *mut f64,
) -> bool {
  false
}

// Drive a stats iterator callback over a fixed set of entries, honoring the Stop action. This lets
// the SDK counter and gauge iterator trampolines be exercised from unit tests.
fn drive_stat_iterator(
  iterator_fn: ::std::option::Option<
    unsafe extern "C" fn(
      abi::envoy_dynamic_module_type_envoy_buffer,
      u64,
      *mut std::os::raw::c_void,
    ) -> abi::envoy_dynamic_module_type_stats_iteration_action,
  >,
  user_data: *mut std::os::raw::c_void,
  entries: &[(&str, u64)],
) {
  let Some(callback) = iterator_fn else {
    return;
  };
  for (name, value) in entries {
    let name_buffer = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: name.as_ptr() as *mut _,
      length: name.len(),
    };
    let action = unsafe { callback(name_buffer, *value, user_data) };
    if matches!(
      action,
      abi::envoy_dynamic_module_type_stats_iteration_action::Stop
    ) {
      break;
    }
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_iterate_counters(
  _extension_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
  iterator_fn: abi::envoy_dynamic_module_type_counter_iterator_fn,
  user_data: *mut std::os::raw::c_void,
) {
  drive_stat_iterator(
    iterator_fn,
    user_data,
    &[("iter.counter.a", 1), ("iter.counter.b", 2)],
  );
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_iterate_gauges(
  _extension_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
  iterator_fn: abi::envoy_dynamic_module_type_gauge_iterator_fn,
  user_data: *mut std::os::raw::c_void,
) {
  drive_stat_iterator(
    iterator_fn,
    user_data,
    &[("iter.gauge.a", 3), ("iter.gauge.b", 4)],
  );
}

#[test]
fn test_bootstrap_iterate_counters_visitor_panic_is_caught() {
  let extension = bootstrap::EnvoyBootstrapExtensionImpl::new(std::ptr::null_mut());
  let mut visited = 0usize;
  // A panicking visitor must be caught inside the trampoline rather than unwinding across the C
  // boundary and aborting Envoy. Iteration stops at the panicking entry.
  extension.iterate_counters(&mut |_name, _value| {
    visited += 1;
    panic!("intentional panic in counter visitor");
  });
  assert_eq!(visited, 1);
}

#[test]
fn test_bootstrap_iterate_gauges_visitor_panic_is_caught() {
  let extension = bootstrap::EnvoyBootstrapExtensionImpl::new(std::ptr::null_mut());
  let mut visited = 0usize;
  extension.iterate_gauges(&mut |_name, _value| {
    visited += 1;
    panic!("intentional panic in gauge visitor");
  });
  assert_eq!(visited, 1);
}

#[test]
fn test_bootstrap_iterate_counters_continue_and_stop() {
  let extension = bootstrap::EnvoyBootstrapExtensionImpl::new(std::ptr::null_mut());

  // Returning true visits every entry the host offers.
  let mut all = Vec::new();
  extension.iterate_counters(&mut |name, value| {
    all.push((name.to_string(), value));
    true
  });
  assert_eq!(
    all,
    vec![
      ("iter.counter.a".to_string(), 1),
      ("iter.counter.b".to_string(), 2),
    ]
  );

  // Returning false stops iteration after the first entry.
  let mut visited = 0usize;
  extension.iterate_counters(&mut |_name, _value| {
    visited += 1;
    false
  });
  assert_eq!(visited, 1);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_get_active_resource_names(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  _kind: abi::envoy_dynamic_module_type_bootstrap_active_resource_kind,
  _name_fn: abi::envoy_dynamic_module_type_bootstrap_active_resource_name_fn,
  _user_data: *mut std::os::raw::c_void,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_config_define_counter(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_names_length: usize,
  _counter_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_config_increment_counter(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_config_define_gauge(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_names_length: usize,
  _gauge_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_config_set_gauge(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_config_increment_gauge(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_config_decrement_gauge(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_config_define_histogram(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_names_length: usize,
  _histogram_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_config_record_histogram_value(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_timer_new(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
) -> abi::envoy_dynamic_module_type_bootstrap_extension_timer_module_ptr {
  std::ptr::null_mut()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_timer_enable(
  _timer_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_timer_module_ptr,
  _delay_milliseconds: u64,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_timer_disable(
  _timer_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_timer_module_ptr,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_timer_enabled(
  _timer_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_timer_module_ptr,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_timer_delete(
  _timer_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_timer_module_ptr,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_file_watcher_add_watch(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  _path: abi::envoy_dynamic_module_type_module_buffer,
  _events: u32,
) -> bool {
  false
}

// Thread-local used by the test mock to capture the response body set via the callback.
thread_local! {
  static TEST_ADMIN_RESPONSE: std::cell::RefCell<String> =
    const { std::cell::RefCell::new(String::new()) };
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_admin_set_response(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  response_body: abi::envoy_dynamic_module_type_module_buffer,
) {
  if !response_body.ptr.is_null() && response_body.length > 0 {
    let s = unsafe {
      std::str::from_utf8_unchecked(std::slice::from_raw_parts(
        response_body.ptr as *const u8,
        response_body.length,
      ))
    };
    TEST_ADMIN_RESPONSE.with(|cell| {
      *cell.borrow_mut() = s.to_string();
    });
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_register_admin_handler(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  _path_prefix: abi::envoy_dynamic_module_type_module_buffer,
  _help_text: abi::envoy_dynamic_module_type_module_buffer,
  _removable: bool,
  _mutates_server_state: bool,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_remove_admin_handler(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  _path_prefix: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_lifecycle(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_enable_listener_lifecycle(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_enable_secret_lifecycle(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_enable_runtime_update(
  _extension_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_envoy_ptr,
  _key: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_run_on_all_workers(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  event_id: u64,
) -> bool {
  event_id == 7
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_enable_cluster_writer(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
) -> bool {
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_add_or_update(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  cluster_name: abi::envoy_dynamic_module_type_module_buffer,
  cluster: abi::envoy_dynamic_module_type_module_buffer,
  version_info: abi::envoy_dynamic_module_type_module_buffer,
  update_id_out: *mut u64,
) -> abi::envoy_dynamic_module_type_bootstrap_cluster_writer_update_result {
  // Reports the argument lengths through the update ID so that the test can check them.
  unsafe {
    *update_id_out =
      (cluster_name.length * 10000 + cluster.length * 100 + version_info.length) as u64;
  }
  abi::envoy_dynamic_module_type_bootstrap_cluster_writer_update_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_cluster_writer_remove(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  _cluster_name: abi::envoy_dynamic_module_type_module_buffer,
) -> abi::envoy_dynamic_module_type_bootstrap_cluster_writer_removal_result {
  abi::envoy_dynamic_module_type_bootstrap_cluster_writer_removal_result::NotFound
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_enable_listener_writer(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
) -> bool {
  // Differs from the cluster writer stub, so that the test notices crossed wires.
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_listener_writer_add_or_update(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  listener_name: abi::envoy_dynamic_module_type_module_buffer,
  listener: abi::envoy_dynamic_module_type_module_buffer,
  version_info: abi::envoy_dynamic_module_type_module_buffer,
  update_id_out: *mut u64,
) -> abi::envoy_dynamic_module_type_bootstrap_listener_writer_update_result {
  // Reports the argument lengths through the update ID so that the test can check them.
  unsafe {
    *update_id_out =
      (listener_name.length * 10000 + listener.length * 100 + version_info.length) as u64;
  }
  abi::envoy_dynamic_module_type_bootstrap_listener_writer_update_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_listener_writer_remove(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  listener_name: abi::envoy_dynamic_module_type_module_buffer,
) -> abi::envoy_dynamic_module_type_bootstrap_listener_writer_removal_result {
  // Finds only the listener that the test removes, so that the test checks the name.
  let listener_name =
    unsafe { std::slice::from_raw_parts(listener_name.ptr as *const u8, listener_name.length) };
  if listener_name == b"writer.listener" {
    abi::envoy_dynamic_module_type_bootstrap_listener_writer_removal_result::Success
  } else {
    abi::envoy_dynamic_module_type_bootstrap_listener_writer_removal_result::NotFound
  }
}

// Counts its calls, since its result cannot differ from both other writer stubs.
static FILTER_CHAIN_CONFIG_WRITER_ENABLE_CALLS: AtomicUsize = AtomicUsize::new(0);

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_enable_filter_chain_config_writer(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
) -> bool {
  FILTER_CHAIN_CONFIG_WRITER_ENABLE_CALLS.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_add_or_update(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  filter_chain_name: abi::envoy_dynamic_module_type_module_buffer,
  filter_chain: abi::envoy_dynamic_module_type_module_buffer,
  update_id_out: *mut u64,
) -> abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_result {
  // Reports the argument lengths through the update ID so that the test can check them.
  unsafe {
    *update_id_out = (filter_chain_name.length * 100 + filter_chain.length) as u64;
  }
  abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_filter_chain_config_writer_remove(
  _extension_config_envoy_ptr: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
  filter_chain_name: abi::envoy_dynamic_module_type_module_buffer,
) -> abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_removal_result {
  // Finds only the filter chain that the test removes, so that the test checks the name.
  let filter_chain_name = unsafe {
    std::slice::from_raw_parts(filter_chain_name.ptr as *const u8, filter_chain_name.length)
  };
  if filter_chain_name == b"writer.chain" {
    abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_removal_result::Success
  } else {
    abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_removal_result::NotFound
  }
}

// =============================================================================
// Bootstrap Extension Tests
// =============================================================================

#[test]
fn test_bootstrap_extension_config_new_destroy() {
  static DROPPED: AtomicBool = AtomicBool::new(false);

  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }
  }
  impl Drop for TestBootstrapExtensionConfig {
    fn drop(&mut self) {
      DROPPED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}

  fn new_config(
    _envoy_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _name: &str,
    _config: &[u8],
  ) -> Option<Box<dyn BootstrapExtensionConfig>> {
    Some(Box::new(TestBootstrapExtensionConfig))
  }

  let mut envoy_config = bootstrap::EnvoyBootstrapExtensionConfigImpl::new(std::ptr::null_mut());
  let config_ptr = bootstrap::init_bootstrap_extension_config(
    &mut envoy_config,
    "test",
    b"config",
    &(new_config as NewBootstrapExtensionConfigFunction),
  );
  assert!(!config_ptr.is_null());

  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_config_destroy(config_ptr);
  }
  assert!(DROPPED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_bootstrap_extension_new_destroy() {
  static DROPPED: AtomicBool = AtomicBool::new(false);

  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}
  impl Drop for TestBootstrapExtension {
    fn drop(&mut self) {
      DROPPED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let config: Box<dyn BootstrapExtensionConfig> = Box::new(TestBootstrapExtensionConfig);
  let mut envoy_extension = bootstrap::EnvoyBootstrapExtensionImpl::new(std::ptr::null_mut());
  let extension_ptr =
    bootstrap::envoy_dynamic_module_on_bootstrap_extension_new_impl(&mut envoy_extension, &*config);
  assert!(!extension_ptr.is_null());

  envoy_dynamic_module_on_bootstrap_extension_destroy(extension_ptr);
  assert!(DROPPED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_bootstrap_extension_drain_started() {
  static DRAIN_CALLED: AtomicBool = AtomicBool::new(false);

  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {
    fn on_drain_started(&mut self, _envoy_extension: &mut dyn EnvoyBootstrapExtension) {
      DRAIN_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let config: Box<dyn BootstrapExtensionConfig> = Box::new(TestBootstrapExtensionConfig);
  let mut envoy_extension = bootstrap::EnvoyBootstrapExtensionImpl::new(std::ptr::null_mut());
  let extension_ptr =
    bootstrap::envoy_dynamic_module_on_bootstrap_extension_new_impl(&mut envoy_extension, &*config);

  envoy_dynamic_module_on_bootstrap_extension_drain_started(std::ptr::null_mut(), extension_ptr);

  assert!(DRAIN_CALLED.load(std::sync::atomic::Ordering::SeqCst));

  envoy_dynamic_module_on_bootstrap_extension_destroy(extension_ptr);
}

#[test]
fn test_bootstrap_extension_shutdown() {
  static SHUTDOWN_CALLED: AtomicBool = AtomicBool::new(false);
  static COMPLETION_CALLED: AtomicBool = AtomicBool::new(false);

  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {
    fn on_shutdown(
      &mut self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
      completion: CompletionCallback,
    ) {
      SHUTDOWN_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
      completion.done();
    }
  }

  unsafe extern "C" fn test_completion(context: *mut std::os::raw::c_void) {
    let flag = &*(context as *const AtomicBool);
    flag.store(true, std::sync::atomic::Ordering::SeqCst);
  }

  let config: Box<dyn BootstrapExtensionConfig> = Box::new(TestBootstrapExtensionConfig);
  let mut envoy_extension = bootstrap::EnvoyBootstrapExtensionImpl::new(std::ptr::null_mut());
  let extension_ptr =
    bootstrap::envoy_dynamic_module_on_bootstrap_extension_new_impl(&mut envoy_extension, &*config);

  envoy_dynamic_module_on_bootstrap_extension_shutdown(
    std::ptr::null_mut(),
    extension_ptr,
    Some(test_completion),
    &COMPLETION_CALLED as *const AtomicBool as *mut std::os::raw::c_void,
  );

  assert!(SHUTDOWN_CALLED.load(std::sync::atomic::Ordering::SeqCst));
  assert!(COMPLETION_CALLED.load(std::sync::atomic::Ordering::SeqCst));

  envoy_dynamic_module_on_bootstrap_extension_destroy(extension_ptr);
}

#[test]
fn test_bootstrap_extension_shutdown_default_calls_completion() {
  // Verify that the default on_shutdown implementation calls the completion callback.
  static COMPLETION_CALLED: AtomicBool = AtomicBool::new(false);

  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {
    // Use the default on_shutdown implementation.
  }

  unsafe extern "C" fn test_completion(context: *mut std::os::raw::c_void) {
    let flag = &*(context as *const AtomicBool);
    flag.store(true, std::sync::atomic::Ordering::SeqCst);
  }

  let config: Box<dyn BootstrapExtensionConfig> = Box::new(TestBootstrapExtensionConfig);
  let mut envoy_extension = bootstrap::EnvoyBootstrapExtensionImpl::new(std::ptr::null_mut());
  let extension_ptr =
    bootstrap::envoy_dynamic_module_on_bootstrap_extension_new_impl(&mut envoy_extension, &*config);

  envoy_dynamic_module_on_bootstrap_extension_shutdown(
    std::ptr::null_mut(),
    extension_ptr,
    Some(test_completion),
    &COMPLETION_CALLED as *const AtomicBool as *mut std::os::raw::c_void,
  );

  assert!(COMPLETION_CALLED.load(std::sync::atomic::Ordering::SeqCst));

  envoy_dynamic_module_on_bootstrap_extension_destroy(extension_ptr);
}

#[test]
fn test_bootstrap_extension_admin_request() {
  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }

    fn on_admin_request(
      &self,
      _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
      method: &str,
      path: &str,
      _body: &[u8],
    ) -> (u32, String) {
      (200, format!("method={} path={}", method, path))
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}

  fn new_config(
    _envoy_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _name: &str,
    _config: &[u8],
  ) -> Option<Box<dyn BootstrapExtensionConfig>> {
    Some(Box::new(TestBootstrapExtensionConfig))
  }

  let mut envoy_config = bootstrap::EnvoyBootstrapExtensionConfigImpl::new(std::ptr::null_mut());
  let config_ptr = bootstrap::init_bootstrap_extension_config(
    &mut envoy_config,
    "test",
    b"config",
    &(new_config as NewBootstrapExtensionConfigFunction),
  );
  assert!(!config_ptr.is_null());

  let method = "GET";
  let path = "/test_admin?key=val";
  let body = b"";

  let method_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: method.as_ptr() as *mut _,
    length: method.len(),
  };
  let path_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: path.as_ptr() as *mut _,
    length: path.len(),
  };
  let body_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: body.as_ptr() as *mut _,
    length: body.len(),
  };

  // Clear the test mock before calling.
  TEST_ADMIN_RESPONSE.with(|cell| cell.borrow_mut().clear());

  let status = unsafe {
    envoy_dynamic_module_on_bootstrap_extension_admin_request(
      std::ptr::null_mut(),
      config_ptr,
      method_buf,
      path_buf,
      body_buf,
    )
  };

  assert_eq!(status, 200);
  TEST_ADMIN_RESPONSE.with(|cell| {
    assert_eq!(*cell.borrow(), "method=GET path=/test_admin?key=val");
  });

  // Clean up.
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_config_destroy(config_ptr);
  }
}

#[test]
fn test_bootstrap_extension_admin_request_default() {
  // Verify that the default on_admin_request returns 404 with empty body.
  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}

  fn new_config(
    _envoy_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _name: &str,
    _config: &[u8],
  ) -> Option<Box<dyn BootstrapExtensionConfig>> {
    Some(Box::new(TestBootstrapExtensionConfig))
  }

  let mut envoy_config = bootstrap::EnvoyBootstrapExtensionConfigImpl::new(std::ptr::null_mut());
  let config_ptr = bootstrap::init_bootstrap_extension_config(
    &mut envoy_config,
    "test",
    b"config",
    &(new_config as NewBootstrapExtensionConfigFunction),
  );
  assert!(!config_ptr.is_null());

  let method = "GET";
  let path = "/test";
  let body = b"";

  let method_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: method.as_ptr() as *mut _,
    length: method.len(),
  };
  let path_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: path.as_ptr() as *mut _,
    length: path.len(),
  };
  let body_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: body.as_ptr() as *mut _,
    length: body.len(),
  };

  // Clear the test mock before calling.
  TEST_ADMIN_RESPONSE.with(|cell| cell.borrow_mut().clear());

  let status = unsafe {
    envoy_dynamic_module_on_bootstrap_extension_admin_request(
      std::ptr::null_mut(),
      config_ptr,
      method_buf,
      path_buf,
      body_buf,
    )
  };

  assert_eq!(status, 404);
  TEST_ADMIN_RESPONSE.with(|cell| {
    assert!(cell.borrow().is_empty());
  });

  // Clean up.
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_config_destroy(config_ptr);
  }
}

#[test]
fn test_bootstrap_extension_timer_fired_identity() {
  // Verify that the timer identity passed to on_timer_fired matches the raw pointer.
  static FIRED_TIMER_ID: AtomicUsize = AtomicUsize::new(0);

  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }

    fn on_timer_fired(
      &self,
      _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
      timer: &dyn EnvoyBootstrapExtensionTimer,
    ) {
      FIRED_TIMER_ID.store(timer.id(), std::sync::atomic::Ordering::SeqCst);
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}

  fn new_config(
    _envoy_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _name: &str,
    _config: &[u8],
  ) -> Option<Box<dyn BootstrapExtensionConfig>> {
    Some(Box::new(TestBootstrapExtensionConfig))
  }

  let mut envoy_config = bootstrap::EnvoyBootstrapExtensionConfigImpl::new(std::ptr::null_mut());
  let config_ptr = bootstrap::init_bootstrap_extension_config(
    &mut envoy_config,
    "test",
    b"config",
    &(new_config as NewBootstrapExtensionConfigFunction),
  );
  assert!(!config_ptr.is_null());

  // Use two different fake pointer values as timer identities.
  let fake_timer_a = 0xAAAA_usize as *mut std::os::raw::c_void;
  let fake_timer_b = 0xBBBB_usize as *mut std::os::raw::c_void;

  // Fire timer A and verify the recorded id matches.
  FIRED_TIMER_ID.store(0, std::sync::atomic::Ordering::SeqCst);
  envoy_dynamic_module_on_bootstrap_extension_timer_fired(
    std::ptr::null_mut(),
    config_ptr,
    fake_timer_a,
  );
  assert_eq!(
    FIRED_TIMER_ID.load(std::sync::atomic::Ordering::SeqCst),
    fake_timer_a as usize
  );

  // Fire timer B and verify the recorded id matches a different value.
  FIRED_TIMER_ID.store(0, std::sync::atomic::Ordering::SeqCst);
  envoy_dynamic_module_on_bootstrap_extension_timer_fired(
    std::ptr::null_mut(),
    config_ptr,
    fake_timer_b,
  );
  assert_eq!(
    FIRED_TIMER_ID.load(std::sync::atomic::Ordering::SeqCst),
    fake_timer_b as usize
  );

  // The two timer ids must be different.
  assert_ne!(fake_timer_a as usize, fake_timer_b as usize);

  // Clean up.
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_config_destroy(config_ptr);
  }
}

#[test]
fn test_bootstrap_extension_file_changed() {
  // Verify that path and events are correctly passed through on_file_changed.
  static FIRED_PATH: std::sync::Mutex<String> = std::sync::Mutex::new(String::new());
  static FIRED_EVENTS: AtomicU32 = AtomicU32::new(0);

  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }

    fn on_file_changed(
      &self,
      _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
      path: &str,
      events: u32,
    ) {
      *FIRED_PATH.lock().unwrap() = path.to_string();
      FIRED_EVENTS.store(events, std::sync::atomic::Ordering::SeqCst);
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}

  fn new_config(
    _envoy_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _name: &str,
    _config: &[u8],
  ) -> Option<Box<dyn BootstrapExtensionConfig>> {
    Some(Box::new(TestBootstrapExtensionConfig))
  }

  let mut envoy_config = bootstrap::EnvoyBootstrapExtensionConfigImpl::new(std::ptr::null_mut());
  let config_ptr = bootstrap::init_bootstrap_extension_config(
    &mut envoy_config,
    "test",
    b"config",
    &(new_config as NewBootstrapExtensionConfigFunction),
  );
  assert!(!config_ptr.is_null());

  // Fire with MovedTo event.
  let path = "test/path_a.txt";
  let path_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: path.as_ptr() as *mut _,
    length: path.len(),
  };
  envoy_dynamic_module_on_bootstrap_extension_file_changed(
    std::ptr::null_mut(),
    config_ptr,
    path_buf,
    FILE_WATCHER_EVENT_MOVED_TO,
  );
  assert_eq!(FIRED_PATH.lock().unwrap().as_str(), "test/path_a.txt");
  assert_eq!(
    FIRED_EVENTS.load(std::sync::atomic::Ordering::SeqCst),
    FILE_WATCHER_EVENT_MOVED_TO
  );

  // Fire with Modified event on different path.
  let path2 = "test/path_b.txt";
  let path_buf2 = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: path2.as_ptr() as *mut _,
    length: path2.len(),
  };
  envoy_dynamic_module_on_bootstrap_extension_file_changed(
    std::ptr::null_mut(),
    config_ptr,
    path_buf2,
    FILE_WATCHER_EVENT_MODIFIED,
  );
  assert_eq!(FIRED_PATH.lock().unwrap().as_str(), "test/path_b.txt");
  assert_eq!(
    FIRED_EVENTS.load(std::sync::atomic::Ordering::SeqCst),
    FILE_WATCHER_EVENT_MODIFIED
  );

  // Clean up.
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_config_destroy(config_ptr);
  }
}

// =============================================================================
// Cert Validator callback stubs.
// =============================================================================

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cert_validator_set_error_details(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_cert_validator_config_envoy_ptr,
  _error_details: abi::envoy_dynamic_module_type_module_buffer,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cert_validator_set_filter_state(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_cert_validator_config_envoy_ptr,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  _value: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cert_validator_get_filter_state(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_cert_validator_config_envoy_ptr,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  _value_out: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  false
}

// =============================================================================
// Cert Validator tests.
// =============================================================================

#[test]
fn test_cert_validator_config_new_and_destroy() {
  struct TestCertValidatorConfig;
  impl cert_validator::CertValidatorConfig for TestCertValidatorConfig {
    fn do_verify_cert_chain(
      &self,
      _envoy_cert_validator: &mut cert_validator::EnvoyCertValidator,
      _certs: &[&[u8]],
      _host_name: &str,
      _is_server: bool,
    ) -> cert_validator::ValidationResult {
      cert_validator::ValidationResult::successful()
    }
    fn get_ssl_verify_mode(&self, _handshaker_provides_certificates: bool) -> i32 {
      0x03
    }
    fn update_digest(&self) -> &[u8] {
      b"test"
    }
  }

  let new_config_fn: NewCertValidatorConfigFunction =
    |_name: &str, _config: &[u8]| -> Option<Box<dyn cert_validator::CertValidatorConfig>> {
      Some(Box::new(TestCertValidatorConfig))
    };

  let config_ptr = cert_validator::init_cert_validator_config("test", b"config", &new_config_fn);
  assert!(!config_ptr.is_null());

  unsafe {
    envoy_dynamic_module_on_cert_validator_config_destroy(config_ptr);
  }
}

#[test]
fn test_cert_validator_do_verify_cert_chain_successful() {
  struct TestCertValidatorConfig;
  impl cert_validator::CertValidatorConfig for TestCertValidatorConfig {
    fn do_verify_cert_chain(
      &self,
      _envoy_cert_validator: &mut cert_validator::EnvoyCertValidator,
      certs: &[&[u8]],
      host_name: &str,
      _is_server: bool,
    ) -> cert_validator::ValidationResult {
      assert_eq!(certs.len(), 1);
      assert_eq!(certs[0], b"cert_data");
      assert_eq!(host_name, "example.com");
      cert_validator::ValidationResult::successful()
    }
    fn get_ssl_verify_mode(&self, _handshaker_provides_certificates: bool) -> i32 {
      0x03
    }
    fn update_digest(&self) -> &[u8] {
      b"test"
    }
  }

  let config: Box<dyn cert_validator::CertValidatorConfig> = Box::new(TestCertValidatorConfig);
  let config_ptr = Box::into_raw(Box::new(config)) as *const ::std::os::raw::c_void;

  let cert_data = b"cert_data";
  let mut cert_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: cert_data.as_ptr() as *const _,
    length: cert_data.len(),
  };
  let host_name = "example.com";
  let host_name_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: host_name.as_ptr() as *const _,
    length: host_name.len(),
  };

  let result = unsafe {
    envoy_dynamic_module_on_cert_validator_do_verify_cert_chain(
      std::ptr::null_mut(),
      config_ptr,
      &mut cert_buf as *mut _,
      1,
      host_name_buf,
      false,
    )
  };
  assert_eq!(
    result.status,
    abi::envoy_dynamic_module_type_cert_validator_validation_status::Successful
  );
  assert_eq!(
    result.detailed_status,
    abi::envoy_dynamic_module_type_cert_validator_client_validation_status::Validated
  );
  assert!(!result.has_tls_alert);

  unsafe {
    envoy_dynamic_module_on_cert_validator_config_destroy(config_ptr);
  }
}

#[test]
fn test_cert_validator_do_verify_cert_chain_failed() {
  struct TestCertValidatorConfig;
  impl cert_validator::CertValidatorConfig for TestCertValidatorConfig {
    fn do_verify_cert_chain(
      &self,
      _envoy_cert_validator: &mut cert_validator::EnvoyCertValidator,
      _certs: &[&[u8]],
      _host_name: &str,
      _is_server: bool,
    ) -> cert_validator::ValidationResult {
      cert_validator::ValidationResult::failed(
        cert_validator::ClientValidationStatus::Failed,
        Some(42),
        Some("test error".to_string()),
      )
    }
    fn get_ssl_verify_mode(&self, _handshaker_provides_certificates: bool) -> i32 {
      0x03
    }
    fn update_digest(&self) -> &[u8] {
      b"test"
    }
  }

  let config: Box<dyn cert_validator::CertValidatorConfig> = Box::new(TestCertValidatorConfig);
  let config_ptr = Box::into_raw(Box::new(config)) as *const ::std::os::raw::c_void;

  let cert_data = b"cert_data";
  let mut cert_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: cert_data.as_ptr() as *const _,
    length: cert_data.len(),
  };
  let host_name = "example.com";
  let host_name_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: host_name.as_ptr() as *const _,
    length: host_name.len(),
  };

  let result = unsafe {
    envoy_dynamic_module_on_cert_validator_do_verify_cert_chain(
      std::ptr::null_mut(),
      config_ptr,
      &mut cert_buf as *mut _,
      1,
      host_name_buf,
      false,
    )
  };
  assert_eq!(
    result.status,
    abi::envoy_dynamic_module_type_cert_validator_validation_status::Failed
  );
  assert_eq!(
    result.detailed_status,
    abi::envoy_dynamic_module_type_cert_validator_client_validation_status::Failed
  );
  assert!(result.has_tls_alert);
  assert_eq!(result.tls_alert, 42);

  unsafe {
    envoy_dynamic_module_on_cert_validator_config_destroy(config_ptr);
  }
}

#[test]
fn test_cert_validator_do_verify_cert_chain_with_null_certs_and_zero_count() {
  // TLS handshake with no client certificate: Envoy may pass `(certs=null, certs_count=0)`.
  // The FFI entry must accept this without dereferencing the null pointer.
  struct TestCertValidatorConfig;
  impl cert_validator::CertValidatorConfig for TestCertValidatorConfig {
    fn do_verify_cert_chain(
      &self,
      _envoy_cert_validator: &mut cert_validator::EnvoyCertValidator,
      certs: &[&[u8]],
      _host_name: &str,
      _is_server: bool,
    ) -> cert_validator::ValidationResult {
      assert!(certs.is_empty());
      cert_validator::ValidationResult::successful()
    }
    fn get_ssl_verify_mode(&self, _handshaker_provides_certificates: bool) -> i32 {
      0x03
    }
    fn update_digest(&self) -> &[u8] {
      b"test"
    }
  }

  let config: Box<dyn cert_validator::CertValidatorConfig> = Box::new(TestCertValidatorConfig);
  let config_ptr = Box::into_raw(Box::new(config)) as *const ::std::os::raw::c_void;

  let host_name = "example.com";
  let host_name_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: host_name.as_ptr() as *const _,
    length: host_name.len(),
  };

  let result = unsafe {
    envoy_dynamic_module_on_cert_validator_do_verify_cert_chain(
      std::ptr::null_mut(),
      config_ptr,
      std::ptr::null_mut(),
      0,
      host_name_buf,
      false,
    )
  };
  assert_eq!(
    result.status,
    abi::envoy_dynamic_module_type_cert_validator_validation_status::Successful
  );

  unsafe {
    envoy_dynamic_module_on_cert_validator_config_destroy(config_ptr);
  }
}

#[test]
fn test_cert_validator_do_verify_cert_chain_with_null_certs_and_nonzero_count_is_safe() {
  // Caller-side contract violation: `(certs=null, certs_count > 0)`. The FFI entry must log
  // and treat the cert list as empty rather than dereferencing the null pointer.
  struct TestCertValidatorConfig;
  impl cert_validator::CertValidatorConfig for TestCertValidatorConfig {
    fn do_verify_cert_chain(
      &self,
      _envoy_cert_validator: &mut cert_validator::EnvoyCertValidator,
      certs: &[&[u8]],
      _host_name: &str,
      _is_server: bool,
    ) -> cert_validator::ValidationResult {
      assert!(certs.is_empty());
      cert_validator::ValidationResult::failed(
        cert_validator::ClientValidationStatus::Failed,
        None,
        None,
      )
    }
    fn get_ssl_verify_mode(&self, _handshaker_provides_certificates: bool) -> i32 {
      0x03
    }
    fn update_digest(&self) -> &[u8] {
      b"test"
    }
  }

  let config: Box<dyn cert_validator::CertValidatorConfig> = Box::new(TestCertValidatorConfig);
  let config_ptr = Box::into_raw(Box::new(config)) as *const ::std::os::raw::c_void;

  let host_name = "example.com";
  let host_name_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: host_name.as_ptr() as *const _,
    length: host_name.len(),
  };

  let result = unsafe {
    envoy_dynamic_module_on_cert_validator_do_verify_cert_chain(
      std::ptr::null_mut(),
      config_ptr,
      std::ptr::null_mut(),
      5,
      host_name_buf,
      false,
    )
  };
  assert_eq!(
    result.status,
    abi::envoy_dynamic_module_type_cert_validator_validation_status::Failed
  );

  unsafe {
    envoy_dynamic_module_on_cert_validator_config_destroy(config_ptr);
  }
}

#[test]
fn test_cert_validator_filter_state_methods() {
  // Test that EnvoyCertValidator filter state methods call the ABI functions correctly.
  // In unit tests, the ABI functions are weak stubs that return false, so we verify
  // the methods handle the failure case gracefully.
  let mut envoy_validator = cert_validator::EnvoyCertValidator::new(std::ptr::null_mut());

  // set_filter_state should return false because the weak stub returns false.
  let result = envoy_validator.set_filter_state(b"key", b"value");
  assert!(!result);

  // get_filter_state should return None because the weak stub returns false.
  let result = envoy_validator.get_filter_state(b"key");
  assert!(result.is_none());
}

#[test]
fn test_cert_validator_get_ssl_verify_mode() {
  struct TestCertValidatorConfig;
  impl cert_validator::CertValidatorConfig for TestCertValidatorConfig {
    fn do_verify_cert_chain(
      &self,
      _envoy_cert_validator: &mut cert_validator::EnvoyCertValidator,
      _certs: &[&[u8]],
      _host_name: &str,
      _is_server: bool,
    ) -> cert_validator::ValidationResult {
      cert_validator::ValidationResult::successful()
    }
    fn get_ssl_verify_mode(&self, handshaker_provides_certificates: bool) -> i32 {
      if handshaker_provides_certificates {
        0x01
      } else {
        0x03
      }
    }
    fn update_digest(&self) -> &[u8] {
      b"test"
    }
  }

  let config: Box<dyn cert_validator::CertValidatorConfig> = Box::new(TestCertValidatorConfig);
  let config_ptr = Box::into_raw(Box::new(config)) as *const ::std::os::raw::c_void;

  let result =
    unsafe { envoy_dynamic_module_on_cert_validator_get_ssl_verify_mode(config_ptr, false) };
  assert_eq!(result, 0x03);

  let result =
    unsafe { envoy_dynamic_module_on_cert_validator_get_ssl_verify_mode(config_ptr, true) };
  assert_eq!(result, 0x01);

  unsafe {
    envoy_dynamic_module_on_cert_validator_config_destroy(config_ptr);
  }
}

#[test]
fn test_cert_validator_update_digest() {
  struct TestCertValidatorConfig;
  impl cert_validator::CertValidatorConfig for TestCertValidatorConfig {
    fn do_verify_cert_chain(
      &self,
      _envoy_cert_validator: &mut cert_validator::EnvoyCertValidator,
      _certs: &[&[u8]],
      _host_name: &str,
      _is_server: bool,
    ) -> cert_validator::ValidationResult {
      cert_validator::ValidationResult::successful()
    }
    fn get_ssl_verify_mode(&self, _handshaker_provides_certificates: bool) -> i32 {
      0x03
    }
    fn update_digest(&self) -> &[u8] {
      b"my_digest_data"
    }
  }

  let config: Box<dyn cert_validator::CertValidatorConfig> = Box::new(TestCertValidatorConfig);
  let config_ptr = Box::into_raw(Box::new(config)) as *const ::std::os::raw::c_void;

  let mut out_data = abi::envoy_dynamic_module_type_module_buffer {
    ptr: std::ptr::null(),
    length: 0,
  };
  unsafe {
    envoy_dynamic_module_on_cert_validator_update_digest(config_ptr, &mut out_data);
  }
  assert!(!out_data.ptr.is_null());
  assert_eq!(out_data.length, 14);
  let digest = unsafe { std::slice::from_raw_parts(out_data.ptr as *const u8, out_data.length) };
  assert_eq!(digest, b"my_digest_data");

  unsafe {
    envoy_dynamic_module_on_cert_validator_config_destroy(config_ptr);
  }
}

// =============================================================================
// TLS Certificate Selector callback stubs.
// =============================================================================

// A null selection context stands for a handshake without any of the requested state.
fn tls_certificate_selector_stub_result(
  context_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_context_envoy_ptr,
  value: &'static [u8],
  result_out: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  if context_envoy_ptr.is_null() {
    return false;
  }
  unsafe {
    *result_out = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: value.as_ptr() as *const _,
      length: value.len(),
    };
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_get_requested_server_name(
  context_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_context_envoy_ptr,
  result_out: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  tls_certificate_selector_stub_result(context_envoy_ptr, b"www.lyft.com", result_out)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_get_client_hello_extension(
  context_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_context_envoy_ptr,
  extension_type: u16,
  result_out: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  extension_type == 16
    && tls_certificate_selector_stub_result(context_envoy_ptr, b"\x00\x03\x02h2", result_out)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_get_filter_state(
  context_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_context_envoy_ptr,
  key: abi::envoy_dynamic_module_type_module_buffer,
  value_out: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  let key = unsafe { std::slice::from_raw_parts(key.ptr as *const u8, key.length) };
  key == b"tenant" && tls_certificate_selector_stub_result(context_envoy_ptr, b"lyft", value_out)
}

thread_local! {
  // The configuration callbacks received on this thread, so each test checks only its own calls.
  static TLS_CERTIFICATE_SELECTOR_CONFIG_CALLS: std::cell::RefCell<Vec<String>> =
    const { std::cell::RefCell::new(Vec::new()) };
}

// Stands for the Envoy side configuration, so the stubs can check that the SDK passes it on.
fn tls_certificate_selector_envoy_config(
) -> abi::envoy_dynamic_module_type_tls_certificate_selector_config_envoy_ptr {
  static ENVOY_CONFIG: u8 = 0;
  &ENVOY_CONFIG as *const u8 as *mut _
}

fn assert_tls_certificate_selector_envoy_config(
  config_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_config_envoy_ptr,
) {
  assert_eq!(config_envoy_ptr, tls_certificate_selector_envoy_config());
}

fn record_tls_certificate_selector_config_call(call: String) {
  TLS_CERTIFICATE_SELECTOR_CONFIG_CALLS.with(|calls| calls.borrow_mut().push(call));
}

fn take_tls_certificate_selector_config_calls() -> Vec<String> {
  TLS_CERTIFICATE_SELECTOR_CONFIG_CALLS.with(|calls| calls.take())
}

fn tls_certificate_selector_buffer_string(
  buffer: abi::envoy_dynamic_module_type_module_buffer,
) -> String {
  String::from_utf8_lossy(unsafe {
    crate::ffi_helpers::slice_from_raw_or_empty(buffer.ptr as *const u8, buffer.length)
  })
  .into_owned()
}

fn tls_certificate_selector_buffers_string(
  buffers: *mut abi::envoy_dynamic_module_type_module_buffer,
  length: usize,
) -> String {
  unsafe { crate::ffi_helpers::slice_from_raw_or_empty(buffers as *const _, length) }
    .iter()
    .map(|buffer| tls_certificate_selector_buffer_string(*buffer))
    .collect::<Vec<_>>()
    .join(",")
}

// Every metric gets the id 7, and a metric named "frozen" cannot be defined.
fn define_tls_certificate_selector_metric(
  kind: &str,
  name: abi::envoy_dynamic_module_type_module_buffer,
  label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  label_names_length: usize,
  id_out: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  let name = tls_certificate_selector_buffer_string(name);
  let labels = tls_certificate_selector_buffers_string(label_names, label_names_length);
  record_tls_certificate_selector_config_call(format!("define_{kind} {name} [{labels}]"));
  if name == "frozen" {
    return abi::envoy_dynamic_module_type_metrics_result::Frozen;
  }
  unsafe { *id_out = 7 };
  abi::envoy_dynamic_module_type_metrics_result::Success
}

fn record_tls_certificate_selector_metric(
  callback: &str,
  id: usize,
  label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  label_values_length: usize,
  value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  let labels = tls_certificate_selector_buffers_string(label_values, label_values_length);
  record_tls_certificate_selector_config_call(format!("{callback} {id} [{labels}] {value}"));
  if id == 7 {
    abi::envoy_dynamic_module_type_metrics_result::Success
  } else {
    abi::envoy_dynamic_module_type_metrics_result::MetricNotFound
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_config_define_counter(
  config_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_config_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
  label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  label_names_length: usize,
  counter_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  assert_tls_certificate_selector_envoy_config(config_envoy_ptr);
  define_tls_certificate_selector_metric(
    "counter",
    name,
    label_names,
    label_names_length,
    counter_id_ptr,
  )
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_config_increment_counter(
  config_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_config_envoy_ptr,
  id: usize,
  label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  label_values_length: usize,
  value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  assert_tls_certificate_selector_envoy_config(config_envoy_ptr);
  record_tls_certificate_selector_metric(
    "increment_counter",
    id,
    label_values,
    label_values_length,
    value,
  )
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_config_define_gauge(
  config_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_config_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
  label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  label_names_length: usize,
  gauge_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  assert_tls_certificate_selector_envoy_config(config_envoy_ptr);
  define_tls_certificate_selector_metric(
    "gauge",
    name,
    label_names,
    label_names_length,
    gauge_id_ptr,
  )
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_config_set_gauge(
  config_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_config_envoy_ptr,
  id: usize,
  label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  label_values_length: usize,
  value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  assert_tls_certificate_selector_envoy_config(config_envoy_ptr);
  record_tls_certificate_selector_metric("set_gauge", id, label_values, label_values_length, value)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_config_increment_gauge(
  config_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_config_envoy_ptr,
  id: usize,
  label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  label_values_length: usize,
  value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  assert_tls_certificate_selector_envoy_config(config_envoy_ptr);
  record_tls_certificate_selector_metric(
    "increment_gauge",
    id,
    label_values,
    label_values_length,
    value,
  )
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_config_decrement_gauge(
  config_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_config_envoy_ptr,
  id: usize,
  label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  label_values_length: usize,
  value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  assert_tls_certificate_selector_envoy_config(config_envoy_ptr);
  record_tls_certificate_selector_metric(
    "decrement_gauge",
    id,
    label_values,
    label_values_length,
    value,
  )
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_config_define_histogram(
  config_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_config_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
  label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  label_names_length: usize,
  histogram_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  assert_tls_certificate_selector_envoy_config(config_envoy_ptr);
  define_tls_certificate_selector_metric(
    "histogram",
    name,
    label_names,
    label_names_length,
    histogram_id_ptr,
  )
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_config_record_histogram_value(
  config_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_config_envoy_ptr,
  id: usize,
  label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  label_values_length: usize,
  value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  assert_tls_certificate_selector_envoy_config(config_envoy_ptr);
  record_tls_certificate_selector_metric(
    "record_histogram_value",
    id,
    label_values,
    label_values_length,
    value,
  )
}

// A certificate named "invalid" is rejected.
#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_config_set_certificate(
  config_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_config_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
  certificate_chain: abi::envoy_dynamic_module_type_module_buffer,
  private_key: abi::envoy_dynamic_module_type_module_buffer,
  ocsp_staple: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  assert_tls_certificate_selector_envoy_config(config_envoy_ptr);
  let name = tls_certificate_selector_buffer_string(name);
  record_tls_certificate_selector_config_call(format!(
    "set_certificate {name} {} {} {}",
    tls_certificate_selector_buffer_string(certificate_chain),
    tls_certificate_selector_buffer_string(private_key),
    tls_certificate_selector_buffer_string(ocsp_staple)
  ));
  name != "invalid"
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_config_remove_certificate(
  config_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_config_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
) {
  assert_tls_certificate_selector_envoy_config(config_envoy_ptr);
  record_tls_certificate_selector_config_call(format!(
    "remove_certificate {}",
    tls_certificate_selector_buffer_string(name)
  ));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_config_signal_init_complete(
  config_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_config_envoy_ptr,
) {
  assert_tls_certificate_selector_envoy_config(config_envoy_ptr);
  record_tls_certificate_selector_config_call("signal_init_complete".to_string());
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_config_scheduler_new(
  config_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_config_envoy_ptr,
) -> abi::envoy_dynamic_module_type_tls_certificate_selector_config_scheduler_module_ptr {
  assert_tls_certificate_selector_envoy_config(config_envoy_ptr);
  record_tls_certificate_selector_config_call("scheduler_new".to_string());
  std::ptr::dangling_mut()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_config_scheduler_commit(
  scheduler: abi::envoy_dynamic_module_type_tls_certificate_selector_config_scheduler_module_ptr,
  event_id: u64,
) {
  assert_eq!(scheduler, std::ptr::dangling_mut());
  record_tls_certificate_selector_config_call(format!("scheduler_commit {event_id}"));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_tls_certificate_selector_config_scheduler_delete(
  scheduler: abi::envoy_dynamic_module_type_tls_certificate_selector_config_scheduler_module_ptr,
) {
  assert_eq!(scheduler, std::ptr::dangling_mut());
  record_tls_certificate_selector_config_call("scheduler_delete".to_string());
}

// =============================================================================
// TLS Certificate Selector tests.
// =============================================================================

fn select_with_tls_certificate_selector(
  selection: tls_certificate_selector::TlsCertificateSelection,
  context_envoy_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_context_envoy_ptr,
) -> (
  abi::envoy_dynamic_module_type_tls_certificate_selector_status,
  usize,
  Vec<u8>,
) {
  struct TestSelector {
    selection: tls_certificate_selector::TlsCertificateSelection,
  }
  impl tls_certificate_selector::TlsCertificateSelector for TestSelector {
    fn select(
      &self,
      _context: &tls_certificate_selector::TlsCertificateSelectionContext,
    ) -> tls_certificate_selector::TlsCertificateSelection {
      self.selection.clone()
    }
  }

  let selector: Box<dyn tls_certificate_selector::TlsCertificateSelector> =
    Box::new(TestSelector { selection });
  let selector_ptr = wrap_into_c_void_ptr!(selector);
  let mut certificate_index = 0;
  let mut certificate_name = abi::envoy_dynamic_module_type_module_buffer {
    ptr: std::ptr::null(),
    length: 0,
  };
  let status = unsafe {
    tls_certificate_selector::envoy_dynamic_module_on_tls_certificate_selector_select(
      selector_ptr,
      context_envoy_ptr,
      &mut certificate_index,
      &mut certificate_name,
    )
  };
  let name = unsafe {
    crate::ffi_helpers::slice_from_raw_or_empty(
      certificate_name.ptr as *const u8,
      certificate_name.length,
    )
  }
  .to_vec();
  unsafe {
    tls_certificate_selector::envoy_dynamic_module_on_tls_certificate_selector_destroy(
      selector_ptr,
    );
  }
  (status, certificate_index, name)
}

fn request_tls_certificate(
  config_ptr: abi::envoy_dynamic_module_type_tls_certificate_selector_config_module_ptr,
  name: &[u8],
) {
  use tls_certificate_selector::*;
  unsafe {
    envoy_dynamic_module_on_tls_certificate_selector_config_certificate_requested(
      tls_certificate_selector_envoy_config(),
      config_ptr,
      abi::envoy_dynamic_module_type_envoy_buffer {
        ptr: name.as_ptr() as *const _,
        length: name.len(),
      },
    );
  }
}

#[test]
fn test_tls_certificate_selector_config_new_and_destroy() {
  static DROPPED: AtomicBool = AtomicBool::new(false);

  struct TestConfig {
    _envoy_config: std::sync::Arc<dyn tls_certificate_selector::EnvoyTlsCertificateSelectorConfig>,
  }
  impl Drop for TestConfig {
    fn drop(&mut self) {
      DROPPED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }
  impl tls_certificate_selector::TlsCertificateSelectorConfig for TestConfig {
    fn new_selector(
      &self,
      _certificates: &[&[u8]],
    ) -> Option<Box<dyn tls_certificate_selector::TlsCertificateSelector>> {
      None
    }
  }

  let new_config_fn: NewTlsCertificateSelectorConfigFunction =
    |name, config, is_upstream, envoy_config| {
      assert_eq!(name, "selector");
      assert_eq!(config, b"config");
      assert_eq!(
        envoy_config.define_counter_vec("selected", &["outcome"]),
        Ok(EnvoyCounterVecId(1))
      );
      if is_upstream {
        Some(Box::new(TestConfig {
          _envoy_config: envoy_config,
        }))
      } else {
        None
      }
    };
  let envoy_config =
    || -> std::sync::Arc<dyn tls_certificate_selector::EnvoyTlsCertificateSelectorConfig> {
      let mut mock_config = tls_certificate_selector::MockEnvoyTlsCertificateSelectorConfig::new();
      mock_config
        .expect_define_counter_vec()
        .withf(|name, label_names| name == "selected" && label_names == ["outcome"])
        .times(1)
        .returning(|_, _| Ok(EnvoyCounterVecId(1)));
      std::sync::Arc::new(mock_config)
    };

  let config_ptr = tls_certificate_selector::init_tls_certificate_selector_config(
    "selector",
    b"config",
    false,
    envoy_config(),
    &new_config_fn,
  );
  assert!(config_ptr.is_null());

  let config_ptr = tls_certificate_selector::init_tls_certificate_selector_config(
    "selector",
    b"config",
    true,
    envoy_config(),
    &new_config_fn,
  );
  assert!(!config_ptr.is_null());
  unsafe {
    tls_certificate_selector::envoy_dynamic_module_on_tls_certificate_selector_config_destroy(
      config_ptr,
    );
  }
  assert!(DROPPED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_tls_certificate_selector_new_and_destroy() {
  static DROPPED: AtomicBool = AtomicBool::new(false);

  struct TestConfig;
  impl tls_certificate_selector::TlsCertificateSelectorConfig for TestConfig {
    fn new_selector(
      &self,
      certificates: &[&[u8]],
    ) -> Option<Box<dyn tls_certificate_selector::TlsCertificateSelector>> {
      assert_eq!(certificates, [b"certificate".as_slice(), b"".as_slice()]);
      Some(Box::new(TestSelector))
    }
  }

  struct TestSelector;
  impl Drop for TestSelector {
    fn drop(&mut self) {
      DROPPED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }
  impl tls_certificate_selector::TlsCertificateSelector for TestSelector {
    fn select(
      &self,
      _context: &tls_certificate_selector::TlsCertificateSelectionContext,
    ) -> tls_certificate_selector::TlsCertificateSelection {
      tls_certificate_selector::TlsCertificateSelection::PassThrough
    }
  }

  let config: Box<dyn tls_certificate_selector::TlsCertificateSelectorConfig> =
    Box::new(TestConfig);
  let config_ptr = wrap_into_c_void_ptr!(config);
  let certificate = b"certificate";
  let certificates = [
    abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: certificate.as_ptr() as *const _,
      length: certificate.len(),
    },
    abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    },
  ];
  let selector_ptr = unsafe {
    tls_certificate_selector::envoy_dynamic_module_on_tls_certificate_selector_new(
      config_ptr,
      certificates.as_ptr(),
      certificates.len(),
    )
  };
  assert!(!selector_ptr.is_null());
  unsafe {
    tls_certificate_selector::envoy_dynamic_module_on_tls_certificate_selector_destroy(
      selector_ptr,
    );
  }
  assert!(DROPPED.load(std::sync::atomic::Ordering::SeqCst));
  unsafe {
    tls_certificate_selector::envoy_dynamic_module_on_tls_certificate_selector_config_destroy(
      config_ptr,
    );
  }
}

#[test]
fn test_tls_certificate_selector_selections() {
  use tls_certificate_selector::TlsCertificateSelection;
  let context_envoy_ptr = std::ptr::null_mut();

  let (status, ..) =
    select_with_tls_certificate_selector(TlsCertificateSelection::PassThrough, context_envoy_ptr);
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_tls_certificate_selector_status::PassThrough
  );

  let (status, certificate_index, _) =
    select_with_tls_certificate_selector(TlsCertificateSelection::Configured(1), context_envoy_ptr);
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_tls_certificate_selector_status::Configured
  );
  assert_eq!(certificate_index, 1);

  // The name stays valid after the hook returns, since Envoy reads it then.
  let (status, _, certificate_name) = select_with_tls_certificate_selector(
    TlsCertificateSelection::Dynamic("dynamic.lyft.com".to_string()),
    context_envoy_ptr,
  );
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_tls_certificate_selector_status::Dynamic
  );
  assert_eq!(certificate_name, b"dynamic.lyft.com");

  let (status, ..) =
    select_with_tls_certificate_selector(TlsCertificateSelection::Failed, context_envoy_ptr);
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_tls_certificate_selector_status::Failed
  );
}

#[test]
fn test_tls_certificate_selector_context_reads_the_handshake() {
  // Checks the state of the handshake, which is only available with a selection context.
  struct TestSelector;
  impl tls_certificate_selector::TlsCertificateSelector for TestSelector {
    fn select(
      &self,
      context: &tls_certificate_selector::TlsCertificateSelectionContext,
    ) -> tls_certificate_selector::TlsCertificateSelection {
      let Some(server_name) = context.get_requested_server_name() else {
        assert!(context.get_client_hello_extension(16).is_none());
        assert!(context.get_filter_state("tenant").is_none());
        return tls_certificate_selector::TlsCertificateSelection::PassThrough;
      };
      assert_eq!(server_name, b"www.lyft.com");
      assert_eq!(
        context.get_client_hello_extension(16).unwrap(),
        b"\x00\x03\x02h2"
      );
      assert!(context.get_client_hello_extension(5).is_none());
      assert_eq!(context.get_filter_state("tenant").unwrap(), b"lyft");
      assert!(context.get_filter_state("other").is_none());
      tls_certificate_selector::TlsCertificateSelection::Configured(0)
    }
  }

  let selector: Box<dyn tls_certificate_selector::TlsCertificateSelector> = Box::new(TestSelector);
  let selector_ptr = wrap_into_c_void_ptr!(selector);
  let mut context = 0u8;
  for (context_envoy_ptr, expected_status) in [
    (
      &mut context as *mut u8 as *mut _,
      abi::envoy_dynamic_module_type_tls_certificate_selector_status::Configured,
    ),
    (
      std::ptr::null_mut(),
      abi::envoy_dynamic_module_type_tls_certificate_selector_status::PassThrough,
    ),
  ] {
    let mut certificate_index = 0;
    let mut certificate_name = abi::envoy_dynamic_module_type_module_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let status = unsafe {
      tls_certificate_selector::envoy_dynamic_module_on_tls_certificate_selector_select(
        selector_ptr,
        context_envoy_ptr,
        &mut certificate_index,
        &mut certificate_name,
      )
    };
    assert_eq!(status, expected_status);
  }
  unsafe {
    tls_certificate_selector::envoy_dynamic_module_on_tls_certificate_selector_destroy(
      selector_ptr,
    );
  }
}

#[test]
fn test_tls_certificate_selector_new_failure() {
  struct TestConfig;
  impl tls_certificate_selector::TlsCertificateSelectorConfig for TestConfig {
    fn new_selector(
      &self,
      certificates: &[&[u8]],
    ) -> Option<Box<dyn tls_certificate_selector::TlsCertificateSelector>> {
      assert!(certificates.is_empty());
      None
    }
  }

  let config: Box<dyn tls_certificate_selector::TlsCertificateSelectorConfig> =
    Box::new(TestConfig);
  let config_ptr = wrap_into_c_void_ptr!(config);
  let selector_ptr = unsafe {
    tls_certificate_selector::envoy_dynamic_module_on_tls_certificate_selector_new(
      config_ptr,
      std::ptr::null(),
      0,
    )
  };
  assert!(selector_ptr.is_null());
  unsafe {
    tls_certificate_selector::envoy_dynamic_module_on_tls_certificate_selector_config_destroy(
      config_ptr,
    );
  }
}

#[test]
fn test_tls_certificate_selector_default_hooks() {
  use tls_certificate_selector::TlsCertificateSelectorConfig;
  struct TestConfig;
  impl TlsCertificateSelectorConfig for TestConfig {
    fn new_selector(
      &self,
      _certificates: &[&[u8]],
    ) -> Option<Box<dyn tls_certificate_selector::TlsCertificateSelector>> {
      None
    }
  }

  // By default a requested certificate is declined and a scheduled event does nothing.
  let mut envoy_config = tls_certificate_selector::MockEnvoyTlsCertificateSelectorConfig::new();
  envoy_config
    .expect_remove_certificate()
    .withf(|name| name == "dynamic.lyft.com")
    .times(1)
    .return_const(());
  TestConfig.on_certificate_requested(&envoy_config, "dynamic.lyft.com");
  TestConfig.on_scheduled(&envoy_config, 1);
}

#[test]
fn test_tls_certificate_selector_hooks() {
  static REQUESTED: std::sync::Mutex<Vec<String>> = std::sync::Mutex::new(Vec::new());
  static SCHEDULED: std::sync::Mutex<Vec<u64>> = std::sync::Mutex::new(Vec::new());

  struct TestConfig;
  impl tls_certificate_selector::TlsCertificateSelectorConfig for TestConfig {
    fn new_selector(
      &self,
      _certificates: &[&[u8]],
    ) -> Option<Box<dyn tls_certificate_selector::TlsCertificateSelector>> {
      None
    }
    fn on_certificate_requested(
      &self,
      envoy_config: &dyn tls_certificate_selector::EnvoyTlsCertificateSelectorConfig,
      name: &str,
    ) {
      REQUESTED.lock().unwrap().push(name.to_string());
      assert!(envoy_config.set_certificate(name, b"chain", b"key", b""));
    }
    fn on_scheduled(
      &self,
      envoy_config: &dyn tls_certificate_selector::EnvoyTlsCertificateSelectorConfig,
      event_id: u64,
    ) {
      SCHEDULED.lock().unwrap().push(event_id);
      envoy_config.remove_certificate("dynamic.lyft.com");
    }
  }

  let config: Box<dyn tls_certificate_selector::TlsCertificateSelectorConfig> =
    Box::new(TestConfig);
  let config_ptr = wrap_into_c_void_ptr!(config);
  request_tls_certificate(config_ptr, b"dynamic.lyft.com");
  unsafe {
    tls_certificate_selector::envoy_dynamic_module_on_tls_certificate_selector_config_scheduled(
      tls_certificate_selector_envoy_config(),
      config_ptr,
      7,
    );
    tls_certificate_selector::envoy_dynamic_module_on_tls_certificate_selector_config_destroy(
      config_ptr,
    );
  }
  assert_eq!(*REQUESTED.lock().unwrap(), vec!["dynamic.lyft.com"]);
  assert_eq!(*SCHEDULED.lock().unwrap(), vec![7]);
  assert_eq!(
    take_tls_certificate_selector_config_calls(),
    vec![
      "set_certificate dynamic.lyft.com chain key ",
      "remove_certificate dynamic.lyft.com",
    ]
  );
}

#[test]
fn test_tls_certificate_selector_certificate_requested_panic_declines_the_certificate() {
  struct TestConfig;
  impl tls_certificate_selector::TlsCertificateSelectorConfig for TestConfig {
    fn new_selector(
      &self,
      _certificates: &[&[u8]],
    ) -> Option<Box<dyn tls_certificate_selector::TlsCertificateSelector>> {
      None
    }
    fn on_certificate_requested(
      &self,
      _envoy_config: &dyn tls_certificate_selector::EnvoyTlsCertificateSelectorConfig,
      _name: &str,
    ) {
      panic!("requested panic");
    }
  }

  let config: Box<dyn tls_certificate_selector::TlsCertificateSelectorConfig> =
    Box::new(TestConfig);
  let config_ptr = wrap_into_c_void_ptr!(config);
  request_tls_certificate(config_ptr, b"dynamic.lyft.com");
  unsafe {
    tls_certificate_selector::envoy_dynamic_module_on_tls_certificate_selector_config_destroy(
      config_ptr,
    );
  }
  assert_eq!(
    take_tls_certificate_selector_config_calls(),
    vec!["remove_certificate dynamic.lyft.com"]
  );
}

#[test]
fn test_tls_certificate_selector_envoy_config_calls_envoy() {
  use tls_certificate_selector::{
    EnvoyTlsCertificateSelectorConfig,
    EnvoyTlsCertificateSelectorConfigScheduler,
  };
  let envoy_config = tls_certificate_selector::EnvoyTlsCertificateSelectorConfigImpl {
    raw: tls_certificate_selector_envoy_config(),
  };

  assert_eq!(
    envoy_config.define_counter("counter"),
    Ok(EnvoyCounterId(7))
  );
  assert_eq!(
    envoy_config.define_counter_vec("counter_vec", &["a", "b"]),
    Ok(EnvoyCounterVecId(7))
  );
  assert_eq!(envoy_config.define_gauge("gauge"), Ok(EnvoyGaugeId(7)));
  assert_eq!(
    envoy_config.define_gauge_vec("gauge_vec", &["a"]),
    Ok(EnvoyGaugeVecId(7))
  );
  assert_eq!(
    envoy_config.define_histogram("histogram"),
    Ok(EnvoyHistogramId(7))
  );
  assert_eq!(
    envoy_config.define_histogram_vec("histogram_vec", &["a"]),
    Ok(EnvoyHistogramVecId(7))
  );
  assert_eq!(
    envoy_config.define_counter("frozen"),
    Err(abi::envoy_dynamic_module_type_metrics_result::Frozen)
  );
  assert_eq!(envoy_config.increment_counter(EnvoyCounterId(7), 1), Ok(()));
  assert_eq!(
    envoy_config.increment_counter_vec(EnvoyCounterVecId(7), &["x", "y"], 2),
    Ok(())
  );
  assert_eq!(envoy_config.set_gauge(EnvoyGaugeId(7), 3), Ok(()));
  assert_eq!(
    envoy_config.set_gauge_vec(EnvoyGaugeVecId(7), &["x"], 4),
    Ok(())
  );
  assert_eq!(envoy_config.increase_gauge(EnvoyGaugeId(7), 5), Ok(()));
  assert_eq!(
    envoy_config.increase_gauge_vec(EnvoyGaugeVecId(7), &["x"], 6),
    Ok(())
  );
  assert_eq!(envoy_config.decrease_gauge(EnvoyGaugeId(7), 7), Ok(()));
  assert_eq!(
    envoy_config.decrease_gauge_vec(EnvoyGaugeVecId(7), &["x"], 8),
    Ok(())
  );
  assert_eq!(
    envoy_config.record_histogram_value(EnvoyHistogramId(7), 9),
    Ok(())
  );
  assert_eq!(
    envoy_config.record_histogram_value_vec(EnvoyHistogramVecId(7), &["x"], 10),
    Ok(())
  );
  assert_eq!(
    envoy_config.increment_counter(EnvoyCounterId(8), 1),
    Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound)
  );
  assert!(envoy_config.set_certificate("dynamic.lyft.com", b"chain", b"key", b""));
  assert!(!envoy_config.set_certificate("invalid", b"chain", b"key", b"ocsp"));
  envoy_config.remove_certificate("dynamic.lyft.com");
  envoy_config.signal_init_complete();
  // A boxed scheduler is itself a scheduler, so generic module code can take it.
  fn commit_event(scheduler: &impl EnvoyTlsCertificateSelectorConfigScheduler, event_id: u64) {
    scheduler.commit(event_id);
  }
  let scheduler = envoy_config.new_scheduler();
  commit_event(&scheduler, 42);
  drop(scheduler);

  assert_eq!(
    take_tls_certificate_selector_config_calls(),
    vec![
      "define_counter counter []",
      "define_counter counter_vec [a,b]",
      "define_gauge gauge []",
      "define_gauge gauge_vec [a]",
      "define_histogram histogram []",
      "define_histogram histogram_vec [a]",
      "define_counter frozen []",
      "increment_counter 7 [] 1",
      "increment_counter 7 [x,y] 2",
      "set_gauge 7 [] 3",
      "set_gauge 7 [x] 4",
      "increment_gauge 7 [] 5",
      "increment_gauge 7 [x] 6",
      "decrement_gauge 7 [] 7",
      "decrement_gauge 7 [x] 8",
      "record_histogram_value 7 [] 9",
      "record_histogram_value 7 [x] 10",
      "increment_counter 8 [] 1",
      "set_certificate dynamic.lyft.com chain key ",
      "set_certificate invalid chain key ocsp",
      "remove_certificate dynamic.lyft.com",
      "signal_init_complete",
      "scheduler_new",
      "scheduler_commit 42",
      "scheduler_delete",
    ]
  );
}

#[test]
fn test_tls_certificate_selector_scheduler_mock() {
  // The scheduler is a trait so module authors can unit test their off-thread logic with a mock.
  use crate::tls_certificate_selector::EnvoyTlsCertificateSelectorConfigScheduler;
  let mut mock_scheduler =
    tls_certificate_selector::MockEnvoyTlsCertificateSelectorConfigScheduler::new();
  mock_scheduler
    .expect_commit()
    .with(mockall::predicate::eq(42u64))
    .times(1)
    .return_const(());
  mock_scheduler.commit(42);
}

#[test]
fn test_tls_certificate_selector_select_panic_fails_closed() {
  struct TestSelector;
  impl tls_certificate_selector::TlsCertificateSelector for TestSelector {
    fn select(
      &self,
      _context: &tls_certificate_selector::TlsCertificateSelectionContext,
    ) -> tls_certificate_selector::TlsCertificateSelection {
      panic!("select panic");
    }
  }

  let selector: Box<dyn tls_certificate_selector::TlsCertificateSelector> = Box::new(TestSelector);
  let selector_ptr = wrap_into_c_void_ptr!(selector);
  let mut certificate_index = 7;
  let mut certificate_name = abi::envoy_dynamic_module_type_module_buffer {
    ptr: std::ptr::null(),
    length: 0,
  };
  let status = unsafe {
    tls_certificate_selector::envoy_dynamic_module_on_tls_certificate_selector_select(
      selector_ptr,
      std::ptr::null_mut(),
      &mut certificate_index,
      &mut certificate_name,
    )
  };
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_tls_certificate_selector_status::Failed
  );
  assert_eq!(certificate_index, 7);
  unsafe {
    tls_certificate_selector::envoy_dynamic_module_on_tls_certificate_selector_destroy(
      selector_ptr,
    );
  }
}

// =============================================================================
// Load Balancer Metrics Tests
// =============================================================================

#[test]
fn test_lb_config_define_counter() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_define_counter()
    .with(mockall::predicate::eq("test_counter"))
    .returning(|_| Ok(EnvoyCounterId(1)));
  let result = mock_config.define_counter("test_counter");
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyCounterId(1));
}

#[test]
fn test_lb_config_define_gauge() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_define_gauge()
    .with(mockall::predicate::eq("test_gauge"))
    .returning(|_| Ok(EnvoyGaugeId(1)));
  let result = mock_config.define_gauge("test_gauge");
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyGaugeId(1));
}

#[test]
fn test_lb_config_define_histogram() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_define_histogram()
    .with(mockall::predicate::eq("test_histogram"))
    .returning(|_| Ok(EnvoyHistogramId(1)));
  let result = mock_config.define_histogram("test_histogram");
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyHistogramId(1));
}

#[test]
fn test_lb_config_increment_counter() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_increment_counter()
    .with(
      mockall::predicate::eq(EnvoyCounterId(1)),
      mockall::predicate::eq(5u64),
    )
    .returning(|_, _| Ok(()));
  let result = mock_config.increment_counter(EnvoyCounterId(1), 5);
  assert!(result.is_ok());
}

#[test]
fn test_lb_config_increment_counter_invalid_id() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_increment_counter()
    .returning(|_, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  let result = mock_config.increment_counter(EnvoyCounterId(999), 1);
  assert!(result.is_err());
}

#[test]
fn test_lb_config_gauge_operations() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_set_gauge()
    .with(
      mockall::predicate::eq(EnvoyGaugeId(1)),
      mockall::predicate::eq(100u64),
    )
    .returning(|_, _| Ok(()));
  mock_config
    .expect_increase_gauge()
    .with(
      mockall::predicate::eq(EnvoyGaugeId(1)),
      mockall::predicate::eq(10u64),
    )
    .returning(|_, _| Ok(()));
  mock_config
    .expect_decrease_gauge()
    .with(
      mockall::predicate::eq(EnvoyGaugeId(1)),
      mockall::predicate::eq(5u64),
    )
    .returning(|_, _| Ok(()));

  assert!(mock_config.set_gauge(EnvoyGaugeId(1), 100).is_ok());
  assert!(mock_config.increase_gauge(EnvoyGaugeId(1), 10).is_ok());
  assert!(mock_config.decrease_gauge(EnvoyGaugeId(1), 5).is_ok());
}

#[test]
fn test_lb_config_gauge_invalid_id() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_set_gauge()
    .returning(|_, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  mock_config
    .expect_increase_gauge()
    .returning(|_, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  mock_config
    .expect_decrease_gauge()
    .returning(|_, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));

  assert!(mock_config.set_gauge(EnvoyGaugeId(999), 1).is_err());
  assert!(mock_config.increase_gauge(EnvoyGaugeId(999), 1).is_err());
  assert!(mock_config.decrease_gauge(EnvoyGaugeId(999), 1).is_err());
}

#[test]
fn test_lb_config_record_histogram_value() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_record_histogram_value()
    .with(
      mockall::predicate::eq(EnvoyHistogramId(1)),
      mockall::predicate::eq(42u64),
    )
    .returning(|_, _| Ok(()));
  let result = mock_config.record_histogram_value(EnvoyHistogramId(1), 42);
  assert!(result.is_ok());
}

#[test]
fn test_lb_config_record_histogram_value_invalid_id() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_record_histogram_value()
    .returning(|_, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  let result = mock_config.record_histogram_value(EnvoyHistogramId(999), 1);
  assert!(result.is_err());
}

#[test]
fn test_lb_config_define_all_metric_types_and_use() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_define_counter()
    .returning(|_| Ok(EnvoyCounterId(1)));
  mock_config
    .expect_define_gauge()
    .returning(|_| Ok(EnvoyGaugeId(1)));
  mock_config
    .expect_define_histogram()
    .returning(|_| Ok(EnvoyHistogramId(1)));
  mock_config
    .expect_increment_counter()
    .returning(|_, _| Ok(()));
  mock_config.expect_set_gauge().returning(|_, _| Ok(()));
  mock_config
    .expect_record_histogram_value()
    .returning(|_, _| Ok(()));

  let counter_id = mock_config.define_counter("my_counter").unwrap();
  let gauge_id = mock_config.define_gauge("my_gauge").unwrap();
  let histogram_id = mock_config.define_histogram("my_histogram").unwrap();

  assert!(mock_config.increment_counter(counter_id, 1).is_ok());
  assert!(mock_config.set_gauge(gauge_id, 42).is_ok());
  assert!(mock_config
    .record_histogram_value(histogram_id, 100)
    .is_ok());
}

#[test]
fn test_lb_config_define_counter_vec() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_define_counter_vec()
    .returning(|_, _| Ok(EnvoyCounterVecId(1)));
  let result = mock_config.define_counter_vec("requests_total", &["method", "status"]);
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyCounterVecId(1));
}

#[test]
fn test_lb_config_define_gauge_vec() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_define_gauge_vec()
    .returning(|_, _| Ok(EnvoyGaugeVecId(1)));
  let result = mock_config.define_gauge_vec("connections", &["backend"]);
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyGaugeVecId(1));
}

#[test]
fn test_lb_config_define_histogram_vec() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_define_histogram_vec()
    .returning(|_, _| Ok(EnvoyHistogramVecId(1)));
  let result = mock_config.define_histogram_vec("latency", &["endpoint", "method"]);
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyHistogramVecId(1));
}

#[test]
fn test_lb_config_increment_counter_vec() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_increment_counter_vec()
    .returning(|_, _, _| Ok(()));
  let result = mock_config.increment_counter_vec(EnvoyCounterVecId(1), &["GET", "200"], 1);
  assert!(result.is_ok());
}

#[test]
fn test_lb_config_set_gauge_vec() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_set_gauge_vec()
    .returning(|_, _, _| Ok(()));
  let result = mock_config.set_gauge_vec(EnvoyGaugeVecId(1), &["backend1"], 42);
  assert!(result.is_ok());
}

#[test]
fn test_lb_config_increase_gauge_vec() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_increase_gauge_vec()
    .returning(|_, _, _| Ok(()));
  let result = mock_config.increase_gauge_vec(EnvoyGaugeVecId(1), &["backend1"], 5);
  assert!(result.is_ok());
}

#[test]
fn test_lb_config_decrease_gauge_vec() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_decrease_gauge_vec()
    .returning(|_, _, _| Ok(()));
  let result = mock_config.decrease_gauge_vec(EnvoyGaugeVecId(1), &["backend1"], 3);
  assert!(result.is_ok());
}

#[test]
fn test_lb_config_record_histogram_value_vec() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_record_histogram_value_vec()
    .returning(|_, _, _| Ok(()));
  let result =
    mock_config.record_histogram_value_vec(EnvoyHistogramVecId(1), &["endpoint1", "GET"], 150);
  assert!(result.is_ok());
}

#[test]
fn test_lb_config_vec_metric_invalid_id() {
  let mut mock_config = load_balancer::MockEnvoyLbConfig::new();
  mock_config
    .expect_increment_counter_vec()
    .returning(|_, _, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  mock_config
    .expect_set_gauge_vec()
    .returning(|_, _, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  mock_config
    .expect_record_histogram_value_vec()
    .returning(|_, _, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));

  assert!(mock_config
    .increment_counter_vec(EnvoyCounterVecId(999), &["v1"], 1)
    .is_err());
  assert!(mock_config
    .set_gauge_vec(EnvoyGaugeVecId(999), &["v1"], 1)
    .is_err());
  assert!(mock_config
    .record_histogram_value_vec(EnvoyHistogramVecId(999), &["v1"], 1)
    .is_err());
}

// =============================================================================
// Load Balancer accessor tests
// =============================================================================

#[test]
fn test_lb_get_cluster_name() {
  let mut mock_lb = load_balancer::MockEnvoyLoadBalancer::new();
  mock_lb
    .expect_get_cluster_name()
    .returning(|| Some(EnvoyBuffer::new(b"my_cluster")));
  assert_eq!(mock_lb.get_cluster_name().unwrap(), b"my_cluster");
}

#[test]
fn test_lb_get_cluster_name_none() {
  let mut mock_lb = load_balancer::MockEnvoyLoadBalancer::new();
  mock_lb.expect_get_cluster_name().returning(|| None);
  assert!(mock_lb.get_cluster_name().is_none());
}

#[test]
fn test_lb_get_healthy_host_address() {
  let mut mock_lb = load_balancer::MockEnvoyLoadBalancer::new();
  mock_lb
    .expect_get_healthy_host_address()
    .withf(|priority, index| *priority == 0 && *index == 1)
    .returning(|_, _| Some(EnvoyBuffer::new(b"10.0.0.1:8080")));
  assert_eq!(
    mock_lb.get_healthy_host_address(0, 1).unwrap(),
    b"10.0.0.1:8080"
  );
}

#[test]
fn test_lb_get_healthy_host_stat() {
  let mut mock_lb = load_balancer::MockEnvoyLoadBalancer::new();
  mock_lb
    .expect_get_healthy_host_stat()
    .withf(|priority, index, stat| {
      *priority == 0 && *index == 1 && *stat == abi::envoy_dynamic_module_type_host_stat::RqActive
    })
    .returning(|_, _, _| 42);
  assert_eq!(
    mock_lb.get_healthy_host_stat(0, 1, abi::envoy_dynamic_module_type_host_stat::RqActive),
    42
  );
}

#[test]
fn test_lb_get_host_stat() {
  let mut mock_lb = load_balancer::MockEnvoyLoadBalancer::new();
  mock_lb
    .expect_get_host_stat()
    .withf(|priority, index, stat| {
      *priority == 0 && *index == 1 && *stat == abi::envoy_dynamic_module_type_host_stat::RqActive
    })
    .returning(|_, _, _| 42);
  assert_eq!(
    mock_lb.get_host_stat(0, 1, abi::envoy_dynamic_module_type_host_stat::RqActive),
    42
  );
}

#[test]
fn test_lb_get_host_address() {
  let mut mock_lb = load_balancer::MockEnvoyLoadBalancer::new();
  mock_lb
    .expect_get_host_address()
    .returning(|_, _| Some(EnvoyBuffer::new(b"192.168.0.1:443")));
  assert_eq!(mock_lb.get_host_address(0, 0).unwrap(), b"192.168.0.1:443");
}

#[test]
fn test_lb_get_host_address_none() {
  let mut mock_lb = load_balancer::MockEnvoyLoadBalancer::new();
  mock_lb.expect_get_host_address().returning(|_, _| None);
  assert!(mock_lb.get_host_address(0, 0).is_none());
}

#[test]
fn test_lb_get_host_locality() {
  let mut mock_lb = load_balancer::MockEnvoyLoadBalancer::new();
  mock_lb.expect_get_host_locality().returning(|_, _| {
    Some((
      EnvoyBuffer::new(b"us-east-1"),
      EnvoyBuffer::new(b"us-east-1a"),
      EnvoyBuffer::new(b"sub-1"),
    ))
  });
  let (region, zone, sub_zone) = mock_lb.get_host_locality(0, 0).unwrap();
  assert_eq!(region, b"us-east-1");
  assert_eq!(zone, b"us-east-1a");
  assert_eq!(sub_zone, b"sub-1");
}

#[test]
fn test_lb_context_get_downstream_headers() {
  let mut mock_lb = load_balancer::MockEnvoyLoadBalancer::new();
  mock_lb
    .expect_context_get_downstream_headers()
    .returning(|| vec![(EnvoyBuffer::new(b"host"), EnvoyBuffer::new(b"example.com"))]);
  let headers = mock_lb.context_get_downstream_headers();
  assert_eq!(headers.len(), 1);
  assert_eq!(headers[0].0, b"host");
  assert_eq!(headers[0].1, b"example.com");
}

#[test]
fn test_lb_context_get_downstream_header() {
  let mut mock_lb = load_balancer::MockEnvoyLoadBalancer::new();
  mock_lb
    .expect_context_get_downstream_header()
    .withf(|key, index| key == "host" && *index == 0)
    .returning(|_, _| Some((EnvoyBuffer::new(b"example.com"), 1)));
  let result = mock_lb.context_get_downstream_header("host", 0).unwrap();
  assert_eq!(result.0, b"example.com");
  assert_eq!(result.1, 1);
}

#[test]
fn test_lb_context_get_override_host() {
  let mut mock_lb = load_balancer::MockEnvoyLoadBalancer::new();
  mock_lb
    .expect_context_get_override_host()
    .returning(|| Some((EnvoyBuffer::new(b"10.0.0.2:9090"), false)));
  let result = mock_lb.context_get_override_host().unwrap();
  assert_eq!(result.0, b"10.0.0.2:9090");
  assert!(!result.1);
}

// Answers false for every host, so a method that calls the all hosts check instead of the healthy
// one fails the healthy check's assertions.
#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_lb_context_should_select_another_host(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_lb_envoy_ptr,
  _context_envoy_ptr: abi::envoy_dynamic_module_type_lb_context_envoy_ptr,
  _priority: u32,
  _index: usize,
) -> bool {
  false
}

// Answers true only for priority 1 and healthy index 2, whatever the pointers, so a test can tell
// which arguments the SDK passed through and whether it called Envoy at all.
#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_lb_context_should_select_another_healthy_host(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_lb_envoy_ptr,
  _context_envoy_ptr: abi::envoy_dynamic_module_type_lb_context_envoy_ptr,
  priority: u32,
  index: usize,
) -> bool {
  priority == 1 && index == 2
}

#[test]
fn test_lb_context_should_select_another_healthy_host_passes_priority_and_index() {
  let lb_ptr = std::ptr::NonNull::<std::os::raw::c_void>::dangling().as_ptr();
  let context_ptr = std::ptr::NonNull::<std::os::raw::c_void>::dangling().as_ptr();
  let envoy_lb = load_balancer::EnvoyLoadBalancerImpl::new(lb_ptr, context_ptr);
  assert!(envoy_lb.context_should_select_another_healthy_host(1, 2));
  assert!(!envoy_lb.context_should_select_another_healthy_host(2, 1));
  assert!(!envoy_lb.context_should_select_another_healthy_host(1, 0));

  // A null load balancer or context answers false without calling Envoy.
  let no_lb = load_balancer::EnvoyLoadBalancerImpl::new(std::ptr::null_mut(), context_ptr);
  assert!(!no_lb.context_should_select_another_healthy_host(1, 2));
  let no_context = load_balancer::EnvoyLoadBalancerImpl::new(lb_ptr, std::ptr::null_mut());
  assert!(!no_context.context_should_select_another_healthy_host(1, 2));
}

// =============================================================================
// CatchUnwind Tests
// =============================================================================

thread_local! {
  // Per-thread record of the host calls a trampoline test makes, so parallel tests cannot see each
  // other's calls. Each stub runs on the thread of the trampoline that reached it.
  static SEND_RESPONSE_STATUS_CODE: std::cell::Cell<u32> = const { std::cell::Cell::new(0) };
  static SEND_RESPONSE_CALLS: std::cell::RefCell<Vec<u32>> =
    const { std::cell::RefCell::new(Vec::new()) };
  static RESET_STREAM_CALLS: std::cell::Cell<u32> = const { std::cell::Cell::new(0) };
  static SEND_RESPONSE_DETAILS: std::cell::RefCell<Vec<String>> =
    const { std::cell::RefCell::new(Vec::new()) };
  // Runs inside `send_response`, as Envoy runs the local reply hook of every filter synchronously.
  static ON_SEND_RESPONSE: std::cell::Cell<Option<fn()>> = const { std::cell::Cell::new(None) };
  // Set by a probe test, whose calls the stubs keep out of the process-wide flags.
  static PROBE_MODE: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_send_response(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  status_code: u32,
  _headers_vector: *mut abi::envoy_dynamic_module_type_module_http_header,
  _headers_vector_size: usize,
  _body: abi::envoy_dynamic_module_type_module_buffer,
  details: abi::envoy_dynamic_module_type_module_buffer,
) {
  SEND_RESPONSE_DETAILS.with(|all| {
    let bytes = if details.ptr.is_null() {
      &[][..]
    } else {
      unsafe { std::slice::from_raw_parts(details.ptr as *const u8, details.length) }
    };
    all
      .borrow_mut()
      .push(String::from_utf8_lossy(bytes).into_owned());
  });
  if !PROBE_MODE.with(std::cell::Cell::get) {
    SEND_RESPONSE_STATUS_CODE.set(status_code);
  }
  SEND_RESPONSE_CALLS.with(|calls| calls.borrow_mut().push(status_code));
  if let Some(hook) = ON_SEND_RESPONSE.with(std::cell::Cell::get) {
    hook();
  }
}

thread_local! {
  // Per thread, so tests running in parallel do not see each other's stream resets.
  static RESET_STREAM_CALLED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_filter_reset_stream(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  _reason: abi::envoy_dynamic_module_type_http_filter_stream_reset_reason,
  _details: abi::envoy_dynamic_module_type_module_buffer,
) {
  if !PROBE_MODE.with(std::cell::Cell::get) {
    RESET_STREAM_CALLED.set(true);
  }
  RESET_STREAM_CALLS.with(|calls| calls.set(calls.get() + 1));
}

static DRAIN_CONNECTION_UPON_COMPLETION_CALLED: AtomicBool = AtomicBool::new(false);

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_drain_connection_upon_completion(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
) {
  DRAIN_CONNECTION_UPON_COMPLETION_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
}

#[test]
fn test_http_drain_connection_upon_completion() {
  DRAIN_CONNECTION_UPON_COMPLETION_CALLED.store(false, std::sync::atomic::Ordering::SeqCst);
  let mut envoy_filter = http::EnvoyHttpFilterImpl {
    raw_ptr: std::ptr::null_mut(),
  };
  envoy_filter.drain_connection_upon_completion();
  assert!(DRAIN_CONNECTION_UPON_COMPLETION_CALLED.load(std::sync::atomic::Ordering::SeqCst));
}

// Single-slot store backing the filter state object FFI stubs below.
static FILTER_STATE_OBJECT: std::sync::atomic::AtomicPtr<std::ffi::c_void> =
  std::sync::atomic::AtomicPtr::new(std::ptr::null_mut());

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_set_filter_state_object(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  module_object: abi::envoy_dynamic_module_type_filter_state_object_module_ptr,
  _destructor: abi::envoy_dynamic_module_type_filter_state_object_destructor,
  _life_span: abi::envoy_dynamic_module_type_filter_state_life_span,
) -> bool {
  FILTER_STATE_OBJECT.store(module_object, std::sync::atomic::Ordering::SeqCst);
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_get_filter_state_object(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  _key: abi::envoy_dynamic_module_type_module_buffer,
) -> abi::envoy_dynamic_module_type_filter_state_object_module_ptr {
  FILTER_STATE_OBJECT.load(std::sync::atomic::Ordering::SeqCst)
}

#[test]
fn test_http_filter_state_object_round_trip() {
  use std::sync::atomic::Ordering;
  static DROPPED: AtomicUsize = AtomicUsize::new(0);
  struct Live;
  impl Drop for Live {
    fn drop(&mut self) {
      DROPPED.fetch_add(1, Ordering::SeqCst);
    }
  }
  extern "C" fn destructor(object: *mut std::ffi::c_void) {
    drop(unsafe { Box::from_raw(object as *mut Live) });
  }

  let mut envoy_filter = http::EnvoyHttpFilterImpl {
    raw_ptr: std::ptr::null_mut(),
  };
  let object = Box::into_raw(Box::new(Live)) as *mut std::ffi::c_void;
  // SAFETY: `object` is a freshly boxed Live and `destructor` frees exactly that type without
  // unwinding.
  assert!(unsafe {
    envoy_filter.set_filter_state_object(
      b"key",
      object,
      destructor,
      abi::envoy_dynamic_module_type_filter_state_life_span::Request,
    )
  });

  // The rebuilt filter recovers the same pointer across recreate_stream.
  let recovered = envoy_filter.get_filter_state_object(b"key");
  assert_eq!(recovered, Some(object));
  assert_eq!(DROPPED.load(Ordering::SeqCst), 0);

  // Envoy calls the destructor once when the entry is destroyed; the boxed value is freed exactly
  // once with no double free.
  destructor(recovered.unwrap());
  assert_eq!(DROPPED.load(Ordering::SeqCst), 1);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_set_filter_state_value(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  _value: abi::envoy_dynamic_module_type_module_buffer,
  _life_span: abi::envoy_dynamic_module_type_filter_state_life_span,
  _stream_sharing: abi::envoy_dynamic_module_type_filter_state_stream_sharing,
) -> bool {
  true
}

#[test]
fn test_http_set_filter_state_value() {
  let mut envoy_filter = http::EnvoyHttpFilterImpl {
    raw_ptr: std::ptr::null_mut(),
  };
  assert!(envoy_filter.set_filter_state_value(
    b"key",
    b"value",
    abi::envoy_dynamic_module_type_filter_state_life_span::Request,
    abi::envoy_dynamic_module_type_filter_state_stream_sharing::SharedWithUpstreamConnection,
  ));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_get_filter_state_field_string(
  _filter: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  key: abi::envoy_dynamic_module_type_module_buffer,
  field: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  let found = module_buffer_to_string(key) == "object" && module_buffer_to_string(field) == "empty";
  unsafe {
    *result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
  }
  found
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_get_filter_state_field_int(
  _filter: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  key: abi::envoy_dynamic_module_type_module_buffer,
  field: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut i64,
) -> bool {
  if module_buffer_to_string(key) != "object" || module_buffer_to_string(field) != "delta" {
    return false;
  }
  unsafe {
    *result = i64::MIN;
  }
  true
}

#[test]
fn test_http_filter_state_fields() {
  let filter = http::EnvoyHttpFilterImpl {
    raw_ptr: std::ptr::null_mut(),
  };
  assert!(filter
    .get_filter_state_field_string(b"object", b"empty")
    .unwrap()
    .as_slice()
    .is_empty());
  assert_eq!(
    filter.get_filter_state_field_int(b"object", b"delta"),
    Some(i64::MIN)
  );
  assert!(filter
    .get_filter_state_field_string(b"object", b"delta")
    .is_none());
  assert_eq!(filter.get_filter_state_field_int(b"other", b"delta"), None);
}

// Single-slot store backing the has_filter_state FFI stub below.
static HAS_FILTER_STATE_RESULT: std::sync::atomic::AtomicBool =
  std::sync::atomic::AtomicBool::new(false);

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_has_filter_state(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  _key: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  HAS_FILTER_STATE_RESULT.load(std::sync::atomic::Ordering::SeqCst)
}

#[test]
fn test_http_has_filter_state() {
  let envoy_filter = http::EnvoyHttpFilterImpl {
    raw_ptr: std::ptr::null_mut(),
  };

  HAS_FILTER_STATE_RESULT.store(false, std::sync::atomic::Ordering::SeqCst);
  assert!(!envoy_filter.has_filter_state(b"key"));

  HAS_FILTER_STATE_RESULT.store(true, std::sync::atomic::Ordering::SeqCst);
  assert!(envoy_filter.has_filter_state(b"key"));
}

// =========================================================================
// Span ABI stubs
// =========================================================================

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_get_active_span(
  _filter: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
) -> abi::envoy_dynamic_module_type_span_envoy_ptr {
  1 as abi::envoy_dynamic_module_type_span_envoy_ptr
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_span_set_tag(
  _span: abi::envoy_dynamic_module_type_span_envoy_ptr,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  _value: abi::envoy_dynamic_module_type_module_buffer,
) {
}

static SET_TAG_BATCH_CALLED: AtomicBool = AtomicBool::new(false);
static SET_TAG_BATCH_COUNT: AtomicUsize = AtomicUsize::new(0);

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_span_set_tag_batch(
  _span: abi::envoy_dynamic_module_type_span_envoy_ptr,
  _tags: *const abi::envoy_dynamic_module_type_module_key_value_pair,
  tags_size: usize,
) {
  SET_TAG_BATCH_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
  SET_TAG_BATCH_COUNT.store(tags_size, std::sync::atomic::Ordering::SeqCst);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_span_set_operation(
  _span: abi::envoy_dynamic_module_type_span_envoy_ptr,
  _operation: abi::envoy_dynamic_module_type_module_buffer,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_span_log(
  _filter: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  _span: abi::envoy_dynamic_module_type_span_envoy_ptr,
  _event: abi::envoy_dynamic_module_type_module_buffer,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_span_set_sampled(
  _span: abi::envoy_dynamic_module_type_span_envoy_ptr,
  _sampled: bool,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_span_disable_local_decision(
  _span: abi::envoy_dynamic_module_type_span_envoy_ptr,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_span_get_baggage(
  _span: abi::envoy_dynamic_module_type_span_envoy_ptr,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  _value: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_span_set_baggage(
  _span: abi::envoy_dynamic_module_type_span_envoy_ptr,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  _value: abi::envoy_dynamic_module_type_module_buffer,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_span_get_trace_id(
  _span: abi::envoy_dynamic_module_type_span_envoy_ptr,
  _value: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_span_get_span_id(
  _span: abi::envoy_dynamic_module_type_span_envoy_ptr,
  _value: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  false
}

static SPAN_IS_SAMPLED_RESULT: AtomicBool = AtomicBool::new(false);

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_span_is_sampled(
  _span: abi::envoy_dynamic_module_type_span_envoy_ptr,
) -> bool {
  SPAN_IS_SAMPLED_RESULT.load(std::sync::atomic::Ordering::SeqCst)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_span_spawn_child(
  _filter: abi::envoy_dynamic_module_type_http_filter_envoy_ptr,
  _span: abi::envoy_dynamic_module_type_span_envoy_ptr,
  _operation: abi::envoy_dynamic_module_type_module_buffer,
) -> abi::envoy_dynamic_module_type_child_span_module_ptr {
  std::ptr::null_mut()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_child_span_finish(
  _child_span: abi::envoy_dynamic_module_type_child_span_module_ptr,
) {
}

#[test]
fn test_span_set_tags_batch() {
  use std::sync::atomic::Ordering;
  SET_TAG_BATCH_CALLED.store(false, Ordering::SeqCst);
  SET_TAG_BATCH_COUNT.store(0, Ordering::SeqCst);

  let envoy_filter = http::EnvoyHttpFilterImpl {
    raw_ptr: std::ptr::null_mut(),
  };
  let span = envoy_filter
    .get_active_span()
    .expect("stub returns non-null");
  span.set_tags(&[("k1", "v1"), ("k2", "v2"), ("k3", "v3")]);

  assert!(SET_TAG_BATCH_CALLED.load(Ordering::SeqCst));
  assert_eq!(SET_TAG_BATCH_COUNT.load(Ordering::SeqCst), 3);
}

#[test]
fn test_span_is_sampled() {
  use std::sync::atomic::Ordering;

  let envoy_filter = http::EnvoyHttpFilterImpl {
    raw_ptr: std::ptr::null_mut(),
  };
  let span = envoy_filter
    .get_active_span()
    .expect("stub returns non-null");
  SPAN_IS_SAMPLED_RESULT.store(true, Ordering::SeqCst);
  assert!(span.is_sampled());
  SPAN_IS_SAMPLED_RESULT.store(false, Ordering::SeqCst);
  assert!(!span.is_sampled());
}

thread_local! {
  // Per thread, so tests running in parallel do not see each other's closes.
  static NETWORK_CLOSE_CALLED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_close(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  _close_type: abi::envoy_dynamic_module_type_network_connection_close_type,
) {
  NETWORK_CLOSE_CALLED.set(true);
}

thread_local! {
  // Per thread, so tests running in parallel do not see each other's closes.
  static LISTENER_CLOSE_SOCKET_CALLED: std::cell::Cell<bool> =
    const { std::cell::Cell::new(false) };
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_listener_filter_close_socket(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_listener_filter_envoy_ptr,
  _details: abi::envoy_dynamic_module_type_module_buffer,
) {
  LISTENER_CLOSE_SOCKET_CALLED.set(true);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_listener_filter_continue_filter_chain(
  _filter_envoy_ptr: abi::envoy_dynamic_module_type_listener_filter_envoy_ptr,
  _success: bool,
) {
}

#[test]
fn test_catch_unwind_http_filter_panic() {
  struct PanicFilter;
  impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for PanicFilter {
    fn on_request_headers(
      &self,
      _envoy_filter: &mut EHF,
      _end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
      panic!("intentional panic in on_request_headers");
    }
  }

  SEND_RESPONSE_STATUS_CODE.set(0);

  let mut envoy_filter = http::EnvoyHttpFilterImpl::new(std::ptr::null_mut());
  let mut wrapper = CatchUnwind::new(PanicFilter);

  let status = HttpFilter::on_request_headers(&mut wrapper, &mut envoy_filter, false);
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration,
  );
  assert_eq!(SEND_RESPONSE_STATUS_CODE.get(), 500);
}

#[test]
fn test_catch_unwind_network_filter_panic() {
  struct PanicFilter;
  impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for PanicFilter {
    fn on_read(
      &self,
      _envoy_filter: &mut ENF,
      _data_length: usize,
      _end_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
      panic!("intentional panic in on_read");
    }
  }

  NETWORK_CLOSE_CALLED.set(false);

  let mut envoy_filter = network::EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  let mut wrapper = CatchUnwind::new(PanicFilter);

  let status = NetworkFilter::on_read(&mut wrapper, &mut envoy_filter, 0, false);
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration,
  );
  assert!(NETWORK_CLOSE_CALLED.get());
}

#[test]
fn test_catch_unwind_listener_filter_panic() {
  struct PanicFilter;
  impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for PanicFilter {
    fn on_accept(
      &self,
      _envoy_filter: &mut ELF,
    ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
      panic!("intentional panic in on_accept");
    }
  }

  LISTENER_CLOSE_SOCKET_CALLED.set(false);

  let mut envoy_filter = listener::EnvoyListenerFilterImpl {
    raw: std::ptr::null_mut(),
  };
  let mut wrapper = CatchUnwind::new(PanicFilter);

  let status = ListenerFilter::on_accept(&mut wrapper, &mut envoy_filter);
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_on_listener_filter_status::StopIteration,
  );
  assert!(LISTENER_CLOSE_SOCKET_CALLED.get());
}

#[test]
fn test_catch_unwind_http_response_headers_panic() {
  struct PanicFilter;
  impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for PanicFilter {
    fn on_response_headers(
      &self,
      _envoy_filter: &mut EHF,
      _end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
      panic!("intentional panic in on_response_headers");
    }
  }

  RESET_STREAM_CALLED.set(false);

  let mut envoy_filter = http::EnvoyHttpFilterImpl::new(std::ptr::null_mut());
  let mut wrapper = CatchUnwind::new(PanicFilter);

  let status = HttpFilter::on_response_headers(&mut wrapper, &mut envoy_filter, false);
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::StopIteration,
  );
  assert!(RESET_STREAM_CALLED.get());
}

#[test]
fn test_catch_unwind_network_on_write_panic() {
  struct PanicFilter;
  impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for PanicFilter {
    fn on_write(
      &self,
      _envoy_filter: &mut ENF,
      _data_length: usize,
      _end_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
      panic!("intentional panic in on_write");
    }
  }

  NETWORK_CLOSE_CALLED.set(false);

  let mut envoy_filter = network::EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  let mut wrapper = CatchUnwind::new(PanicFilter);

  let status = NetworkFilter::on_write(&mut wrapper, &mut envoy_filter, 0, false);
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration,
  );
  assert!(NETWORK_CLOSE_CALLED.get());
}

// Connection events can be the last callback on an idle connection. A panic must schedule
// closing an open connection, while LocalClose and RemoteClose must not schedule another close.
#[test]
fn test_catch_unwind_network_connection_event_panic_schedules_close() {
  struct EventFilter {
    panic: bool,
    calls: std::rc::Rc<std::cell::Cell<usize>>,
  }
  impl NetworkFilter<MockEnvoyNetworkFilter> for EventFilter {
    fn on_event(
      &self,
      _envoy: &mut MockEnvoyNetworkFilter,
      _event: abi::envoy_dynamic_module_type_network_connection_event,
    ) {
      self.calls.set(self.calls.get() + 1);
      assert!(!self.panic, "intentional connection-event panic");
    }
  }

  use abi::envoy_dynamic_module_type_network_connection_event as Event;
  for event in [
    Event::Connected,
    Event::ConnectedZeroRtt,
    Event::LocalClose,
    Event::RemoteClose,
  ] {
    for panic in [true, false] {
      let already_closed = matches!(event, Event::LocalClose | Event::RemoteClose);
      let calls = std::rc::Rc::new(std::cell::Cell::new(0));
      let wrapper = CatchUnwind::new(EventFilter {
        panic,
        calls: calls.clone(),
      });
      let mut envoy = MockEnvoyNetworkFilter::default();
      envoy.expect_close().times(0);
      envoy
        .expect_new_scheduler()
        .times(if panic && !already_closed { 1 } else { 0 })
        .returning(|| {
          let mut scheduler = network::MockEnvoyNetworkFilterScheduler::new();
          scheduler
            .expect_commit()
            .with(mockall::predicate::eq(0))
            .times(1)
            .return_const(());
          Box::new(scheduler)
        });
      NetworkFilter::on_event(&wrapper, &mut envoy, event);
      NetworkFilter::on_event(&wrapper, &mut envoy, event);
      assert_eq!(calls.get(), if panic { 1 } else { 2 });
      envoy.checkpoint();

      envoy
        .expect_close()
        .with(mockall::predicate::eq(
          abi::envoy_dynamic_module_type_network_connection_close_type::Abort,
        ))
        .times(if panic && !already_closed { 1 } else { 0 })
        .return_const(());
      // The connection closes from the scheduled event, without waiting for another data hook.
      NetworkFilter::on_scheduled(&wrapper, &mut envoy, 0);
      NetworkFilter::on_scheduled(&wrapper, &mut envoy, 0);
      if panic {
        assert_eq!(
          NetworkFilter::on_read(&wrapper, &mut envoy, 0, false),
          abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
        );
      }
      assert_eq!(calls.get(), if panic { 1 } else { 2 });
    }
  }
}

// A watermark raised by another filter's write has no enclosing wrapper hook to close the
// connection. It must schedule a close even when no more data ever reaches this filter.
#[test]
fn test_catch_unwind_network_watermark_panic_schedules_close() {
  struct PanicFilter;
  impl NetworkFilter<MockEnvoyNetworkFilter> for PanicFilter {
    fn on_above_write_buffer_high_watermark(&self, _envoy: &mut MockEnvoyNetworkFilter) {
      panic!("intentional panic in high watermark hook");
    }
    fn on_below_write_buffer_low_watermark(&self, _envoy: &mut MockEnvoyNetworkFilter) {
      panic!("intentional panic in low watermark hook");
    }
    fn on_scheduled(&self, _envoy: &mut MockEnvoyNetworkFilter, _event_id: u64) {
      panic!("a poisoned filter must not receive scheduled events");
    }
  }

  use abi::envoy_dynamic_module_type_network_connection_event as Event;
  for high_watermark in [true, false] {
    for event in [
      None,
      Some(Event::Connected),
      Some(Event::ConnectedZeroRtt),
      Some(Event::LocalClose),
      Some(Event::RemoteClose),
    ] {
      let wrapper = CatchUnwind::new(PanicFilter);
      let mut envoy = MockEnvoyNetworkFilter::default();
      envoy.expect_close().times(0);
      envoy.expect_new_scheduler().times(1).returning(|| {
        let mut scheduler = network::MockEnvoyNetworkFilterScheduler::new();
        scheduler
          .expect_commit()
          .with(mockall::predicate::eq(0))
          .times(1)
          .return_const(());
        Box::new(scheduler)
      });
      if high_watermark {
        NetworkFilter::on_above_write_buffer_high_watermark(&wrapper, &mut envoy);
      } else {
        NetworkFilter::on_below_write_buffer_low_watermark(&wrapper, &mut envoy);
      }
      // Neither repeated nor opposite watermark notifications may schedule again.
      NetworkFilter::on_above_write_buffer_high_watermark(&wrapper, &mut envoy);
      NetworkFilter::on_below_write_buffer_low_watermark(&wrapper, &mut envoy);
      envoy.checkpoint();

      if let Some(event) = event {
        NetworkFilter::on_event(&wrapper, &mut envoy, event);
      }
      let already_closed = matches!(event, Some(Event::LocalClose | Event::RemoteClose));
      envoy
        .expect_close()
        .with(mockall::predicate::eq(
          abi::envoy_dynamic_module_type_network_connection_close_type::Abort,
        ))
        .times(if already_closed { 0 } else { 1 })
        .return_const(());
      // The first scheduled event performs the close without forwarding to the poisoned filter.
      // It can be a previously queued module event rather than the wrapper's own event.
      NetworkFilter::on_scheduled(&wrapper, &mut envoy, 42);
      NetworkFilter::on_scheduled(&wrapper, &mut envoy, 0);
      // Even a later data-path callback must not ask for a second close.
      assert_eq!(
        NetworkFilter::on_read(&wrapper, &mut envoy, 0, false),
        abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
      );
      NetworkFilter::on_above_write_buffer_high_watermark(&wrapper, &mut envoy);
      NetworkFilter::on_below_write_buffer_low_watermark(&wrapper, &mut envoy);
    }
  }
}

// Both a nested watermark and its enclosing watermark may panic. Only one close is scheduled,
// and a close event delivered before the panic must prevent scheduling anything at all.
#[test]
fn test_catch_unwind_network_nested_watermarks_schedule_at_most_one_close() {
  thread_local! {
    static WRAPPER_PTR: std::cell::Cell<*const std::ffi::c_void> =
      const { std::cell::Cell::new(std::ptr::null()) };
  }
  struct NestedPanicFilter {
    closed_before_panic: bool,
  }
  impl NetworkFilter<MockEnvoyNetworkFilter> for NestedPanicFilter {
    fn on_above_write_buffer_high_watermark(&self, envoy: &mut MockEnvoyNetworkFilter) {
      let wrapper =
        unsafe { &*(WRAPPER_PTR.with(|p| p.get()) as *const CatchUnwind<NestedPanicFilter>) };
      if self.closed_before_panic {
        NetworkFilter::on_event(
          wrapper,
          envoy,
          abi::envoy_dynamic_module_type_network_connection_event::LocalClose,
        );
      } else {
        NetworkFilter::on_below_write_buffer_low_watermark(wrapper, envoy);
      }
      panic!("intentional outer watermark panic");
    }
    fn on_below_write_buffer_low_watermark(&self, _envoy: &mut MockEnvoyNetworkFilter) {
      panic!("intentional nested watermark panic");
    }
  }

  for closed_before_panic in [false, true] {
    let wrapper = CatchUnwind::new(NestedPanicFilter {
      closed_before_panic,
    });
    WRAPPER_PTR.with(|p| p.set(&wrapper as *const CatchUnwind<NestedPanicFilter> as *const _));
    let mut envoy = MockEnvoyNetworkFilter::default();
    envoy.expect_close().times(0);
    envoy
      .expect_new_scheduler()
      .times(if closed_before_panic { 0 } else { 1 })
      .returning(|| {
        let mut scheduler = network::MockEnvoyNetworkFilterScheduler::new();
        scheduler
          .expect_commit()
          .with(mockall::predicate::eq(0))
          .times(1)
          .return_const(());
        Box::new(scheduler)
      });
    NetworkFilter::on_above_write_buffer_high_watermark(&wrapper, &mut envoy);
    envoy.checkpoint();

    envoy
      .expect_close()
      .with(mockall::predicate::eq(
        abi::envoy_dynamic_module_type_network_connection_close_type::Abort,
      ))
      .times(if closed_before_panic { 0 } else { 1 })
      .returning(|_| {
        let wrapper =
          unsafe { &*(WRAPPER_PTR.with(|p| p.get()) as *const CatchUnwind<NestedPanicFilter>) };
        let mut nested_envoy = MockEnvoyNetworkFilter::default();
        // Closing may synchronously re-enter the wrapper before it raises LocalClose. The
        // guard must already be set so neither the nested nor the queued callback closes again.
        assert_eq!(
          NetworkFilter::on_read(wrapper, &mut nested_envoy, 0, false),
          abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
        );
        NetworkFilter::on_scheduled(wrapper, &mut nested_envoy, 0);
        NetworkFilter::on_event(
          wrapper,
          &mut nested_envoy,
          abi::envoy_dynamic_module_type_network_connection_event::LocalClose,
        );
      });
    NetworkFilter::on_scheduled(&wrapper, &mut envoy, 0);
    NetworkFilter::on_scheduled(&wrapper, &mut envoy, 0);
    WRAPPER_PTR.with(|p| p.set(std::ptr::null()));
  }
}

// A watermark hook can panic inside a data or async hook without unwinding the outer hook. The
// outer hook must still fail closed, and subsequent callbacks must skip the poisoned filter.
#[test]
fn test_catch_unwind_network_hook_fails_closed_when_a_nested_hook_panics() {
  thread_local! {
    static WRAPPER_PTR: std::cell::Cell<*const std::ffi::c_void> =
      const { std::cell::Cell::new(std::ptr::null()) };
  }
  struct NestedPanicFilter {
    panic: bool,
    high_watermark: bool,
    panic_after_watermark: bool,
    calls: std::rc::Rc<std::cell::Cell<usize>>,
  }
  impl NestedPanicFilter {
    fn run(
      &self,
      envoy_filter: &mut MockEnvoyNetworkFilter,
    ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
      self.calls.set(self.calls.get() + 1);
      // Re-enter through the same shared wrapper, as the FFI trampolines do.
      let wrapper =
        unsafe { &*(WRAPPER_PTR.with(|p| p.get()) as *const CatchUnwind<NestedPanicFilter>) };
      if self.high_watermark {
        NetworkFilter::on_above_write_buffer_high_watermark(wrapper, envoy_filter);
      } else {
        NetworkFilter::on_below_write_buffer_low_watermark(wrapper, envoy_filter);
      }
      assert!(!self.panic_after_watermark, "intentional outer hook panic");
      abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
    }
  }
  impl NetworkFilter<MockEnvoyNetworkFilter> for NestedPanicFilter {
    fn on_new_connection(
      &self,
      envoy_filter: &mut MockEnvoyNetworkFilter,
    ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
      self.run(envoy_filter)
    }
    fn on_read(
      &self,
      envoy_filter: &mut MockEnvoyNetworkFilter,
      _data_length: usize,
      _end_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
      self.run(envoy_filter)
    }
    fn on_write(
      &self,
      envoy_filter: &mut MockEnvoyNetworkFilter,
      _data_length: usize,
      _end_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
      self.run(envoy_filter)
    }
    fn on_scheduled(&self, envoy_filter: &mut MockEnvoyNetworkFilter, _event_id: u64) {
      self.run(envoy_filter);
    }
    fn on_http_callout_done(
      &self,
      envoy_filter: &mut MockEnvoyNetworkFilter,
      _callout_id: u64,
      _result: abi::envoy_dynamic_module_type_http_callout_result,
      _headers: Vec<(EnvoyBuffer, EnvoyBuffer)>,
      _body_chunks: Vec<EnvoyBuffer>,
    ) {
      self.run(envoy_filter);
    }
    fn on_timer_fired(
      &self,
      envoy_filter: &mut MockEnvoyNetworkFilter,
      _timer: &dyn EnvoyNetworkFilterTimer,
    ) {
      self.run(envoy_filter);
    }
    fn on_write_buffer_drained(&self, envoy_filter: &mut MockEnvoyNetworkFilter) {
      self.run(envoy_filter);
    }
    fn on_above_write_buffer_high_watermark(&self, _envoy_filter: &mut MockEnvoyNetworkFilter) {
      assert!(!self.panic, "intentional panic in high watermark hook");
    }
    fn on_below_write_buffer_low_watermark(&self, _envoy_filter: &mut MockEnvoyNetworkFilter) {
      assert!(!self.panic, "intentional panic in low watermark hook");
    }
  }

  type Hook = fn(
    &CatchUnwind<NestedPanicFilter>,
    &mut MockEnvoyNetworkFilter,
  ) -> Option<abi::envoy_dynamic_module_type_on_network_filter_data_status>;
  let hooks: [(Hook, bool); 7] = [
    (|w, e| Some(NetworkFilter::on_new_connection(w, e)), true),
    (|w, e| Some(NetworkFilter::on_read(w, e, 0, false)), true),
    (|w, e| Some(NetworkFilter::on_write(w, e, 0, false)), true),
    (
      |w, e| {
        NetworkFilter::on_scheduled(w, e, 1);
        None
      },
      false,
    ),
    (
      |w, e| {
        NetworkFilter::on_http_callout_done(
          w,
          e,
          1,
          abi::envoy_dynamic_module_type_http_callout_result::Success,
          vec![],
          vec![],
        );
        None
      },
      false,
    ),
    (
      |w, e| {
        NetworkFilter::on_timer_fired(w, e, &network::MockEnvoyNetworkFilterTimer::new());
        None
      },
      false,
    ),
    (
      |w, e| {
        NetworkFilter::on_write_buffer_drained(w, e);
        None
      },
      false,
    ),
  ];
  for (hook, returns_status) in hooks {
    for high_watermark in [true, false] {
      for (panic, panic_after_watermark) in [(false, false), (true, false), (true, true)] {
        let calls = std::rc::Rc::new(std::cell::Cell::new(0));
        let wrapper = CatchUnwind::new(NestedPanicFilter {
          panic,
          high_watermark,
          panic_after_watermark,
          calls: calls.clone(),
        });
        WRAPPER_PTR.with(|p| p.set(&wrapper as *const CatchUnwind<NestedPanicFilter> as *const _));
        let mut envoy_filter = MockEnvoyNetworkFilter::default();
        envoy_filter
          .expect_new_scheduler()
          .times(if panic { 1 } else { 0 })
          .returning(|| {
            let mut scheduler = network::MockEnvoyNetworkFilterScheduler::new();
            scheduler
              .expect_commit()
              .with(mockall::predicate::eq(0))
              .times(1)
              .return_const(());
            Box::new(scheduler)
          });
        envoy_filter
          .expect_close()
          .with(mockall::predicate::eq(
            abi::envoy_dynamic_module_type_network_connection_close_type::Abort,
          ))
          .times(if panic { 1 } else { 0 })
          .return_const(());
        let expected = returns_status.then_some(
          if panic {
            abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
          } else {
            abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
          },
        );
        assert_eq!(hook(&wrapper, &mut envoy_filter), expected);
        assert_eq!(calls.get(), 1);
        envoy_filter.checkpoint();
        envoy_filter
          .expect_close()
          .with(mockall::predicate::eq(
            abi::envoy_dynamic_module_type_network_connection_close_type::Abort,
          ))
          .times(0)
          .return_const(());
        // Later async callbacks skip the poisoned filter without closing again. Status hooks
        // still fail closed if Envoy invokes one after poisoning.
        assert_eq!(hook(&wrapper, &mut envoy_filter), expected);
        assert_eq!(calls.get(), if panic { 1 } else { 2 });
        if panic {
          // The enclosing hook took over the close; the queued event must not close again.
          NetworkFilter::on_scheduled(&wrapper, &mut envoy_filter, 0);
          assert_eq!(calls.get(), 1);
        }
        WRAPPER_PTR.with(|p| p.set(std::ptr::null()));
      }
    }
  }
}

#[test]
fn test_catch_unwind_network_write_buffer_drained() {
  thread_local! {
    static DRAINED_CALLS: std::cell::Cell<u32> = const { std::cell::Cell::new(0) };
  }
  struct DrainedFilter {
    panic: bool,
  }
  impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for DrainedFilter {
    fn on_write_buffer_drained(&self, _envoy_filter: &mut ENF) {
      DRAINED_CALLS.with(|calls| calls.set(calls.get() + 1));
      if self.panic {
        panic!("intentional panic in on_write_buffer_drained");
      }
    }
  }

  let mut envoy_filter = network::EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };

  // The wrapper passes the event on to the filter it wraps.
  DRAINED_CALLS.with(|calls| calls.set(0));
  let mut wrapper = CatchUnwind::new(DrainedFilter { panic: false });
  NetworkFilter::on_write_buffer_drained(&mut wrapper, &mut envoy_filter);
  NetworkFilter::on_write_buffer_drained(&mut wrapper, &mut envoy_filter);
  assert_eq!(DRAINED_CALLS.with(std::cell::Cell::get), 2);

  // A panic in the event is caught and closes the connection, and the filter isn't called again.
  DRAINED_CALLS.with(|calls| calls.set(0));
  NETWORK_CLOSE_CALLED.set(false);
  let mut wrapper = CatchUnwind::new(DrainedFilter { panic: true });
  NetworkFilter::on_write_buffer_drained(&mut wrapper, &mut envoy_filter);
  assert!(NETWORK_CLOSE_CALLED.get());
  NetworkFilter::on_write_buffer_drained(&mut wrapper, &mut envoy_filter);
  assert_eq!(DRAINED_CALLS.with(std::cell::Cell::get), 1);
}

#[test]
fn test_catch_unwind_network_timer_fired() {
  thread_local! {
    static TIMER_CALLS: std::cell::Cell<u32> = const { std::cell::Cell::new(0) };
  }
  struct TimerFilter {
    panic: bool,
  }
  impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for TimerFilter {
    fn on_timer_fired(&self, _envoy_filter: &mut ENF, _timer: &dyn EnvoyNetworkFilterTimer) {
      TIMER_CALLS.with(|calls| calls.set(calls.get() + 1));
      if self.panic {
        panic!("intentional panic in on_timer_fired");
      }
    }
  }

  let mut envoy_filter = network::EnvoyNetworkFilterImpl {
    raw: std::ptr::null_mut(),
  };
  let timer = network::MockEnvoyNetworkFilterTimer::new();

  // The wrapper passes the event on to the filter it wraps.
  TIMER_CALLS.with(|calls| calls.set(0));
  let mut wrapper = CatchUnwind::new(TimerFilter { panic: false });
  NetworkFilter::on_timer_fired(&mut wrapper, &mut envoy_filter, &timer);
  NetworkFilter::on_timer_fired(&mut wrapper, &mut envoy_filter, &timer);
  assert_eq!(TIMER_CALLS.with(std::cell::Cell::get), 2);

  // A panic in the event is caught and closes the connection, and the filter isn't called again.
  TIMER_CALLS.with(|calls| calls.set(0));
  NETWORK_CLOSE_CALLED.set(false);
  let mut wrapper = CatchUnwind::new(TimerFilter { panic: true });
  NetworkFilter::on_timer_fired(&mut wrapper, &mut envoy_filter, &timer);
  assert!(NETWORK_CLOSE_CALLED.get());
  NetworkFilter::on_timer_fired(&mut wrapper, &mut envoy_filter, &timer);
  assert_eq!(TIMER_CALLS.with(std::cell::Cell::get), 1);
}

#[test]
fn test_catch_unwind_listener_on_data_panic() {
  struct PanicFilter;
  impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for PanicFilter {
    fn on_data(
      &self,
      _envoy_filter: &mut ELF,
      _data_length: usize,
    ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
      panic!("intentional panic in on_data");
    }
  }

  LISTENER_CLOSE_SOCKET_CALLED.set(false);

  let mut envoy_filter = listener::EnvoyListenerFilterImpl {
    raw: std::ptr::null_mut(),
  };
  let mut wrapper = CatchUnwind::new(PanicFilter);

  let status = ListenerFilter::on_data(&mut wrapper, &mut envoy_filter, 256);
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_on_listener_filter_status::StopIteration,
  );
  assert!(LISTENER_CLOSE_SOCKET_CALLED.get());
}

// Expects `closes` rejections: the socket closes first, then the filter chain ends.
fn expect_listener_rejections(envoy: &mut listener::MockEnvoyListenerFilter, closes: usize) {
  let mut seq = mockall::Sequence::new();
  for _ in 0 .. closes {
    envoy
      .expect_close_socket()
      .withf(|details| *details == Some("filter panic"))
      .times(1)
      .in_sequence(&mut seq)
      .return_const(());
    envoy
      .expect_continue_filter_chain()
      .with(mockall::predicate::eq(false))
      .times(1)
      .in_sequence(&mut seq)
      .return_const(());
  }
}

// Expects `commits` scheduled closes.
fn expect_listener_scheduled_closes(envoy: &mut listener::MockEnvoyListenerFilter, commits: usize) {
  envoy.expect_new_scheduler().times(commits).returning(|| {
    let mut scheduler = listener::MockEnvoyListenerFilterScheduler::new();
    scheduler
      .expect_commit()
      .with(mockall::predicate::eq(0))
      .times(1)
      .return_const(());
    Box::new(scheduler)
  });
}

type ListenerHook<F> = fn(&CatchUnwind<F>, &mut listener::MockEnvoyListenerFilter);

// The hooks that reject the connection when they fail.
fn listener_failing_hooks<F: ListenerFilter<listener::MockEnvoyListenerFilter>>(
) -> [(&'static str, ListenerHook<F>); 4] {
  use abi::envoy_dynamic_module_type_on_listener_filter_status::StopIteration;
  [
    ("on_accept", |wrapper, envoy| {
      assert_eq!(wrapper.on_accept(envoy), StopIteration)
    }),
    ("on_data", |wrapper, envoy| {
      assert_eq!(wrapper.on_data(envoy, 256), StopIteration)
    }),
    ("on_http_callout_done", |wrapper, envoy| {
      wrapper.on_http_callout_done(
        envoy,
        1,
        abi::envoy_dynamic_module_type_http_callout_result::Success,
        Vec::new(),
        Vec::new(),
      )
    }),
    ("on_scheduled", |wrapper, envoy| {
      wrapper.on_scheduled(envoy, 1)
    }),
  ]
}

// A listener filter whose hooks all run `on_hook`, for the tests below.
struct ListenerHookFilter<F>(F);
impl<F: Fn(&str, &mut listener::MockEnvoyListenerFilter)>
  ListenerFilter<listener::MockEnvoyListenerFilter> for ListenerHookFilter<F>
{
  fn on_accept(
    &self,
    envoy: &mut listener::MockEnvoyListenerFilter,
  ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
    (self.0)("on_accept", envoy);
    abi::envoy_dynamic_module_type_on_listener_filter_status::Continue
  }

  fn on_data(
    &self,
    envoy: &mut listener::MockEnvoyListenerFilter,
    _data_length: usize,
  ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
    (self.0)("on_data", envoy);
    abi::envoy_dynamic_module_type_on_listener_filter_status::Continue
  }

  fn max_read_bytes(&self, envoy: &mut listener::MockEnvoyListenerFilter) -> usize {
    (self.0)("max_read_bytes", envoy);
    512
  }

  fn on_close(&self, envoy: &mut listener::MockEnvoyListenerFilter) {
    (self.0)("on_close", envoy);
  }

  fn on_http_callout_done(
    &self,
    envoy: &mut listener::MockEnvoyListenerFilter,
    _callout_id: u64,
    _result: abi::envoy_dynamic_module_type_http_callout_result,
    _response_headers: Vec<(EnvoyBuffer, EnvoyBuffer)>,
    _response_body: Vec<EnvoyBuffer>,
  ) {
    (self.0)("on_http_callout_done", envoy);
  }

  fn on_scheduled(&self, envoy: &mut listener::MockEnvoyListenerFilter, _event_id: u64) {
    (self.0)("on_scheduled", envoy);
  }
}

// A panicking hook closes the socket and ends the filter chain, and only the first failure does,
// since closing the socket twice is an error.
#[test]
fn test_catch_unwind_listener_hook_panic_rejects_the_connection_once() {
  fn panicking_hook(name: &str, _envoy: &mut listener::MockEnvoyListenerFilter) {
    panic!("intentional panic in {name}");
  }
  for (_, hook) in listener_failing_hooks() {
    let wrapper = CatchUnwind::new(ListenerHookFilter(panicking_hook));
    let mut envoy = listener::MockEnvoyListenerFilter::new();
    expect_listener_rejections(&mut envoy, 1);
    hook(&wrapper, &mut envoy);
    for (_, later_hook) in listener_failing_hooks() {
      later_hook(&wrapper, &mut envoy);
    }
  }
}

// Envoy answers `EnvoyListenerFilter::max_read_bytes` with the module's own hook, so the wrapper
// catches a panic there while the hook that asked is still running, and that hook then returns
// normally. It must still fail closed, and take over the close that the nested panic scheduled.
#[test]
fn test_catch_unwind_listener_hook_fails_closed_when_a_nested_hook_panics() {
  thread_local! {
    static WRAPPER: std::cell::Cell<*const std::ffi::c_void> =
      const { std::cell::Cell::new(std::ptr::null()) };
  }
  type HookFn = fn(&str, &mut listener::MockEnvoyListenerFilter);
  fn asks_for_the_limit(name: &str, envoy: &mut listener::MockEnvoyListenerFilter) {
    assert_ne!(
      name, "max_read_bytes",
      "intentional panic in max_read_bytes"
    );
    // Re-enter through the same shared wrapper, as the FFI trampoline does.
    let wrapper = unsafe { &*(WRAPPER.get() as *const CatchUnwind<ListenerHookFilter<HookFn>>) };
    assert_eq!(wrapper.max_read_bytes(envoy), 0);
  }

  for (_, hook) in listener_failing_hooks() {
    let wrapper = CatchUnwind::new(ListenerHookFilter(asks_for_the_limit as HookFn));
    WRAPPER.set(&wrapper as *const _ as *const std::ffi::c_void);
    let mut envoy = listener::MockEnvoyListenerFilter::new();
    expect_listener_scheduled_closes(&mut envoy, 1);
    expect_listener_rejections(&mut envoy, 1);
    hook(&wrapper, &mut envoy);
    envoy.checkpoint();

    // The event that the nested panic scheduled has nothing left to do.
    wrapper.on_scheduled(&mut envoy, 0);
  }
}

// Envoy also asks for the limit itself, after `on_accept` returned `StopIteration`. A limit of zero
// then means that the filter gets no data, so no later hook may run to close the socket.
#[test]
fn test_catch_unwind_listener_max_read_bytes_panic_schedules_close() {
  fn panics_on_the_limit(name: &str, _envoy: &mut listener::MockEnvoyListenerFilter) {
    assert_ne!(
      name, "max_read_bytes",
      "intentional panic in max_read_bytes"
    );
    panic!("{name} ran on a poisoned filter");
  }

  // The scheduled event carries out the close.
  let wrapper = CatchUnwind::new(ListenerHookFilter(panics_on_the_limit));
  let mut envoy = listener::MockEnvoyListenerFilter::new();
  expect_listener_scheduled_closes(&mut envoy, 1);
  assert_eq!(wrapper.max_read_bytes(&mut envoy), 0);
  assert_eq!(wrapper.max_read_bytes(&mut envoy), 0);
  envoy.checkpoint();
  expect_listener_rejections(&mut envoy, 1);
  wrapper.on_scheduled(&mut envoy, 0);
  wrapper.on_scheduled(&mut envoy, 0);
  envoy.checkpoint();

  // `on_data` runs first and takes over the close.
  let wrapper = CatchUnwind::new(ListenerHookFilter(panics_on_the_limit));
  expect_listener_scheduled_closes(&mut envoy, 1);
  assert_eq!(wrapper.max_read_bytes(&mut envoy), 0);
  envoy.checkpoint();
  expect_listener_rejections(&mut envoy, 1);
  assert_eq!(
    wrapper.on_data(&mut envoy, 256),
    abi::envoy_dynamic_module_type_on_listener_filter_status::StopIteration
  );
  wrapper.on_scheduled(&mut envoy, 0);
  envoy.checkpoint();

  // The peer closes first, so Envoy closes the socket itself.
  let wrapper = CatchUnwind::new(ListenerHookFilter(panics_on_the_limit));
  expect_listener_scheduled_closes(&mut envoy, 1);
  assert_eq!(wrapper.max_read_bytes(&mut envoy), 0);
  envoy.checkpoint();
  wrapper.on_close(&mut envoy);
  wrapper.on_scheduled(&mut envoy, 0);
}

#[test]
fn test_catch_unwind_http_callout_done_after_poison_is_skipped() {
  struct PanicFilter;
  impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for PanicFilter {
    fn on_request_headers(
      &self,
      _envoy_filter: &mut EHF,
      _end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
      panic!("intentional panic in on_request_headers");
    }
  }

  let mut wrapper = CatchUnwind::new(PanicFilter);

  let status = HttpFilter::on_request_headers(
    &mut wrapper,
    &mut http::EnvoyHttpFilterImpl::new(std::ptr::null_mut()),
    false,
  );
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration,
  );

  let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
    HttpFilter::on_http_callout_done(
      &mut wrapper,
      &mut http::EnvoyHttpFilterImpl::new(std::ptr::null_mut()),
      1,
      abi::envoy_dynamic_module_type_http_callout_result::Success,
      None,
      None,
    );
  }));
  assert!(
    result.is_ok(),
    "late on_http_callout_done should be skipped after CatchUnwind is poisoned",
  );
}

#[test]
fn test_catch_unwind_http_scheduled_after_poison_is_skipped() {
  struct PanicFilter;
  impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for PanicFilter {
    fn on_request_headers(
      &self,
      _envoy_filter: &mut EHF,
      _end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
      panic!("intentional panic in on_request_headers");
    }
  }

  let mut wrapper = CatchUnwind::new(PanicFilter);

  let status = HttpFilter::on_request_headers(
    &mut wrapper,
    &mut http::EnvoyHttpFilterImpl::new(std::ptr::null_mut()),
    false,
  );
  assert_eq!(
    status,
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration,
  );

  let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
    HttpFilter::on_scheduled(
      &mut wrapper,
      &mut http::EnvoyHttpFilterImpl::new(std::ptr::null_mut()),
      1,
    );
  }));
  assert!(
    result.is_ok(),
    "late on_scheduled should be skipped after CatchUnwind is poisoned",
  );
}

// A panic in a callout stream end hook or a downstream watermark hook schedules a stream reset,
// since those hooks can run inside the stream's own teardown or write, so the stream fails closed
// even when no later hook runs to fail it. The scheduled event resets the stream once.
#[test]
fn test_catch_unwind_http_event_hook_panic_schedules_the_reset() {
  struct PanicFilter;
  impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for PanicFilter {
    fn on_http_stream_complete(&self, _envoy_filter: &mut EHF, _stream_handle: u64) {
      panic!("intentional panic in on_http_stream_complete");
    }
    fn on_http_stream_reset(
      &self,
      _envoy_filter: &mut EHF,
      _stream_handle: u64,
      _reset_reason: abi::envoy_dynamic_module_type_http_stream_reset_reason,
    ) {
      panic!("intentional panic in on_http_stream_reset");
    }
    fn on_downstream_above_write_buffer_high_watermark(&self, _envoy_filter: &mut EHF) {
      panic!("intentional panic in on_downstream_above_write_buffer_high_watermark");
    }
    fn on_downstream_below_write_buffer_low_watermark(&self, _envoy_filter: &mut EHF) {
      panic!("intentional panic in on_downstream_below_write_buffer_low_watermark");
    }
  }

  type Hook = fn(&CatchUnwind<PanicFilter>, &mut MockEnvoyHttpFilter);
  let hooks: [Hook; 4] = [
    |w, e| HttpFilter::on_http_stream_complete(w, e, 1),
    |w, e| {
      HttpFilter::on_http_stream_reset(
        w,
        e,
        1,
        abi::envoy_dynamic_module_type_http_stream_reset_reason::LocalReset,
      )
    },
    |w, e| HttpFilter::on_downstream_above_write_buffer_high_watermark(w, e),
    |w, e| HttpFilter::on_downstream_below_write_buffer_low_watermark(w, e),
  ];
  for hook in hooks {
    let wrapper = CatchUnwind::new(PanicFilter);
    let mut envoy_filter = MockEnvoyHttpFilter::default();
    // The mock expects no reset yet, so a reset from inside the hook fails the test.
    envoy_filter.expect_new_scheduler().times(1).returning(|| {
      let mut scheduler = MockEnvoyHttpFilterScheduler::new();
      scheduler.expect_commit().times(1).return_const(());
      Box::new(scheduler)
    });
    hook(&wrapper, &mut envoy_filter);
    // The wrapper is poisoned, so the same hook again neither calls the filter nor schedules.
    hook(&wrapper, &mut envoy_filter);
    envoy_filter.checkpoint();

    envoy_filter.expect_reset_stream().times(1).return_const(());
    HttpFilter::on_scheduled(&wrapper, &mut envoy_filter, 0);
    // The reset runs once, and a later event on the poisoned wrapper is skipped.
    HttpFilter::on_scheduled(&wrapper, &mut envoy_filter, 0);
    envoy_filter.checkpoint();
  }
}

// A status hook whose call poisons the wrapper through a nested hook, such as a callout stream
// reset hook that a module's reset of its callout runs inline and that panics, fails the stream
// closed itself, rather than returning the filter's own status and leaving the stream to the reset
// that the nested hook scheduled.
#[test]
fn test_catch_unwind_http_status_hook_fails_closed_when_a_nested_hook_panics() {
  thread_local! {
    static WRAPPER_PTR: std::cell::Cell<*const std::ffi::c_void> =
      const { std::cell::Cell::new(std::ptr::null()) };
  }
  struct NestedPanicFilter;
  impl HttpFilter<MockEnvoyHttpFilter> for NestedPanicFilter {
    fn on_request_headers(
      &self,
      envoy_filter: &mut MockEnvoyHttpFilter,
      _end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
      let wrapper =
        unsafe { &*(WRAPPER_PTR.with(|p| p.get()) as *const CatchUnwind<NestedPanicFilter>) };
      HttpFilter::on_http_stream_reset(
        wrapper,
        envoy_filter,
        1,
        abi::envoy_dynamic_module_type_http_stream_reset_reason::LocalReset,
      );
      abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
    }
    fn on_http_stream_reset(
      &self,
      _envoy_filter: &mut MockEnvoyHttpFilter,
      _stream_handle: u64,
      _reset_reason: abi::envoy_dynamic_module_type_http_stream_reset_reason,
    ) {
      panic!("intentional panic in on_http_stream_reset");
    }
  }

  let wrapper = CatchUnwind::new(NestedPanicFilter);
  WRAPPER_PTR.with(|p| p.set(&wrapper as *const CatchUnwind<NestedPanicFilter> as *const _));
  let mut envoy_filter = MockEnvoyHttpFilter::default();
  envoy_filter.expect_new_scheduler().times(1).returning(|| {
    let mut scheduler = MockEnvoyHttpFilterScheduler::new();
    scheduler.expect_commit().times(1).return_const(());
    Box::new(scheduler)
  });
  envoy_filter
    .expect_send_response()
    .withf(|status, _, _, _| *status == 500)
    .times(1)
    .return_const(());
  assert_eq!(
    HttpFilter::on_request_headers(&wrapper, &mut envoy_filter, false),
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  );
  envoy_filter.checkpoint();

  // The status hook failed the stream closed, so the scheduled event resets nothing more.
  HttpFilter::on_scheduled(&wrapper, &mut envoy_filter, 0);
  envoy_filter.checkpoint();
}

// A panic in `on_scheduled` resets the stream there, so a reset that a nested hook of that call
// scheduled before the panic does not reset the stream a second time from the next event.
#[test]
fn test_catch_unwind_http_scheduled_panic_takes_over_the_scheduled_reset() {
  thread_local! {
    static WRAPPER_PTR: std::cell::Cell<*const std::ffi::c_void> =
      const { std::cell::Cell::new(std::ptr::null()) };
  }
  struct NestedPanicFilter;
  impl HttpFilter<MockEnvoyHttpFilter> for NestedPanicFilter {
    fn on_scheduled(&self, envoy_filter: &mut MockEnvoyHttpFilter, _event_id: u64) {
      let wrapper =
        unsafe { &*(WRAPPER_PTR.with(|p| p.get()) as *const CatchUnwind<NestedPanicFilter>) };
      HttpFilter::on_downstream_above_write_buffer_high_watermark(wrapper, envoy_filter);
      panic!("intentional panic in on_scheduled");
    }
    fn on_downstream_above_write_buffer_high_watermark(
      &self,
      _envoy_filter: &mut MockEnvoyHttpFilter,
    ) {
      panic!("intentional panic in on_downstream_above_write_buffer_high_watermark");
    }
  }

  let wrapper = CatchUnwind::new(NestedPanicFilter);
  WRAPPER_PTR.with(|p| p.set(&wrapper as *const CatchUnwind<NestedPanicFilter> as *const _));
  let mut envoy_filter = MockEnvoyHttpFilter::default();
  envoy_filter.expect_new_scheduler().times(1).returning(|| {
    let mut scheduler = MockEnvoyHttpFilterScheduler::new();
    scheduler.expect_commit().times(1).return_const(());
    Box::new(scheduler)
  });
  envoy_filter.expect_reset_stream().times(1).return_const(());
  HttpFilter::on_scheduled(&wrapper, &mut envoy_filter, 1);
  envoy_filter.checkpoint();

  // The event the nested hook scheduled resets nothing more.
  HttpFilter::on_scheduled(&wrapper, &mut envoy_filter, 0);
  envoy_filter.checkpoint();
}

// A status hook that panics after a nested hook scheduled a reset fails the stream closed itself,
// so the next event does not reset the stream a second time, which could cut off the 500 response.
#[test]
fn test_catch_unwind_http_status_hook_panic_takes_over_the_scheduled_reset() {
  thread_local! {
    static WRAPPER_PTR: std::cell::Cell<*const std::ffi::c_void> =
      const { std::cell::Cell::new(std::ptr::null()) };
  }
  struct NestedPanicFilter;
  impl HttpFilter<MockEnvoyHttpFilter> for NestedPanicFilter {
    fn on_request_headers(
      &self,
      envoy_filter: &mut MockEnvoyHttpFilter,
      _end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
      let wrapper =
        unsafe { &*(WRAPPER_PTR.with(|p| p.get()) as *const CatchUnwind<NestedPanicFilter>) };
      HttpFilter::on_http_stream_complete(wrapper, envoy_filter, 1);
      panic!("intentional panic in on_request_headers");
    }
    fn on_http_stream_complete(
      &self,
      _envoy_filter: &mut MockEnvoyHttpFilter,
      _stream_handle: u64,
    ) {
      panic!("intentional panic in on_http_stream_complete");
    }
  }

  let wrapper = CatchUnwind::new(NestedPanicFilter);
  WRAPPER_PTR.with(|p| p.set(&wrapper as *const CatchUnwind<NestedPanicFilter> as *const _));
  let mut envoy_filter = MockEnvoyHttpFilter::default();
  envoy_filter.expect_new_scheduler().times(1).returning(|| {
    let mut scheduler = MockEnvoyHttpFilterScheduler::new();
    scheduler.expect_commit().times(1).return_const(());
    Box::new(scheduler)
  });
  envoy_filter
    .expect_send_response()
    .withf(|status, _, _, _| *status == 500)
    .times(1)
    .return_const(());
  assert_eq!(
    HttpFilter::on_request_headers(&wrapper, &mut envoy_filter, false),
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  );
  envoy_filter.checkpoint();

  // The status hook failed the stream closed, so the scheduled event resets nothing more.
  HttpFilter::on_scheduled(&wrapper, &mut envoy_filter, 0);
  envoy_filter.checkpoint();
}

// A nested hook whose panic schedules no reset, such as `on_local_reply`, leaves the stream to the
// status hook that ran it, which still returns the filter's own status, as it did before.
#[test]
fn test_catch_unwind_http_status_hook_keeps_its_status_after_a_logged_nested_panic() {
  thread_local! {
    static WRAPPER_PTR: std::cell::Cell<*const std::ffi::c_void> =
      const { std::cell::Cell::new(std::ptr::null()) };
  }
  struct NestedPanicFilter;
  impl HttpFilter<MockEnvoyHttpFilter> for NestedPanicFilter {
    fn on_response_headers(
      &self,
      envoy_filter: &mut MockEnvoyHttpFilter,
      _end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
      let wrapper =
        unsafe { &*(WRAPPER_PTR.with(|p| p.get()) as *const CatchUnwind<NestedPanicFilter>) };
      HttpFilter::on_local_reply(wrapper, envoy_filter, 403, EnvoyBuffer::default(), false);
      abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
    }
    fn on_local_reply(
      &self,
      _envoy_filter: &mut MockEnvoyHttpFilter,
      _response_code: u32,
      _details: EnvoyBuffer,
      _reset_imminent: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_local_reply_status {
      panic!("intentional panic in on_local_reply");
    }
  }

  let wrapper = CatchUnwind::new(NestedPanicFilter);
  WRAPPER_PTR.with(|p| p.set(&wrapper as *const CatchUnwind<NestedPanicFilter> as *const _));
  // The mock expects no reset and no response.
  let mut envoy_filter = MockEnvoyHttpFilter::default();
  assert_eq!(
    HttpFilter::on_response_headers(&wrapper, &mut envoy_filter, false),
    abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  );
  envoy_filter.checkpoint();
}

// A status hook whose call runs a nested callout stream hook that panics and resets the stream at
// once fails closed too, rather than returning `Continue` for a stream it already reset.
#[test]
fn test_catch_unwind_http_status_hook_fails_closed_after_a_nested_reset() {
  thread_local! {
    static WRAPPER_PTR: std::cell::Cell<*const std::ffi::c_void> =
      const { std::cell::Cell::new(std::ptr::null()) };
  }
  struct NestedPanicFilter;
  impl HttpFilter<MockEnvoyHttpFilter> for NestedPanicFilter {
    fn on_request_headers(
      &self,
      envoy_filter: &mut MockEnvoyHttpFilter,
      _end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
      let wrapper =
        unsafe { &*(WRAPPER_PTR.with(|p| p.get()) as *const CatchUnwind<NestedPanicFilter>) };
      HttpFilter::on_http_stream_data(wrapper, envoy_filter, 1, &[], false);
      abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
    }
    fn on_http_stream_data(
      &self,
      _envoy_filter: &mut MockEnvoyHttpFilter,
      _stream_handle: u64,
      _data: &[EnvoyBuffer],
      _end_stream: bool,
    ) {
      panic!("intentional panic in on_http_stream_data");
    }
  }

  let wrapper = CatchUnwind::new(NestedPanicFilter);
  WRAPPER_PTR.with(|p| p.set(&wrapper as *const CatchUnwind<NestedPanicFilter> as *const _));
  let mut envoy_filter = MockEnvoyHttpFilter::default();
  envoy_filter.expect_reset_stream().times(1).return_const(());
  envoy_filter
    .expect_send_response()
    .withf(|status, _, _, _| *status == 500)
    .times(1)
    .return_const(());
  assert_eq!(
    HttpFilter::on_request_headers(&wrapper, &mut envoy_filter, false),
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  );
  envoy_filter.checkpoint();
}

// An asynchronous hook that resets the stream at once after its panic takes over a reset that a
// nested hook of the same call scheduled, so the next event does not reset the stream again.
#[test]
fn test_catch_unwind_http_callout_done_panic_takes_over_the_scheduled_reset() {
  thread_local! {
    static WRAPPER_PTR: std::cell::Cell<*const std::ffi::c_void> =
      const { std::cell::Cell::new(std::ptr::null()) };
  }
  struct NestedPanicFilter;
  impl HttpFilter<MockEnvoyHttpFilter> for NestedPanicFilter {
    fn on_http_callout_done(
      &self,
      envoy_filter: &mut MockEnvoyHttpFilter,
      _callout_id: u64,
      _result: abi::envoy_dynamic_module_type_http_callout_result,
      _response_headers: Option<&[(EnvoyBuffer, EnvoyBuffer)]>,
      _response_body: Option<&[EnvoyBuffer]>,
    ) {
      let wrapper =
        unsafe { &*(WRAPPER_PTR.with(|p| p.get()) as *const CatchUnwind<NestedPanicFilter>) };
      HttpFilter::on_downstream_below_write_buffer_low_watermark(wrapper, envoy_filter);
      panic!("intentional panic in on_http_callout_done");
    }
    fn on_downstream_below_write_buffer_low_watermark(
      &self,
      _envoy_filter: &mut MockEnvoyHttpFilter,
    ) {
      panic!("intentional panic in on_downstream_below_write_buffer_low_watermark");
    }
  }

  let wrapper = CatchUnwind::new(NestedPanicFilter);
  WRAPPER_PTR.with(|p| p.set(&wrapper as *const CatchUnwind<NestedPanicFilter> as *const _));
  let mut envoy_filter = MockEnvoyHttpFilter::default();
  envoy_filter.expect_new_scheduler().times(1).returning(|| {
    let mut scheduler = MockEnvoyHttpFilterScheduler::new();
    scheduler.expect_commit().times(1).return_const(());
    Box::new(scheduler)
  });
  envoy_filter.expect_reset_stream().times(1).return_const(());
  HttpFilter::on_http_callout_done(
    &wrapper,
    &mut envoy_filter,
    1,
    abi::envoy_dynamic_module_type_http_callout_result::Success,
    None,
    None,
  );
  envoy_filter.checkpoint();

  // The event the nested hook scheduled resets nothing more.
  HttpFilter::on_scheduled(&wrapper, &mut envoy_filter, 0);
  envoy_filter.checkpoint();
}

// A status hook on a wrapper that a panic poisoned fails the stream closed, and drops the reset
// that the panic scheduled, so the next event does not reset the stream a second time.
#[test]
fn test_catch_unwind_http_status_hook_on_a_poisoned_wrapper_takes_over_the_scheduled_reset() {
  struct PanicFilter;
  impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for PanicFilter {
    fn on_downstream_above_write_buffer_high_watermark(&self, _envoy_filter: &mut EHF) {
      panic!("intentional panic in on_downstream_above_write_buffer_high_watermark");
    }
  }

  let wrapper = CatchUnwind::new(PanicFilter);
  let mut envoy_filter = MockEnvoyHttpFilter::default();
  envoy_filter.expect_new_scheduler().times(1).returning(|| {
    let mut scheduler = MockEnvoyHttpFilterScheduler::new();
    scheduler.expect_commit().times(1).return_const(());
    Box::new(scheduler)
  });
  HttpFilter::on_downstream_above_write_buffer_high_watermark(&wrapper, &mut envoy_filter);
  envoy_filter.checkpoint();

  envoy_filter.expect_reset_stream().times(1).return_const(());
  HttpFilter::on_response_body(&wrapper, &mut envoy_filter, false);
  envoy_filter.checkpoint();

  // The status hook failed the stream closed, so the scheduled event resets nothing more.
  HttpFilter::on_scheduled(&wrapper, &mut envoy_filter, 0);
  envoy_filter.checkpoint();
}

// Regression test for CatchUnwind re-entrancy. Envoy can synchronously re-enter the same wrapper
// while an outer callback is still on the stack (e.g. a callback that completes a response with
// end-of-stream). Here on_scheduled re-derives `&mut CatchUnwind` from the raw wrapper pointer (as
// every FFI entry point does) and calls a status-returning callback. The take()-based poisoning
// misread this as a poisoned filter and panicked/failed closed; borrowing in place lets the
// re-entrant callback run.
#[test]
fn test_catch_unwind_http_reentrant_status_callback_is_not_poisoned() {
  thread_local! {
    static WRAPPER_PTR: std::cell::Cell<*mut std::ffi::c_void> =
      const { std::cell::Cell::new(std::ptr::null_mut()) };
    static RESPONSE_HEADERS_RAN: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
  }
  struct ReentrantFilter;
  impl HttpFilter<http::EnvoyHttpFilterImpl> for ReentrantFilter {
    fn on_scheduled(&self, envoy_filter: &mut http::EnvoyHttpFilterImpl, _event_id: u64) {
      let ptr = WRAPPER_PTR.with(|p| p.get()) as *const CatchUnwind<ReentrantFilter>;
      // Re-enter the same wrapper while this on_scheduled is on the stack; with `&self` hooks the
      // two shared borrows coexist soundly.
      let wrapper = unsafe { &*ptr };
      HttpFilter::on_response_headers(wrapper, envoy_filter, false);
    }
    fn on_response_headers(
      &self,
      _envoy_filter: &mut http::EnvoyHttpFilterImpl,
      _end_of_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
      RESPONSE_HEADERS_RAN.with(|c| c.set(true));
      abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
    }
  }

  RESET_STREAM_CALLED.set(false);
  RESPONSE_HEADERS_RAN.with(|c| c.set(false));

  let mut wrapper = CatchUnwind::new(ReentrantFilter);
  WRAPPER_PTR
    .with(|p| p.set(&mut wrapper as *mut CatchUnwind<ReentrantFilter> as *mut std::ffi::c_void));

  HttpFilter::on_scheduled(
    &mut wrapper,
    &mut http::EnvoyHttpFilterImpl::new(std::ptr::null_mut()),
    1,
  );

  // The re-entrant status-returning callback ran instead of being misread as poisoned.
  assert!(RESPONSE_HEADERS_RAN.with(std::cell::Cell::get));
  // No false fail-closed: the legitimate re-entrancy did not trip the panic guard.
  assert!(!RESET_STREAM_CALLED.get());
}

// =============================================================================
// Cluster Extension FFI stubs for testing.
// =============================================================================

pub(crate) static MOCK_CLUSTER_ADD_HOSTS_CALLS: AtomicUsize = AtomicUsize::new(0);
pub(crate) static MOCK_CLUSTER_ADD_HOSTS_WITH_HOSTNAMES_CALLS: std::sync::Mutex<
  Vec<(u32, Vec<Vec<u8>>)>,
> = std::sync::Mutex::new(Vec::new());

fn copy_module_buffers(
  buffers: *const abi::envoy_dynamic_module_type_module_buffer,
  count: usize,
) -> Vec<Vec<u8>> {
  if count == 0 {
    return Vec::new();
  }
  unsafe { std::slice::from_raw_parts(buffers, count) }
    .iter()
    .map(|buffer| {
      if buffer.length == 0 {
        Vec::new()
      } else {
        unsafe { std::slice::from_raw_parts(buffer.ptr as *const u8, buffer.length) }.to_vec()
      }
    })
    .collect()
}

fn write_mock_cluster_host_ptrs(
  result_host_ptrs: *mut abi::envoy_dynamic_module_type_cluster_host_envoy_ptr,
  count: usize,
) {
  for index in 0 .. count {
    unsafe {
      result_host_ptrs
        .add(index)
        .write((index + 1) as *mut std::ffi::c_void);
    }
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_add_hosts(
  _cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
  _priority: u32,
  _addresses: *const abi::envoy_dynamic_module_type_module_buffer,
  _weights: *const u32,
  _regions: *const abi::envoy_dynamic_module_type_module_buffer,
  _zones: *const abi::envoy_dynamic_module_type_module_buffer,
  _sub_zones: *const abi::envoy_dynamic_module_type_module_buffer,
  _metadata_pairs: *const abi::envoy_dynamic_module_type_module_buffer,
  _metadata_pairs_per_host: usize,
  _count: usize,
  _result_host_ptrs: *mut abi::envoy_dynamic_module_type_cluster_host_envoy_ptr,
) -> bool {
  MOCK_CLUSTER_ADD_HOSTS_CALLS.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
  write_mock_cluster_host_ptrs(_result_host_ptrs, _count);
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_add_hosts_with_hostnames(
  _cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
  priority: u32,
  _addresses: *const abi::envoy_dynamic_module_type_module_buffer,
  hostnames: *const abi::envoy_dynamic_module_type_module_buffer,
  _weights: *const u32,
  _regions: *const abi::envoy_dynamic_module_type_module_buffer,
  _zones: *const abi::envoy_dynamic_module_type_module_buffer,
  _sub_zones: *const abi::envoy_dynamic_module_type_module_buffer,
  _metadata_pairs: *const abi::envoy_dynamic_module_type_module_buffer,
  _metadata_pairs_per_host: usize,
  count: usize,
  result_host_ptrs: *mut abi::envoy_dynamic_module_type_cluster_host_envoy_ptr,
) -> bool {
  MOCK_CLUSTER_ADD_HOSTS_WITH_HOSTNAMES_CALLS
    .lock()
    .unwrap()
    .push((priority, copy_module_buffers(hostnames, count)));
  write_mock_cluster_host_ptrs(result_host_ptrs, count);
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_remove_hosts(
  _cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
  _host_envoy_ptrs: *const abi::envoy_dynamic_module_type_cluster_host_envoy_ptr,
  _count: usize,
) -> usize {
  0
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_pre_init_complete(
  _cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_use_persistent_host_map(
  _cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_config_use_persistent_host_partitions(
  cluster_config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_config_envoy_ptr,
) -> bool {
  !cluster_config_envoy_ptr.is_null()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_update_host_health(
  _cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
  _host_envoy_ptr: abi::envoy_dynamic_module_type_cluster_host_envoy_ptr,
  _health_status: abi::envoy_dynamic_module_type_host_health,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_find_host_by_address(
  _cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
  _address: abi::envoy_dynamic_module_type_module_buffer,
) -> abi::envoy_dynamic_module_type_cluster_host_envoy_ptr {
  std::ptr::null_mut()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_find_host_by_address(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _address: abi::envoy_dynamic_module_type_module_buffer,
) -> abi::envoy_dynamic_module_type_cluster_host_envoy_ptr {
  std::ptr::null_mut()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_host(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _index: usize,
) -> abi::envoy_dynamic_module_type_cluster_host_envoy_ptr {
  std::ptr::null_mut()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_member_update_host_address(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _index: usize,
  _is_added: bool,
  _result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_member_update_host(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _index: usize,
  _is_added: bool,
) -> abi::envoy_dynamic_module_type_cluster_host_envoy_ptr {
  std::ptr::null_mut()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_member_update_host_packed_address(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _index: usize,
  _is_added: bool,
  _result: *mut abi::envoy_dynamic_module_type_packed_address,
) -> bool {
  false
}

/// Reports two health-changed hosts for a null load balancer and an unknown count otherwise, so the
/// real wrapper's `Some` and `None` arms are both reachable.
#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host_count(
  lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  result: *mut usize,
) -> bool {
  if !lb_envoy_ptr.is_null() {
    return false;
  }
  unsafe {
    *result = 2;
  }
  true
}

/// Index 0 is a degraded host at priority 1, index 1 a healthy host at priority 0, and any other
/// index is out of bounds.
#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_member_update_health_changed_host(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  index: usize,
  priority: *mut u32,
  health: *mut abi::envoy_dynamic_module_type_host_health,
) -> abi::envoy_dynamic_module_type_cluster_host_envoy_ptr {
  let (host, host_priority, host_health) = match index {
    0 => (
      0xAB,
      1,
      abi::envoy_dynamic_module_type_host_health::Degraded,
    ),
    1 => (0xCD, 0, abi::envoy_dynamic_module_type_host_health::Healthy),
    _ => return std::ptr::null_mut(),
  };
  unsafe {
    *priority = host_priority;
    *health = host_health;
  }
  host as abi::envoy_dynamic_module_type_cluster_host_envoy_ptr
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_async_host_selection_complete(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  _host: abi::envoy_dynamic_module_type_cluster_host_envoy_ptr,
  _details: *const std::ffi::c_char,
  _details_length: usize,
) {
}

/// Records what the resolve-and-record wrappers did so a test can assert them. Resolution reports
/// `MetricNotFound` for id 0 so the failure arm is reachable, and otherwise hands back a handle
/// derived from the id.
pub(crate) static MOCK_CLUSTER_METRIC_OPS: std::sync::Mutex<Vec<(String, usize, u64)>> =
  std::sync::Mutex::new(Vec::new());

fn record_cluster_metric_op(op: &str, handle: *mut std::ffi::c_void, value: u64) {
  MOCK_CLUSTER_METRIC_OPS
    .lock()
    .unwrap()
    .push((op.to_owned(), handle as usize, value));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_config_resolve_counter_vec(
  _config: abi::envoy_dynamic_module_type_cluster_config_envoy_ptr,
  id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  counter_ptr: *mut abi::envoy_dynamic_module_type_cluster_metric_counter_envoy_ptr,
) -> abi::envoy_dynamic_module_type_metrics_result {
  if id == 0 {
    return abi::envoy_dynamic_module_type_metrics_result::MetricNotFound;
  }
  unsafe { *counter_ptr = (0x1000 + id) as _ };
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_config_resolve_gauge_vec(
  _config: abi::envoy_dynamic_module_type_cluster_config_envoy_ptr,
  id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  gauge_ptr: *mut abi::envoy_dynamic_module_type_cluster_metric_gauge_envoy_ptr,
) -> abi::envoy_dynamic_module_type_metrics_result {
  if id == 0 {
    return abi::envoy_dynamic_module_type_metrics_result::MetricNotFound;
  }
  unsafe { *gauge_ptr = (0x2000 + id) as _ };
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_config_resolve_histogram_vec(
  _config: abi::envoy_dynamic_module_type_cluster_config_envoy_ptr,
  id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  histogram_ptr: *mut abi::envoy_dynamic_module_type_cluster_metric_histogram_envoy_ptr,
) -> abi::envoy_dynamic_module_type_metrics_result {
  if id == 0 {
    return abi::envoy_dynamic_module_type_metrics_result::MetricNotFound;
  }
  unsafe { *histogram_ptr = (0x3000 + id) as _ };
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_metric_counter_add(
  counter: abi::envoy_dynamic_module_type_cluster_metric_counter_envoy_ptr,
  value: u64,
) {
  record_cluster_metric_op("counter_add", counter, value);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_metric_gauge_set(
  gauge: abi::envoy_dynamic_module_type_cluster_metric_gauge_envoy_ptr,
  value: u64,
) {
  record_cluster_metric_op("gauge_set", gauge, value);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_metric_gauge_add(
  gauge: abi::envoy_dynamic_module_type_cluster_metric_gauge_envoy_ptr,
  value: u64,
) {
  record_cluster_metric_op("gauge_add", gauge, value);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_metric_gauge_sub(
  gauge: abi::envoy_dynamic_module_type_cluster_metric_gauge_envoy_ptr,
  value: u64,
) {
  record_cluster_metric_op("gauge_sub", gauge, value);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_metric_histogram_record(
  histogram: abi::envoy_dynamic_module_type_cluster_metric_histogram_envoy_ptr,
  value: u64,
) {
  record_cluster_metric_op("histogram_record", histogram, value);
}

// Records the batched entries so a test can assert the wrapper flattened them in order.
pub(crate) static MOCK_CLUSTER_LB_CONTEXT_METADATA_BATCH: std::sync::Mutex<Vec<(String, String)>> =
  std::sync::Mutex::new(Vec::new());

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_string_batch(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  _ns: abi::envoy_dynamic_module_type_module_buffer,
  entries: *const abi::envoy_dynamic_module_type_module_key_value_pair,
  entries_size: usize,
) -> bool {
  let mut recorded = MOCK_CLUSTER_LB_CONTEXT_METADATA_BATCH.lock().unwrap();
  recorded.clear();
  for i in 0 .. entries_size {
    let entry = unsafe { &*entries.add(i) };
    let key = unsafe { std::slice::from_raw_parts(entry.key_ptr as *const u8, entry.key_length) };
    let value =
      unsafe { std::slice::from_raw_parts(entry.value_ptr as *const u8, entry.value_length) };
    recorded.push((
      String::from_utf8_lossy(key).into_owned(),
      String::from_utf8_lossy(value).into_owned(),
    ));
  }
  true
}

// Records the setter, context, namespace and buffer of each serialized metadata call so a test can
// assert the wrappers forward them unchanged.
pub(crate) static MOCK_CLUSTER_LB_CONTEXT_SERIALIZED_METADATA: std::sync::Mutex<
  Vec<(&'static str, usize, String, Vec<u8>)>,
> = std::sync::Mutex::new(Vec::new());

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_metadata_struct(
  context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  ns: abi::envoy_dynamic_module_type_module_buffer,
  serialized_struct: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  MOCK_CLUSTER_LB_CONTEXT_SERIALIZED_METADATA
    .lock()
    .unwrap()
    .push((
      "struct",
      context_envoy_ptr as usize,
      unsafe { stub_specifier_string(ns) },
      unsafe { stub_specifier_bytes(serialized_struct) },
    ));
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_context_set_dynamic_typed_metadata(
  context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  ns: abi::envoy_dynamic_module_type_module_buffer,
  serialized_any: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  MOCK_CLUSTER_LB_CONTEXT_SERIALIZED_METADATA
    .lock()
    .unwrap()
    .push((
      "typed",
      context_envoy_ptr as usize,
      unsafe { stub_specifier_string(ns) },
      unsafe { stub_specifier_bytes(serialized_any) },
    ));
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_healthy_host_count(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
) -> usize {
  0
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_healthy_host(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _index: usize,
) -> abi::envoy_dynamic_module_type_cluster_host_envoy_ptr {
  std::ptr::null_mut()
}

/// Maps each priority to a scenario so the SDK wrapper's size-then-fill handshake is exercised end
/// to end.
#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_healthy_hosts(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  priority: u32,
  hosts_out: *mut abi::envoy_dynamic_module_type_cluster_host_envoy_ptr,
  hosts_capacity: usize,
  hosts_size_out: *mut usize,
) -> bool {
  const HOSTS: [usize; 2] = [0xAB, 0xCD];
  match priority {
    // Two healthy hosts, filled once the buffer is large enough.
    0 => {
      unsafe { *hosts_size_out = HOSTS.len() };
      if hosts_capacity < HOSTS.len() {
        return false;
      }
      for (i, addr) in HOSTS.iter().enumerate() {
        unsafe {
          *hosts_out.add(i) = *addr as abi::envoy_dynamic_module_type_cluster_host_envoy_ptr
        };
      }
      true
    },
    // Existing but empty partition. A zero buffer already holds it.
    1 => {
      unsafe { *hosts_size_out = 0 };
      true
    },
    // A partition that never fits, so the fill call keeps failing.
    2 => {
      unsafe { *hosts_size_out = HOSTS.len() };
      false
    },
    // No such priority level.
    _ => {
      unsafe { *hosts_size_out = 0 };
      false
    },
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_cluster_name(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_hosts_count(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
) -> usize {
  0
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_degraded_hosts_count(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
) -> usize {
  0
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_priority_set_size(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
) -> usize {
  0
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_healthy_host_address(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _index: usize,
  _result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_healthy_host_weight(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _index: usize,
) -> u32 {
  0
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_host_health(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _index: usize,
) -> abi::envoy_dynamic_module_type_host_health {
  abi::envoy_dynamic_module_type_host_health::Unhealthy
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_host_health_by_address(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _address: abi::envoy_dynamic_module_type_module_buffer,
  _result: *mut abi::envoy_dynamic_module_type_host_health,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_host_address(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _index: usize,
  _result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_host_weight(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _index: usize,
) -> u32 {
  0
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_host_stat(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _index: usize,
  _stat: abi::envoy_dynamic_module_type_host_stat,
) -> u64 {
  0
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_host_locality(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _index: usize,
  _region: *mut abi::envoy_dynamic_module_type_envoy_buffer,
  _zone: *mut abi::envoy_dynamic_module_type_envoy_buffer,
  _sub_zone: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_set_host_data(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _index: usize,
  _data: usize,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_host_data(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _index: usize,
  _data: *mut usize,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_host_metadata_string(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _index: usize,
  _filter_name: abi::envoy_dynamic_module_type_module_buffer,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  _result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_host_metadata_number(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _index: usize,
  _filter_name: abi::envoy_dynamic_module_type_module_buffer,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  _result: *mut f64,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_host_metadata_bool(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _index: usize,
  _filter_name: abi::envoy_dynamic_module_type_module_buffer,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  _result: *mut bool,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_locality_count(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
) -> usize {
  0
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_locality_host_count(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _locality_index: usize,
) -> usize {
  0
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_locality_host_address(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _locality_index: usize,
  _host_index: usize,
  _result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_get_locality_weight(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _priority: u32,
  _locality_index: usize,
) -> u32 {
  0
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_scheduler_new(
  _cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
) -> abi::envoy_dynamic_module_type_cluster_scheduler_module_ptr {
  std::ptr::null_mut()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_scheduler_delete(
  _scheduler_module_ptr: abi::envoy_dynamic_module_type_cluster_scheduler_module_ptr,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_scheduler_commit(
  _scheduler_module_ptr: abi::envoy_dynamic_module_type_cluster_scheduler_module_ptr,
  _event_id: u64,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_run_on_all_workers(
  _cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
  _event_id: u64,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_worker_slot_set(
  _cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
  _data_module_ptr: abi::envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr,
) {
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_worker_slot_get(
  _cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
) -> abi::envoy_dynamic_module_type_cluster_worker_slot_data_module_ptr {
  std::ptr::null_mut()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_get_name(
  _cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) {
  const NAME: &str = "test_cluster";
  unsafe {
    (*result).ptr = NAME.as_ptr() as *const _;
    (*result).length = NAME.len();
  }
}

// Cluster config metrics FFI stubs for testing.

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_config_define_counter(
  _cluster_config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_config_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_names_length: usize,
  _counter_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_config_increment_counter(
  _cluster_config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_config_define_gauge(
  _cluster_config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_config_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_names_length: usize,
  _gauge_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_config_set_gauge(
  _cluster_config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_config_increment_gauge(
  _cluster_config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_config_decrement_gauge(
  _cluster_config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_config_define_histogram(
  _cluster_config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_config_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_names_length: usize,
  _histogram_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_config_record_histogram_value(
  _cluster_config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

// Cluster specifier config metrics FFI stubs for testing.

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_config_define_counter(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_config_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_names_length: usize,
  counter_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  unsafe {
    *counter_id_ptr = 1;
  }
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_config_increment_counter(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_config_define_gauge(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_config_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_names_length: usize,
  gauge_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  unsafe {
    *gauge_id_ptr = 1;
  }
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_config_set_gauge(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_config_increment_gauge(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_config_decrement_gauge(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_config_define_histogram(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_config_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_names_length: usize,
  histogram_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  unsafe {
    *histogram_id_ptr = 1;
  }
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_config_record_histogram_value(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_context_compute_hash_key(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  _hash_out: *mut u64,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers_size(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
) -> usize {
  0
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_context_get_downstream_headers(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  _result_headers: *mut abi::envoy_dynamic_module_type_envoy_http_header,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_context_get_downstream_header(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  _result_buffer: *mut abi::envoy_dynamic_module_type_envoy_buffer,
  _index: usize,
  _optional_size: *mut usize,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_context_get_host_selection_retry_count(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
) -> u32 {
  0
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_context_should_select_another_host(
  _lb_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_envoy_ptr,
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  _priority: u32,
  _index: usize,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_context_get_override_host(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  _address: *mut abi::envoy_dynamic_module_type_envoy_buffer,
  _strict: *mut bool,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_context_get_downstream_connection_sni(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  _result_buffer: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_bytes(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  _result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_context_get_filter_state_typed(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  _result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_bytes(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  _value: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_context_set_filter_state_typed(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  _value: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  false
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_lb_context_get_host_stat(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_lb_context_envoy_ptr,
  _host_envoy_ptr: abi::envoy_dynamic_module_type_cluster_host_envoy_ptr,
  _stat: abi::envoy_dynamic_module_type_host_stat,
) -> u64 {
  0
}

// Stubs the EnvoyLbConfig metric vtable. These tests do not call metrics.
#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_lb_config_define_counter(
  _lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_names_length: usize,
  _counter_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_lb_config_increment_counter(
  _lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_lb_config_define_gauge(
  _lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_names_length: usize,
  _gauge_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_lb_config_set_gauge(
  _lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_lb_config_increment_gauge(
  _lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_lb_config_decrement_gauge(
  _lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_lb_config_define_histogram(
  _lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_names_length: usize,
  _histogram_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_lb_config_record_histogram_value(
  _lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

thread_local! {
  static LB_CALLOUT_CLUSTER: std::cell::RefCell<String> =
    const { std::cell::RefCell::new(String::new()) };
  static LB_CALLOUT_HEADERS: std::cell::RefCell<Vec<(String, Vec<u8>)>> =
    const { std::cell::RefCell::new(Vec::new()) };
  static LB_CALLOUT_BODY: std::cell::Cell<usize> = const { std::cell::Cell::new(0) };
  static LB_CALLOUT_BODY_BYTES: std::cell::RefCell<Vec<u8>> =
    const { std::cell::RefCell::new(Vec::new()) };
  static LB_CALLOUT_TIMEOUT: std::cell::Cell<u64> = const { std::cell::Cell::new(0) };
  static LB_TIMER_MS: std::cell::Cell<Option<u64>> = const { std::cell::Cell::new(None) };
  static LB_TIMER_DISABLED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
  static LB_SCHEDULED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
  static LB_SCHEDULE_MODE: std::cell::Cell<
    Option<abi::envoy_dynamic_module_type_lb_config_init_mode>,
  > = const { std::cell::Cell::new(None) };
  static LB_SCHEDULE_RESULT: std::cell::Cell<bool> = const { std::cell::Cell::new(true) };
  static LB_SIGNAL_INIT_COMPLETE: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
  static LB_SIGNAL_INIT_COMPLETE_RESULT: std::cell::Cell<bool> =
    const { std::cell::Cell::new(true) };
  static LB_LAST_CONFIG_PTR: std::cell::Cell<usize> = const { std::cell::Cell::new(0) };
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_lb_config_http_callout(
  _lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
  callout_id_out: *mut u64,
  cluster_name: abi::envoy_dynamic_module_type_module_buffer,
  headers: *mut abi::envoy_dynamic_module_type_module_http_header,
  headers_size: usize,
  body: abi::envoy_dynamic_module_type_module_buffer,
  timeout_milliseconds: u64,
) -> abi::envoy_dynamic_module_type_http_callout_init_result {
  let cluster = unsafe {
    std::str::from_utf8(std::slice::from_raw_parts(
      cluster_name.ptr as *const u8,
      cluster_name.length,
    ))
    .unwrap()
    .to_string()
  };
  LB_CALLOUT_CLUSTER.with(|recorded| *recorded.borrow_mut() = cluster);
  let mut recorded_headers = Vec::new();
  if !headers.is_null() && headers_size > 0 {
    let header_slice = unsafe { std::slice::from_raw_parts(headers, headers_size) };
    for h in header_slice {
      let key = unsafe {
        std::str::from_utf8(std::slice::from_raw_parts(
          h.key_ptr as *const u8,
          h.key_length,
        ))
        .unwrap()
        .to_string()
      };
      let value =
        unsafe { std::slice::from_raw_parts(h.value_ptr as *const u8, h.value_length).to_vec() };
      recorded_headers.push((key, value));
    }
  }
  LB_CALLOUT_HEADERS.with(|recorded| *recorded.borrow_mut() = recorded_headers);
  LB_CALLOUT_BODY.with(|recorded| recorded.set(body.length));
  let body_bytes = if !body.ptr.is_null() && body.length > 0 {
    unsafe { std::slice::from_raw_parts(body.ptr as *const u8, body.length).to_vec() }
  } else {
    Vec::new()
  };
  LB_CALLOUT_BODY_BYTES.with(|recorded| *recorded.borrow_mut() = body_bytes);
  LB_CALLOUT_TIMEOUT.with(|recorded| recorded.set(timeout_milliseconds));
  unsafe {
    *callout_id_out = 7;
  }
  abi::envoy_dynamic_module_type_http_callout_init_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_lb_config_timer_enable(
  _lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
  interval_milliseconds: u64,
) {
  LB_TIMER_MS.with(|recorded| recorded.set(Some(interval_milliseconds)));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_lb_config_timer_disable(
  lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
) {
  LB_LAST_CONFIG_PTR.with(|recorded| recorded.set(lb_config_envoy_ptr as usize));
  LB_TIMER_DISABLED.with(|recorded| recorded.set(true));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_lb_config_schedule_on_server_initialized(
  lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
  mode: abi::envoy_dynamic_module_type_lb_config_init_mode,
) -> bool {
  LB_LAST_CONFIG_PTR.with(|recorded| recorded.set(lb_config_envoy_ptr as usize));
  LB_SCHEDULED.with(|recorded| recorded.set(true));
  LB_SCHEDULE_MODE.with(|recorded| recorded.set(Some(mode)));
  LB_SCHEDULE_RESULT.with(|recorded| recorded.get())
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_lb_config_signal_init_complete(
  lb_config_envoy_ptr: abi::envoy_dynamic_module_type_lb_config_envoy_ptr,
) -> bool {
  LB_LAST_CONFIG_PTR.with(|recorded| recorded.set(lb_config_envoy_ptr as usize));
  LB_SIGNAL_INIT_COMPLETE.with(|recorded| recorded.set(true));
  LB_SIGNAL_INIT_COMPLETE_RESULT.with(|recorded| recorded.get())
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_http_callout(
  _cluster_envoy_ptr: abi::envoy_dynamic_module_type_cluster_envoy_ptr,
  _callout_id_out: *mut u64,
  _cluster_name: abi::envoy_dynamic_module_type_module_buffer,
  _headers: *mut abi::envoy_dynamic_module_type_module_http_header,
  _headers_size: usize,
  _body: abi::envoy_dynamic_module_type_module_buffer,
  _timeout_milliseconds: u64,
) -> abi::envoy_dynamic_module_type_http_callout_init_result {
  abi::envoy_dynamic_module_type_http_callout_init_result::CannotCreateRequest
}

// =============================================================================
// Cluster Extension Rust SDK tests.
// =============================================================================

#[test]
fn test_cluster_get_cluster_name() {
  let mut mock_cluster = cluster::MockEnvoyCluster::new();
  mock_cluster
    .expect_get_cluster_name()
    .returning(|| EnvoyBuffer::new(b"my_cluster"));
  assert_eq!(mock_cluster.get_cluster_name(), b"my_cluster");
}

#[test]
fn test_cluster_scheduler_mock() {
  let mut mock_scheduler = cluster::MockEnvoyClusterScheduler::new();
  mock_scheduler
    .expect_commit()
    .with(mockall::predicate::eq(42u64))
    .times(1)
    .return_const(());
  mock_scheduler.commit(42);
}

#[test]
fn test_cluster_mock_envoy_cluster_new_scheduler() {
  let mut mock_cluster = cluster::MockEnvoyCluster::new();
  mock_cluster.expect_new_scheduler().times(1).returning(|| {
    let mut mock_scheduler = cluster::MockEnvoyClusterScheduler::new();
    mock_scheduler.expect_commit().return_const(());
    Box::new(mock_scheduler)
  });
  let scheduler = mock_cluster.new_scheduler();
  scheduler.commit(100);
}

// =============================================================================
// Cluster Metrics Tests
// =============================================================================

#[test]
fn test_cluster_metrics_define_counter() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock
    .expect_define_counter()
    .with(mockall::predicate::eq("test_counter"))
    .returning(|_| Ok(EnvoyCounterId(1)));
  let result = mock.define_counter("test_counter");
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyCounterId(1));
}

#[test]
fn test_cluster_metrics_define_gauge() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock
    .expect_define_gauge()
    .with(mockall::predicate::eq("test_gauge"))
    .returning(|_| Ok(EnvoyGaugeId(1)));
  let result = mock.define_gauge("test_gauge");
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyGaugeId(1));
}

#[test]
fn test_cluster_metrics_define_histogram() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock
    .expect_define_histogram()
    .with(mockall::predicate::eq("test_histogram"))
    .returning(|_| Ok(EnvoyHistogramId(1)));
  let result = mock.define_histogram("test_histogram");
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyHistogramId(1));
}

#[test]
fn test_cluster_metrics_increment_counter() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock
    .expect_increment_counter()
    .with(
      mockall::predicate::eq(EnvoyCounterId(1)),
      mockall::predicate::eq(5u64),
    )
    .returning(|_, _| Ok(()));
  assert!(mock.increment_counter(EnvoyCounterId(1), 5).is_ok());
}

#[test]
fn test_cluster_metrics_increment_counter_invalid_id() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock
    .expect_increment_counter()
    .returning(|_, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  assert!(mock.increment_counter(EnvoyCounterId(999), 1).is_err());
}

#[test]
fn test_cluster_metrics_gauge_operations() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock
    .expect_set_gauge()
    .with(
      mockall::predicate::eq(EnvoyGaugeId(1)),
      mockall::predicate::eq(42u64),
    )
    .returning(|_, _| Ok(()));
  mock
    .expect_increase_gauge()
    .with(
      mockall::predicate::eq(EnvoyGaugeId(1)),
      mockall::predicate::eq(10u64),
    )
    .returning(|_, _| Ok(()));
  mock
    .expect_decrease_gauge()
    .with(
      mockall::predicate::eq(EnvoyGaugeId(1)),
      mockall::predicate::eq(5u64),
    )
    .returning(|_, _| Ok(()));
  assert!(mock.set_gauge(EnvoyGaugeId(1), 42).is_ok());
  assert!(mock.increase_gauge(EnvoyGaugeId(1), 10).is_ok());
  assert!(mock.decrease_gauge(EnvoyGaugeId(1), 5).is_ok());
}

#[test]
fn test_cluster_metrics_gauge_invalid_id() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock
    .expect_set_gauge()
    .returning(|_, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  mock
    .expect_increase_gauge()
    .returning(|_, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  mock
    .expect_decrease_gauge()
    .returning(|_, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  assert!(mock.set_gauge(EnvoyGaugeId(999), 1).is_err());
  assert!(mock.increase_gauge(EnvoyGaugeId(999), 1).is_err());
  assert!(mock.decrease_gauge(EnvoyGaugeId(999), 1).is_err());
}

#[test]
fn test_cluster_metrics_record_histogram_value() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock
    .expect_record_histogram_value()
    .with(
      mockall::predicate::eq(EnvoyHistogramId(1)),
      mockall::predicate::eq(42u64),
    )
    .returning(|_, _| Ok(()));
  assert!(mock.record_histogram_value(EnvoyHistogramId(1), 42).is_ok());
}

#[test]
fn test_cluster_metrics_record_histogram_value_invalid_id() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock
    .expect_record_histogram_value()
    .returning(|_, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  assert!(mock
    .record_histogram_value(EnvoyHistogramId(999), 1)
    .is_err());
}

#[test]
fn test_cluster_metrics_define_all_metric_types_and_use() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock
    .expect_define_counter()
    .returning(|_| Ok(EnvoyCounterId(1)));
  mock
    .expect_define_gauge()
    .returning(|_| Ok(EnvoyGaugeId(1)));
  mock
    .expect_define_histogram()
    .returning(|_| Ok(EnvoyHistogramId(1)));
  mock.expect_increment_counter().returning(|_, _| Ok(()));
  mock.expect_set_gauge().returning(|_, _| Ok(()));
  mock
    .expect_record_histogram_value()
    .returning(|_, _| Ok(()));

  let counter_id = mock.define_counter("c").unwrap();
  let gauge_id = mock.define_gauge("g").unwrap();
  let histogram_id = mock.define_histogram("h").unwrap();
  assert!(mock.increment_counter(counter_id, 1).is_ok());
  assert!(mock.set_gauge(gauge_id, 100).is_ok());
  assert!(mock.record_histogram_value(histogram_id, 50).is_ok());
}

#[test]
fn test_cluster_metrics_define_counter_vec() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock
    .expect_define_counter_vec()
    .returning(|_, _| Ok(EnvoyCounterVecId(1)));
  let result = mock.define_counter_vec("test_counter", &["region", "zone"]);
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyCounterVecId(1));
}

#[test]
fn test_cluster_metrics_define_gauge_vec() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock
    .expect_define_gauge_vec()
    .returning(|_, _| Ok(EnvoyGaugeVecId(1)));
  let result = mock.define_gauge_vec("test_gauge", &["env"]);
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyGaugeVecId(1));
}

#[test]
fn test_cluster_metrics_define_histogram_vec() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock
    .expect_define_histogram_vec()
    .returning(|_, _| Ok(EnvoyHistogramVecId(1)));
  let result = mock.define_histogram_vec("test_histogram", &["method"]);
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyHistogramVecId(1));
}

#[test]
fn test_cluster_metrics_increment_counter_vec() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock
    .expect_increment_counter_vec()
    .returning(|_, _, _| Ok(()));
  assert!(mock
    .increment_counter_vec(EnvoyCounterVecId(1), &["us-east-1"], 1)
    .is_ok());
}

#[test]
fn test_cluster_metrics_set_gauge_vec() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock.expect_set_gauge_vec().returning(|_, _, _| Ok(()));
  assert!(mock
    .set_gauge_vec(EnvoyGaugeVecId(1), &["prod"], 42)
    .is_ok());
}

#[test]
fn test_cluster_metrics_increase_gauge_vec() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock.expect_increase_gauge_vec().returning(|_, _, _| Ok(()));
  assert!(mock
    .increase_gauge_vec(EnvoyGaugeVecId(1), &["prod"], 10)
    .is_ok());
}

#[test]
fn test_cluster_metrics_decrease_gauge_vec() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock.expect_decrease_gauge_vec().returning(|_, _, _| Ok(()));
  assert!(mock
    .decrease_gauge_vec(EnvoyGaugeVecId(1), &["prod"], 5)
    .is_ok());
}

#[test]
fn test_cluster_metrics_record_histogram_value_vec() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock
    .expect_record_histogram_value_vec()
    .returning(|_, _, _| Ok(()));
  assert!(mock
    .record_histogram_value_vec(EnvoyHistogramVecId(1), &["GET"], 100)
    .is_ok());
}

#[test]
fn test_cluster_metrics_vec_metric_invalid_id() {
  let mut mock = cluster::MockEnvoyClusterMetrics::new();
  mock
    .expect_increment_counter_vec()
    .returning(|_, _, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  mock
    .expect_set_gauge_vec()
    .returning(|_, _, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  mock
    .expect_record_histogram_value_vec()
    .returning(|_, _, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  assert!(mock
    .increment_counter_vec(EnvoyCounterVecId(999), &["v1"], 1)
    .is_err());
  assert!(mock
    .set_gauge_vec(EnvoyGaugeVecId(999), &["v1"], 1)
    .is_err());
  assert!(mock
    .record_histogram_value_vec(EnvoyHistogramVecId(999), &["v1"], 1)
    .is_err());
}

// =================================================================================================
// ClusterLbContext tests
// =================================================================================================

#[test]
fn test_cluster_lb_context_compute_hash_key() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx.expect_compute_hash_key().returning(|| Some(42));
  assert_eq!(mock_ctx.compute_hash_key(), Some(42));
}

#[test]
fn test_cluster_lb_context_compute_hash_key_none() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx.expect_compute_hash_key().returning(|| None);
  assert_eq!(mock_ctx.compute_hash_key(), None);
}

#[test]
fn test_cluster_lb_context_get_downstream_headers_size() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx
    .expect_get_downstream_headers_size()
    .returning(|| 3);
  assert_eq!(mock_ctx.get_downstream_headers_size(), 3);
}

#[test]
fn test_cluster_lb_context_get_downstream_headers() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx.expect_get_downstream_headers().returning(|| {
    vec![
      (EnvoyBuffer::new(b":method"), EnvoyBuffer::new(b"GET")),
      (EnvoyBuffer::new(b"host"), EnvoyBuffer::new(b"example.com")),
    ]
  });
  let headers = mock_ctx.get_downstream_headers();
  assert_eq!(headers.len(), 2);
  assert_eq!(headers[0].0, b":method");
  assert_eq!(headers[0].1, b"GET");
  assert_eq!(headers[1].0, b"host");
  assert_eq!(headers[1].1, b"example.com");
}

#[test]
fn test_cluster_lb_context_get_downstream_headers_empty() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx.expect_get_downstream_headers().returning(Vec::new);
  assert!(mock_ctx.get_downstream_headers().is_empty());
}

#[test]
fn test_cluster_lb_context_get_downstream_header() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx
    .expect_get_downstream_header()
    .withf(|key, index| key == "host" && *index == 0)
    .returning(|_, _| Some((EnvoyBuffer::new(b"example.com"), 1)));
  let result = mock_ctx.get_downstream_header("host", 0).unwrap();
  assert_eq!(result.0, b"example.com");
  assert_eq!(result.1, 1);
}

#[test]
fn test_cluster_lb_context_get_downstream_header_not_found() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx
    .expect_get_downstream_header()
    .returning(|_, _| None);
  assert!(mock_ctx.get_downstream_header("missing", 0).is_none());
}

#[test]
fn test_cluster_lb_context_get_host_selection_retry_count() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx
    .expect_get_host_selection_retry_count()
    .returning(|| 5);
  assert_eq!(mock_ctx.get_host_selection_retry_count(), 5);
}

#[test]
fn test_cluster_lb_context_should_select_another_host() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx
    .expect_should_select_another_host()
    .withf(|priority, index| *priority == 0 && *index == 1)
    .returning(|_, _| true);
  assert!(mock_ctx.should_select_another_host(0, 1));
}

#[test]
fn test_cluster_lb_context_should_select_another_host_false() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx
    .expect_should_select_another_host()
    .returning(|_, _| false);
  assert!(!mock_ctx.should_select_another_host(0, 0));
}

#[test]
fn test_cluster_lb_context_get_override_host() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx
    .expect_get_override_host()
    .returning(|| Some((EnvoyBuffer::new(b"10.0.0.1:8080"), true)));
  let result = mock_ctx.get_override_host().unwrap();
  assert_eq!(result.0, b"10.0.0.1:8080");
  assert!(result.1);
}

#[test]
fn test_cluster_lb_context_get_override_host_non_strict() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx
    .expect_get_override_host()
    .returning(|| Some((EnvoyBuffer::new(b"10.0.0.2:9090"), false)));
  let result = mock_ctx.get_override_host().unwrap();
  assert_eq!(result.0, b"10.0.0.2:9090");
  assert!(!result.1);
}

#[test]
fn test_cluster_lb_context_get_override_host_none() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx.expect_get_override_host().returning(|| None);
  assert!(mock_ctx.get_override_host().is_none());
}

#[test]
fn test_cluster_lb_context_get_downstream_connection_sni() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx
    .expect_get_downstream_connection_sni()
    .returning(|| Some(EnvoyBuffer::new(b"example.com")));
  assert_eq!(
    mock_ctx.get_downstream_connection_sni().unwrap(),
    b"example.com"
  );
}

#[test]
fn test_cluster_lb_context_get_downstream_connection_sni_none() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx
    .expect_get_downstream_connection_sni()
    .returning(|| None);
  assert!(mock_ctx.get_downstream_connection_sni().is_none());
}

#[test]
fn test_cluster_lb_context_get_host_stat() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  let host_ptr = 0xDEADBEEF as abi::envoy_dynamic_module_type_cluster_host_envoy_ptr;
  // Captured as usize because `*mut c_void` is !Send and `withf` requires a Send closure.
  let host_ptr_addr = host_ptr as usize;
  mock_ctx
    .expect_get_host_stat()
    .withf(move |h, s| {
      *h as usize == host_ptr_addr && *s == abi::envoy_dynamic_module_type_host_stat::RqActive
    })
    .returning(|_, _| 42);
  assert_eq!(
    mock_ctx.get_host_stat(host_ptr, abi::envoy_dynamic_module_type_host_stat::RqActive),
    42
  );
}

#[test]
fn test_cluster_lb_context_get_host_stat_null_host() {
  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx.expect_get_host_stat().returning(|_, _| 0);
  assert_eq!(
    mock_ctx.get_host_stat(
      std::ptr::null_mut(),
      abi::envoy_dynamic_module_type_host_stat::RqActive,
    ),
    0
  );
}

#[test]
fn test_cluster_lb_get_cluster_name() {
  let mut mock_lb = cluster::MockEnvoyClusterLoadBalancer::new();
  mock_lb
    .expect_get_cluster_name()
    .returning(|| Some(EnvoyBuffer::new(b"my_cluster")));
  assert_eq!(mock_lb.get_cluster_name().unwrap(), b"my_cluster");
}

#[test]
fn test_cluster_lb_get_cluster_name_none() {
  let mut mock_lb = cluster::MockEnvoyClusterLoadBalancer::new();
  mock_lb.expect_get_cluster_name().returning(|| None);
  assert!(mock_lb.get_cluster_name().is_none());
}

#[test]
fn test_cluster_lb_get_healthy_host_address() {
  let mut mock_lb = cluster::MockEnvoyClusterLoadBalancer::new();
  mock_lb
    .expect_get_healthy_host_address()
    .withf(|priority, index| *priority == 0 && *index == 1)
    .returning(|_, _| Some(EnvoyBuffer::new(b"10.0.0.1:8080")));
  assert_eq!(
    mock_lb.get_healthy_host_address(0, 1).unwrap(),
    b"10.0.0.1:8080"
  );
}

#[test]
fn test_cluster_lb_get_host_address() {
  let mut mock_lb = cluster::MockEnvoyClusterLoadBalancer::new();
  mock_lb
    .expect_get_host_address()
    .returning(|_, _| Some(EnvoyBuffer::new(b"192.168.0.1:443")));
  assert_eq!(mock_lb.get_host_address(0, 0).unwrap(), b"192.168.0.1:443");
}

#[test]
fn test_cluster_lb_get_host_address_none() {
  let mut mock_lb = cluster::MockEnvoyClusterLoadBalancer::new();
  mock_lb.expect_get_host_address().returning(|_, _| None);
  assert!(mock_lb.get_host_address(0, 0).is_none());
}

#[test]
fn test_cluster_lb_get_member_update_host() {
  let mut mock_lb = cluster::MockEnvoyClusterLoadBalancer::new();
  mock_lb
    .expect_get_member_update_host()
    .withf(|index, is_added| *index == 0 && *is_added)
    .returning(|_, _| Some(0x1234 as abi::envoy_dynamic_module_type_cluster_host_envoy_ptr));
  assert_eq!(
    mock_lb.get_member_update_host(0, true).map(|h| h as usize),
    Some(0x1234)
  );
}

#[test]
fn test_cluster_lb_get_member_update_host_none() {
  let mut mock_lb = cluster::MockEnvoyClusterLoadBalancer::new();
  mock_lb
    .expect_get_member_update_host()
    .returning(|_, _| None);
  assert!(mock_lb.get_member_update_host(0, false).is_none());
}

#[test]
fn test_cluster_lb_get_member_update_host_packed_address() {
  let mut mock_lb = cluster::MockEnvoyClusterLoadBalancer::new();
  mock_lb
    .expect_get_member_update_host_packed_address()
    .withf(|index, is_added| *index == 0 && *is_added)
    .returning(|_, _| Some(cluster::PackedAddress::V4([127, 0, 0, 1], 10001)));
  mock_lb
    .expect_get_member_update_host_packed_address()
    .withf(|_, is_added| !*is_added)
    .returning(|_, _| Some(cluster::PackedAddress::V6([1; 16], 10002)));

  match mock_lb.get_member_update_host_packed_address(0, true) {
    Some(cluster::PackedAddress::V4(addr, port)) => {
      assert_eq!(addr, [127, 0, 0, 1]);
      assert_eq!(port, 10001);
    },
    other => panic!("expected V4, got {other:?}"),
  }
  match mock_lb.get_member_update_host_packed_address(0, false) {
    Some(cluster::PackedAddress::V6(addr, port)) => {
      assert_eq!(addr, [1; 16]);
      assert_eq!(port, 10002);
    },
    other => panic!("expected V6, got {other:?}"),
  }
}

#[test]
fn test_cluster_lb_get_member_update_host_packed_address_none() {
  let mut mock_lb = cluster::MockEnvoyClusterLoadBalancer::new();
  mock_lb
    .expect_get_member_update_host_packed_address()
    .returning(|_, _| None);
  assert!(mock_lb
    .get_member_update_host_packed_address(0, false)
    .is_none());
}

#[test]
fn test_cluster_lb_get_host_locality() {
  let mut mock_lb = cluster::MockEnvoyClusterLoadBalancer::new();
  mock_lb.expect_get_host_locality().returning(|_, _| {
    Some((
      EnvoyBuffer::new(b"us-east-1"),
      EnvoyBuffer::new(b"us-east-1a"),
      EnvoyBuffer::new(b"sub-1"),
    ))
  });
  let (region, zone, sub_zone) = mock_lb.get_host_locality(0, 0).unwrap();
  assert_eq!(region, b"us-east-1");
  assert_eq!(zone, b"us-east-1a");
  assert_eq!(sub_zone, b"sub-1");
}

#[test]
fn test_cluster_lb_choose_host_with_context() {
  struct TestClusterLb;
  impl cluster::ClusterLb for TestClusterLb {
    fn choose_host(
      &mut self,
      context: Option<&mut dyn cluster::ClusterLbContext>,
      _async_completion: Box<dyn cluster::EnvoyAsyncHostSelectionComplete>,
    ) -> cluster::HostSelectionResult {
      let ctx = context.expect("context should be Some");
      assert_eq!(ctx.get_host_selection_retry_count(), 3);
      assert_eq!(ctx.compute_hash_key(), Some(12345));
      cluster::HostSelectionResult::Selected(0x1234 as *mut _)
    }
  }

  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx
    .expect_get_host_selection_retry_count()
    .returning(|| 3);
  mock_ctx.expect_compute_hash_key().returning(|| Some(12345));

  let mock_completion = cluster::MockEnvoyAsyncHostSelectionComplete::new();

  let mut lb = TestClusterLb;
  let result = lb.choose_host(Some(&mut mock_ctx), Box::new(mock_completion));
  match result {
    cluster::HostSelectionResult::Selected(host) => assert_eq!(host, 0x1234 as *mut _),
    _ => panic!("Expected Selected"),
  }
}

#[test]
fn test_cluster_lb_choose_host_without_context() {
  struct TestClusterLb;
  impl cluster::ClusterLb for TestClusterLb {
    fn choose_host(
      &mut self,
      context: Option<&mut dyn cluster::ClusterLbContext>,
      _async_completion: Box<dyn cluster::EnvoyAsyncHostSelectionComplete>,
    ) -> cluster::HostSelectionResult {
      assert!(context.is_none());
      cluster::HostSelectionResult::NoHost
    }
  }

  let mock_completion = cluster::MockEnvoyAsyncHostSelectionComplete::new();
  let mut lb = TestClusterLb;
  let result = lb.choose_host(None, Box::new(mock_completion));
  match result {
    cluster::HostSelectionResult::NoHost => {},
    _ => panic!("Expected NoHost"),
  }
}

#[test]
fn test_cluster_lb_choose_host_async_pending() {
  struct TestAsyncHandle {
    cancelled: std::sync::Arc<std::sync::atomic::AtomicBool>,
  }
  impl cluster::AsyncHostSelectionHandle for TestAsyncHandle {
    fn cancel(&mut self) {
      self
        .cancelled
        .store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  struct TestAsyncLb {
    cancelled: std::sync::Arc<std::sync::atomic::AtomicBool>,
  }
  impl cluster::ClusterLb for TestAsyncLb {
    fn choose_host(
      &mut self,
      _context: Option<&mut dyn cluster::ClusterLbContext>,
      _async_completion: Box<dyn cluster::EnvoyAsyncHostSelectionComplete>,
    ) -> cluster::HostSelectionResult {
      cluster::HostSelectionResult::AsyncPending(Box::new(TestAsyncHandle {
        cancelled: self.cancelled.clone(),
      }))
    }
  }

  let cancelled = std::sync::Arc::new(std::sync::atomic::AtomicBool::new(false));
  let mut lb = TestAsyncLb {
    cancelled: cancelled.clone(),
  };
  let mock_completion = cluster::MockEnvoyAsyncHostSelectionComplete::new();
  let result = lb.choose_host(None, Box::new(mock_completion));
  match result {
    cluster::HostSelectionResult::AsyncPending(mut handle) => {
      assert!(!cancelled.load(std::sync::atomic::Ordering::SeqCst));
      handle.cancel();
      assert!(cancelled.load(std::sync::atomic::Ordering::SeqCst));
    },
    _ => panic!("Expected AsyncPending"),
  }
}

#[test]
fn test_cluster_lb_context_full_workflow() {
  struct SniBasedLb;
  impl cluster::ClusterLb for SniBasedLb {
    fn choose_host(
      &mut self,
      context: Option<&mut dyn cluster::ClusterLbContext>,
      _async_completion: Box<dyn cluster::EnvoyAsyncHostSelectionComplete>,
    ) -> cluster::HostSelectionResult {
      let ctx = match context {
        Some(c) => c,
        None => return cluster::HostSelectionResult::NoHost,
      };

      let sni = match ctx.get_downstream_connection_sni() {
        Some(s) => s,
        None => return cluster::HostSelectionResult::NoHost,
      };
      assert_eq!(sni, b"backend.example.com");

      let (host_header, _) = match ctx.get_downstream_header("host", 0) {
        Some(h) => h,
        None => return cluster::HostSelectionResult::NoHost,
      };
      assert_eq!(host_header, b"backend.example.com");

      let hash = match ctx.compute_hash_key() {
        Some(h) => h,
        None => return cluster::HostSelectionResult::NoHost,
      };
      assert_eq!(hash, 99999);

      if ctx.should_select_another_host(0, 0) {
        return cluster::HostSelectionResult::NoHost;
      }

      cluster::HostSelectionResult::Selected(0xABCD as *mut _)
    }
  }

  let mut mock_ctx = cluster::MockClusterLbContext::new();
  mock_ctx
    .expect_get_downstream_connection_sni()
    .returning(|| Some(EnvoyBuffer::new(b"backend.example.com")));
  mock_ctx
    .expect_get_downstream_header()
    .withf(|key, index| key == "host" && *index == 0)
    .returning(|_, _| Some((EnvoyBuffer::new(b"backend.example.com"), 1)));
  mock_ctx.expect_compute_hash_key().returning(|| Some(99999));
  mock_ctx
    .expect_should_select_another_host()
    .returning(|_, _| false);

  let mock_completion = cluster::MockEnvoyAsyncHostSelectionComplete::new();
  let mut lb = SniBasedLb;
  let result = lb.choose_host(Some(&mut mock_ctx), Box::new(mock_completion));
  match result {
    cluster::HostSelectionResult::Selected(host) => assert_eq!(host, 0xABCD as *mut _),
    _ => panic!("Expected Selected"),
  }
}

// =================================================================================================
// Async Host Selection Tests
// =================================================================================================

#[test]
fn test_async_host_selection_complete_with_host() {
  let mut mock_completion = cluster::MockEnvoyAsyncHostSelectionComplete::new();
  mock_completion
    .expect_complete()
    .withf(|host, details| host.is_some() && details == "resolved")
    .times(1)
    .returning(|_, _| ());

  Box::new(mock_completion).complete(Some(0x1234 as *mut _), "resolved");
}

#[test]
fn test_async_host_selection_complete_no_host() {
  let mut mock_completion = cluster::MockEnvoyAsyncHostSelectionComplete::new();
  mock_completion
    .expect_complete()
    .withf(|host, details| host.is_none() && details == "dns_failure")
    .times(1)
    .returning(|_, _| ());

  Box::new(mock_completion).complete(None, "dns_failure");
}

#[test]
fn test_async_host_selection_complete_empty_details() {
  let mut mock_completion = cluster::MockEnvoyAsyncHostSelectionComplete::new();
  mock_completion
    .expect_complete()
    .withf(|host, details| host.is_none() && details.is_empty())
    .times(1)
    .returning(|_, _| ());

  Box::new(mock_completion).complete(None, "");
}

#[test]
fn test_async_host_selection_with_stored_completion() {
  struct DnsResolvingLb {
    pending_completion: Option<Box<dyn cluster::EnvoyAsyncHostSelectionComplete>>,
  }
  impl cluster::ClusterLb for DnsResolvingLb {
    fn choose_host(
      &mut self,
      _context: Option<&mut dyn cluster::ClusterLbContext>,
      async_completion: Box<dyn cluster::EnvoyAsyncHostSelectionComplete>,
    ) -> cluster::HostSelectionResult {
      self.pending_completion = Some(async_completion);
      struct NoOpHandle;
      impl cluster::AsyncHostSelectionHandle for NoOpHandle {
        fn cancel(&mut self) {}
      }
      cluster::HostSelectionResult::AsyncPending(Box::new(NoOpHandle))
    }
  }

  let mut mock_completion = cluster::MockEnvoyAsyncHostSelectionComplete::new();
  mock_completion
    .expect_complete()
    .withf(|host, details| host == &Some(0xBEEF as *mut _) && details == "dns_resolved")
    .times(1)
    .returning(|_, _| ());

  let mut lb = DnsResolvingLb {
    pending_completion: None,
  };
  let result = lb.choose_host(None, Box::new(mock_completion));
  assert!(matches!(
    result,
    cluster::HostSelectionResult::AsyncPending(_)
  ));

  // Simulate async DNS resolution completing.
  let completion = lb.pending_completion.take().unwrap();
  completion.complete(Some(0xBEEF as *mut _), "dns_resolved");
}

#[test]
fn test_bootstrap_extension_cluster_add_or_update() {
  use std::sync::atomic::{AtomicBool, Ordering};
  static CLUSTER_ADDED: AtomicBool = AtomicBool::new(false);
  static CLUSTER_NAME_RECEIVED: std::sync::Mutex<String> = std::sync::Mutex::new(String::new());

  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }

    fn on_cluster_add_or_update(
      &self,
      _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
      cluster_name: &str,
    ) {
      CLUSTER_ADDED.store(true, Ordering::SeqCst);
      *CLUSTER_NAME_RECEIVED.lock().unwrap() = cluster_name.to_string();
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}

  fn new_config(
    _envoy_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _name: &str,
    _config: &[u8],
  ) -> Option<Box<dyn BootstrapExtensionConfig>> {
    Some(Box::new(TestBootstrapExtensionConfig))
  }

  let mut envoy_config = bootstrap::EnvoyBootstrapExtensionConfigImpl::new(std::ptr::null_mut());
  let config_ptr = bootstrap::init_bootstrap_extension_config(
    &mut envoy_config,
    "test",
    b"config",
    &(new_config as NewBootstrapExtensionConfigFunction),
  );
  assert!(!config_ptr.is_null());

  let cluster_name = "test_cluster";
  let cluster_name_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: cluster_name.as_ptr() as *const _,
    length: cluster_name.len(),
  };

  CLUSTER_ADDED.store(false, Ordering::SeqCst);
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_cluster_add_or_update(
      std::ptr::null_mut(),
      config_ptr,
      cluster_name_buf,
    );
  }

  assert!(CLUSTER_ADDED.load(Ordering::SeqCst));
  assert_eq!(*CLUSTER_NAME_RECEIVED.lock().unwrap(), "test_cluster");

  // Clean up.
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_config_destroy(config_ptr);
  }
}

#[test]
fn test_bootstrap_extension_cluster_removal() {
  use std::sync::atomic::{AtomicBool, Ordering};
  static CLUSTER_REMOVED: AtomicBool = AtomicBool::new(false);
  static REMOVED_CLUSTER_NAME: std::sync::Mutex<String> = std::sync::Mutex::new(String::new());

  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }

    fn on_cluster_removal(
      &self,
      _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
      cluster_name: &str,
    ) {
      CLUSTER_REMOVED.store(true, Ordering::SeqCst);
      *REMOVED_CLUSTER_NAME.lock().unwrap() = cluster_name.to_string();
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}

  fn new_config(
    _envoy_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _name: &str,
    _config: &[u8],
  ) -> Option<Box<dyn BootstrapExtensionConfig>> {
    Some(Box::new(TestBootstrapExtensionConfig))
  }

  let mut envoy_config = bootstrap::EnvoyBootstrapExtensionConfigImpl::new(std::ptr::null_mut());
  let config_ptr = bootstrap::init_bootstrap_extension_config(
    &mut envoy_config,
    "test",
    b"config",
    &(new_config as NewBootstrapExtensionConfigFunction),
  );
  assert!(!config_ptr.is_null());

  let cluster_name = "removed_cluster";
  let cluster_name_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: cluster_name.as_ptr() as *const _,
    length: cluster_name.len(),
  };

  CLUSTER_REMOVED.store(false, Ordering::SeqCst);
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_cluster_removal(
      std::ptr::null_mut(),
      config_ptr,
      cluster_name_buf,
    );
  }

  assert!(CLUSTER_REMOVED.load(Ordering::SeqCst));
  assert_eq!(*REMOVED_CLUSTER_NAME.lock().unwrap(), "removed_cluster");

  // Clean up.
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_config_destroy(config_ptr);
  }
}

#[test]
fn test_bootstrap_extension_cluster_lifecycle_default_noop() {
  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}

  fn new_config(
    _envoy_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _name: &str,
    _config: &[u8],
  ) -> Option<Box<dyn BootstrapExtensionConfig>> {
    Some(Box::new(TestBootstrapExtensionConfig))
  }

  let mut envoy_config = bootstrap::EnvoyBootstrapExtensionConfigImpl::new(std::ptr::null_mut());
  let config_ptr = bootstrap::init_bootstrap_extension_config(
    &mut envoy_config,
    "test",
    b"config",
    &(new_config as NewBootstrapExtensionConfigFunction),
  );
  assert!(!config_ptr.is_null());

  let cluster_name = "test_cluster";
  let cluster_name_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: cluster_name.as_ptr() as *const _,
    length: cluster_name.len(),
  };

  // Calling cluster lifecycle hooks with default implementations should not panic.
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_cluster_add_or_update(
      std::ptr::null_mut(),
      config_ptr,
      cluster_name_buf,
    );
    envoy_dynamic_module_on_bootstrap_extension_cluster_removal(
      std::ptr::null_mut(),
      config_ptr,
      cluster_name_buf,
    );
  }

  // Clean up.
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_config_destroy(config_ptr);
  }
}

#[test]
fn test_bootstrap_extension_runtime_update() {
  static UPDATES: std::sync::Mutex<Vec<(String, Option<RuntimeValue>)>> =
    std::sync::Mutex::new(Vec::new());

  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {
    fn on_runtime_update(
      &mut self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
      key: &str,
      value: Option<RuntimeValue>,
    ) {
      UPDATES.lock().unwrap().push((key.to_string(), value));
    }
  }

  let config: Box<dyn BootstrapExtensionConfig> = Box::new(TestBootstrapExtensionConfig);
  let mut envoy_extension = bootstrap::EnvoyBootstrapExtensionImpl::new(std::ptr::null_mut());
  let extension_ptr =
    bootstrap::envoy_dynamic_module_on_bootstrap_extension_new_impl(&mut envoy_extension, &*config);
  assert!(!extension_ptr.is_null());

  let buffer = |s: &'static str| abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: s.as_ptr() as *const _,
    length: s.len(),
  };

  UPDATES.lock().unwrap().clear();
  envoy_dynamic_module_on_bootstrap_extension_runtime_bool_update(
    std::ptr::null_mut(),
    extension_ptr,
    buffer("some.flag"),
    true,
    false,
  );
  envoy_dynamic_module_on_bootstrap_extension_runtime_int_update(
    std::ptr::null_mut(),
    extension_ptr,
    buffer("some.int"),
    42,
    false,
  );
  envoy_dynamic_module_on_bootstrap_extension_runtime_number_update(
    std::ptr::null_mut(),
    extension_ptr,
    buffer("some.number"),
    1.5,
    true,
  );
  envoy_dynamic_module_on_bootstrap_extension_runtime_string_update(
    std::ptr::null_mut(),
    extension_ptr,
    buffer("some.mapping"),
    buffer("80:15100,8080:15101"),
    false,
  );
  envoy_dynamic_module_on_bootstrap_extension_runtime_string_update(
    std::ptr::null_mut(),
    extension_ptr,
    buffer("some.text"),
    buffer("previous text"),
    true,
  );
  assert_eq!(
    *UPDATES.lock().unwrap(),
    vec![
      ("some.flag".to_string(), Some(RuntimeValue::Bool(true))),
      ("some.int".to_string(), Some(RuntimeValue::Int(42))),
      ("some.number".to_string(), None),
      (
        "some.mapping".to_string(),
        Some(RuntimeValue::String("80:15100,8080:15101".to_string()))
      ),
      ("some.text".to_string(), None),
    ]
  );

  envoy_dynamic_module_on_bootstrap_extension_destroy(extension_ptr);
}

#[test]
fn test_bootstrap_extension_runtime_update_default_noop() {
  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}

  let config: Box<dyn BootstrapExtensionConfig> = Box::new(TestBootstrapExtensionConfig);
  let mut envoy_extension = bootstrap::EnvoyBootstrapExtensionImpl::new(std::ptr::null_mut());
  let extension_ptr =
    bootstrap::envoy_dynamic_module_on_bootstrap_extension_new_impl(&mut envoy_extension, &*config);
  assert!(!extension_ptr.is_null());

  let key = "some.flag";
  envoy_dynamic_module_on_bootstrap_extension_runtime_bool_update(
    std::ptr::null_mut(),
    extension_ptr,
    abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: key.as_ptr() as *const _,
      length: key.len(),
    },
    false,
    true,
  );

  envoy_dynamic_module_on_bootstrap_extension_destroy(extension_ptr);
}

#[test]
fn test_bootstrap_extension_enable_runtime_update() {
  let envoy_extension = bootstrap::EnvoyBootstrapExtensionImpl::new(std::ptr::null_mut());
  assert!(!envoy_extension.enable_runtime_update("some.flag"));
}

#[test]
fn test_bootstrap_extension_worker_and_writer_default_noop() {
  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}

  fn new_config(
    _envoy_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _name: &str,
    _config: &[u8],
  ) -> Option<Box<dyn BootstrapExtensionConfig>> {
    Some(Box::new(TestBootstrapExtensionConfig))
  }

  let mut envoy_config = bootstrap::EnvoyBootstrapExtensionConfigImpl::new(std::ptr::null_mut());
  let config_ptr = bootstrap::init_bootstrap_extension_config(
    &mut envoy_config,
    "test",
    b"config",
    &(new_config as NewBootstrapExtensionConfigFunction),
  );
  assert!(!config_ptr.is_null());

  let cluster_name = "test_cluster";
  let cluster_name_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: cluster_name.as_ptr() as *const _,
    length: cluster_name.len(),
  };

  // Calling the worker and writer hooks with default implementations should not panic.
  envoy_dynamic_module_on_bootstrap_extension_worker_event(std::ptr::null_mut(), config_ptr, 1);
  envoy_dynamic_module_on_bootstrap_extension_run_on_all_workers_done(
    std::ptr::null_mut(),
    config_ptr,
    1,
  );
  envoy_dynamic_module_on_bootstrap_extension_cluster_writer_update_done(
    std::ptr::null_mut(),
    config_ptr,
    1,
    cluster_name_buf,
    abi::envoy_dynamic_module_type_bootstrap_cluster_writer_update_status::Active,
    abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    },
  );
  envoy_dynamic_module_on_bootstrap_extension_listener_writer_update_done(
    std::ptr::null_mut(),
    config_ptr,
    1,
    cluster_name_buf,
    abi::envoy_dynamic_module_type_bootstrap_listener_writer_update_status::Active,
    abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    },
  );
  envoy_dynamic_module_on_bootstrap_extension_filter_chain_config_writer_update_done(
    std::ptr::null_mut(),
    config_ptr,
    1,
    cluster_name_buf,
    abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_status::Active,
    abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    },
  );

  // Clean up.
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_config_destroy(config_ptr);
  }
}

#[test]
fn test_bootstrap_extension_worker_event_and_writer_hooks() {
  use std::sync::atomic::{AtomicU64, Ordering};
  static WORKER_EVENT_ID: AtomicU64 = AtomicU64::new(0);
  static DONE_EVENT_ID: AtomicU64 = AtomicU64::new(0);
  type UpdateDone = (
    u64,
    String,
    abi::envoy_dynamic_module_type_bootstrap_cluster_writer_update_status,
    String,
  );
  static UPDATE_DONE: std::sync::Mutex<Option<UpdateDone>> = std::sync::Mutex::new(None);
  type ListenerUpdateDone = (
    u64,
    String,
    abi::envoy_dynamic_module_type_bootstrap_listener_writer_update_status,
    String,
  );
  static LISTENER_UPDATE_DONE: std::sync::Mutex<Option<ListenerUpdateDone>> =
    std::sync::Mutex::new(None);
  type FilterChainUpdateDone = (
    u64,
    String,
    abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_status,
    String,
  );
  static FILTER_CHAIN_UPDATE_DONE: std::sync::Mutex<Option<FilterChainUpdateDone>> =
    std::sync::Mutex::new(None);

  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }

    fn on_worker_event(
      &self,
      _envoy_extension_config: &dyn EnvoyBootstrapExtensionConfig,
      event_id: u64,
    ) {
      WORKER_EVENT_ID.store(event_id, Ordering::SeqCst);
    }

    fn on_run_on_all_workers_done(
      &self,
      _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
      event_id: u64,
    ) {
      DONE_EVENT_ID.store(event_id, Ordering::SeqCst);
    }

    fn on_cluster_writer_update_done(
      &self,
      _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
      update_id: u64,
      cluster_name: &str,
      status: abi::envoy_dynamic_module_type_bootstrap_cluster_writer_update_status,
      error_details: &str,
    ) {
      *UPDATE_DONE.lock().unwrap() = Some((
        update_id,
        cluster_name.to_string(),
        status,
        error_details.to_string(),
      ));
    }

    fn on_listener_writer_update_done(
      &self,
      _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
      update_id: u64,
      listener_name: &str,
      status: abi::envoy_dynamic_module_type_bootstrap_listener_writer_update_status,
      error_details: &str,
    ) {
      *LISTENER_UPDATE_DONE.lock().unwrap() = Some((
        update_id,
        listener_name.to_string(),
        status,
        error_details.to_string(),
      ));
    }

    fn on_filter_chain_config_writer_update_done(
      &self,
      _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
      update_id: u64,
      filter_chain_name: &str,
      status: abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_status,
      error_details: &str,
    ) {
      *FILTER_CHAIN_UPDATE_DONE.lock().unwrap() = Some((
        update_id,
        filter_chain_name.to_string(),
        status,
        error_details.to_string(),
      ));
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}

  fn new_config(
    _envoy_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _name: &str,
    _config: &[u8],
  ) -> Option<Box<dyn BootstrapExtensionConfig>> {
    Some(Box::new(TestBootstrapExtensionConfig))
  }

  let mut envoy_config = bootstrap::EnvoyBootstrapExtensionConfigImpl::new(std::ptr::null_mut());
  let config_ptr = bootstrap::init_bootstrap_extension_config(
    &mut envoy_config,
    "test",
    b"config",
    &(new_config as NewBootstrapExtensionConfigFunction),
  );
  assert!(!config_ptr.is_null());

  envoy_dynamic_module_on_bootstrap_extension_worker_event(std::ptr::null_mut(), config_ptr, 3);
  assert_eq!(WORKER_EVENT_ID.load(Ordering::SeqCst), 3);

  envoy_dynamic_module_on_bootstrap_extension_run_on_all_workers_done(
    std::ptr::null_mut(),
    config_ptr,
    4,
  );
  assert_eq!(DONE_EVENT_ID.load(Ordering::SeqCst), 4);

  let cluster_name = "writer.a";
  let error_details = "invalid cluster";
  envoy_dynamic_module_on_bootstrap_extension_cluster_writer_update_done(
    std::ptr::null_mut(),
    config_ptr,
    5,
    abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: cluster_name.as_ptr() as *const _,
      length: cluster_name.len(),
    },
    abi::envoy_dynamic_module_type_bootstrap_cluster_writer_update_status::Failed,
    abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: error_details.as_ptr() as *const _,
      length: error_details.len(),
    },
  );
  assert_eq!(
    *UPDATE_DONE.lock().unwrap(),
    Some((
      5,
      "writer.a".to_string(),
      abi::envoy_dynamic_module_type_bootstrap_cluster_writer_update_status::Failed,
      "invalid cluster".to_string(),
    ))
  );

  let listener_name = "writer.listener";
  let listener_error_details = "listener writer.listener failed to listen";
  envoy_dynamic_module_on_bootstrap_extension_listener_writer_update_done(
    std::ptr::null_mut(),
    config_ptr,
    6,
    abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: listener_name.as_ptr() as *const _,
      length: listener_name.len(),
    },
    abi::envoy_dynamic_module_type_bootstrap_listener_writer_update_status::Failed,
    abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: listener_error_details.as_ptr() as *const _,
      length: listener_error_details.len(),
    },
  );
  assert_eq!(
    *LISTENER_UPDATE_DONE.lock().unwrap(),
    Some((
      6,
      "writer.listener".to_string(),
      abi::envoy_dynamic_module_type_bootstrap_listener_writer_update_status::Failed,
      "listener writer.listener failed to listen".to_string(),
    ))
  );

  let filter_chain_name = "writer.chain";
  let filter_chain_error_details = "the listener manager rejected filter chain writer.chain";
  envoy_dynamic_module_on_bootstrap_extension_filter_chain_config_writer_update_done(
    std::ptr::null_mut(),
    config_ptr,
    7,
    abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: filter_chain_name.as_ptr() as *const _,
      length: filter_chain_name.len(),
    },
    abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_status::Failed,
    abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: filter_chain_error_details.as_ptr() as *const _,
      length: filter_chain_error_details.len(),
    },
  );
  assert_eq!(
    *FILTER_CHAIN_UPDATE_DONE.lock().unwrap(),
    Some((
      7,
      "writer.chain".to_string(),
      abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_status::Failed,
      "the listener manager rejected filter chain writer.chain".to_string(),
    ))
  );

  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_config_destroy(config_ptr);
  }
}

#[test]
fn test_bootstrap_extension_config_run_on_all_workers_and_writers() {
  let envoy_config = bootstrap::EnvoyBootstrapExtensionConfigImpl::new(std::ptr::null_mut());
  assert!(envoy_config.run_on_all_workers(7));
  assert!(!envoy_config.run_on_all_workers(8));
  assert!(envoy_config.enable_cluster_writer());

  // The stub encodes the lengths of the name, the cluster and the version in the update ID.
  assert_eq!(
    envoy_config.cluster_writer_add_or_update("writer.a", b"xyz", "v1"),
    (
      abi::envoy_dynamic_module_type_bootstrap_cluster_writer_update_result::Success,
      80302
    )
  );
  assert_eq!(
    envoy_config.cluster_writer_remove("writer.a"),
    abi::envoy_dynamic_module_type_bootstrap_cluster_writer_removal_result::NotFound
  );

  // The stub encodes the lengths of the name, the listener and the version in the update ID.
  assert!(!envoy_config.enable_listener_writer());
  assert_eq!(
    envoy_config.listener_writer_add_or_update("writer.listener", b"xyz", "v1"),
    (
      abi::envoy_dynamic_module_type_bootstrap_listener_writer_update_result::Success,
      150302
    )
  );
  assert_eq!(
    envoy_config.listener_writer_remove("writer.listener"),
    abi::envoy_dynamic_module_type_bootstrap_listener_writer_removal_result::Success
  );

  assert!(envoy_config.enable_filter_chain_config_writer());
  assert_eq!(
    FILTER_CHAIN_CONFIG_WRITER_ENABLE_CALLS.load(std::sync::atomic::Ordering::SeqCst),
    1
  );
  // The stub encodes the lengths of the name and the filter chain in the update ID.
  assert_eq!(
    envoy_config.filter_chain_config_writer_add_or_update("writer.chain", b"xyz"),
    (
      abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_update_result::Success,
      1203
    )
  );
  assert_eq!(
    envoy_config.filter_chain_config_writer_remove("writer.chain"),
    abi::envoy_dynamic_module_type_bootstrap_filter_chain_config_writer_removal_result::Success
  );
}

#[test]
fn test_bootstrap_extension_listener_add_or_update() {
  use std::sync::atomic::{AtomicBool, Ordering};
  static LISTENER_ADDED: AtomicBool = AtomicBool::new(false);
  static LISTENER_NAME_RECEIVED: std::sync::Mutex<String> = std::sync::Mutex::new(String::new());

  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }

    fn on_listener_add_or_update(
      &self,
      _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
      listener_name: &str,
    ) {
      LISTENER_ADDED.store(true, Ordering::SeqCst);
      *LISTENER_NAME_RECEIVED.lock().unwrap() = listener_name.to_string();
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}

  fn new_config(
    _envoy_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _name: &str,
    _config: &[u8],
  ) -> Option<Box<dyn BootstrapExtensionConfig>> {
    Some(Box::new(TestBootstrapExtensionConfig))
  }

  let mut envoy_config = bootstrap::EnvoyBootstrapExtensionConfigImpl::new(std::ptr::null_mut());
  let config_ptr = bootstrap::init_bootstrap_extension_config(
    &mut envoy_config,
    "test",
    b"config",
    &(new_config as NewBootstrapExtensionConfigFunction),
  );
  assert!(!config_ptr.is_null());

  let listener_name = "test_listener";
  let listener_name_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: listener_name.as_ptr() as *const _,
    length: listener_name.len(),
  };

  LISTENER_ADDED.store(false, Ordering::SeqCst);
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_listener_add_or_update(
      std::ptr::null_mut(),
      config_ptr,
      listener_name_buf,
    );
  }

  assert!(LISTENER_ADDED.load(Ordering::SeqCst));
  assert_eq!(*LISTENER_NAME_RECEIVED.lock().unwrap(), "test_listener");

  // Clean up.
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_config_destroy(config_ptr);
  }
}

#[test]
fn test_bootstrap_extension_listener_removal() {
  use std::sync::atomic::{AtomicBool, Ordering};
  static LISTENER_REMOVED: AtomicBool = AtomicBool::new(false);
  static REMOVED_LISTENER_NAME: std::sync::Mutex<String> = std::sync::Mutex::new(String::new());

  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }

    fn on_listener_removal(
      &self,
      _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
      listener_name: &str,
    ) {
      LISTENER_REMOVED.store(true, Ordering::SeqCst);
      *REMOVED_LISTENER_NAME.lock().unwrap() = listener_name.to_string();
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}

  fn new_config(
    _envoy_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _name: &str,
    _config: &[u8],
  ) -> Option<Box<dyn BootstrapExtensionConfig>> {
    Some(Box::new(TestBootstrapExtensionConfig))
  }

  let mut envoy_config = bootstrap::EnvoyBootstrapExtensionConfigImpl::new(std::ptr::null_mut());
  let config_ptr = bootstrap::init_bootstrap_extension_config(
    &mut envoy_config,
    "test",
    b"config",
    &(new_config as NewBootstrapExtensionConfigFunction),
  );
  assert!(!config_ptr.is_null());

  let listener_name = "removed_listener";
  let listener_name_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: listener_name.as_ptr() as *const _,
    length: listener_name.len(),
  };

  LISTENER_REMOVED.store(false, Ordering::SeqCst);
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_listener_removal(
      std::ptr::null_mut(),
      config_ptr,
      listener_name_buf,
    );
  }

  assert!(LISTENER_REMOVED.load(Ordering::SeqCst));
  assert_eq!(*REMOVED_LISTENER_NAME.lock().unwrap(), "removed_listener");

  // Clean up.
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_config_destroy(config_ptr);
  }
}

#[test]
fn test_bootstrap_extension_listener_lifecycle_default_noop() {
  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}

  fn new_config(
    _envoy_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _name: &str,
    _config: &[u8],
  ) -> Option<Box<dyn BootstrapExtensionConfig>> {
    Some(Box::new(TestBootstrapExtensionConfig))
  }

  let mut envoy_config = bootstrap::EnvoyBootstrapExtensionConfigImpl::new(std::ptr::null_mut());
  let config_ptr = bootstrap::init_bootstrap_extension_config(
    &mut envoy_config,
    "test",
    b"config",
    &(new_config as NewBootstrapExtensionConfigFunction),
  );
  assert!(!config_ptr.is_null());

  let listener_name = "test_listener";
  let listener_name_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: listener_name.as_ptr() as *const _,
    length: listener_name.len(),
  };

  // Calling listener lifecycle hooks with default implementations should not panic.
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_listener_add_or_update(
      std::ptr::null_mut(),
      config_ptr,
      listener_name_buf,
    );
    envoy_dynamic_module_on_bootstrap_extension_listener_removal(
      std::ptr::null_mut(),
      config_ptr,
      listener_name_buf,
    );
  }

  // Clean up.
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_config_destroy(config_ptr);
  }
}

#[test]
fn test_bootstrap_extension_secret_lifecycle() {
  static SECRET_EVENTS: std::sync::Mutex<Vec<String>> = std::sync::Mutex::new(Vec::new());

  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }

    fn on_secret_add_or_update(
      &self,
      _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
      secret_name: &str,
    ) {
      SECRET_EVENTS
        .lock()
        .unwrap()
        .push(format!("add:{secret_name}"));
    }

    fn on_secret_removal(
      &self,
      _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
      secret_name: &str,
    ) {
      SECRET_EVENTS
        .lock()
        .unwrap()
        .push(format!("remove:{secret_name}"));
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}

  fn new_config(
    _envoy_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _name: &str,
    _config: &[u8],
  ) -> Option<Box<dyn BootstrapExtensionConfig>> {
    Some(Box::new(TestBootstrapExtensionConfig))
  }

  let mut envoy_config = bootstrap::EnvoyBootstrapExtensionConfigImpl::new(std::ptr::null_mut());
  let config_ptr = bootstrap::init_bootstrap_extension_config(
    &mut envoy_config,
    "test",
    b"config",
    &(new_config as NewBootstrapExtensionConfigFunction),
  );
  assert!(!config_ptr.is_null());

  let secret_name = "cert";
  let secret_name_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: secret_name.as_ptr() as *const _,
    length: secret_name.len(),
  };

  SECRET_EVENTS.lock().unwrap().clear();
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_secret_add_or_update(
      std::ptr::null_mut(),
      config_ptr,
      secret_name_buf,
    );
    envoy_dynamic_module_on_bootstrap_extension_secret_removal(
      std::ptr::null_mut(),
      config_ptr,
      secret_name_buf,
    );
  }
  assert_eq!(
    *SECRET_EVENTS.lock().unwrap(),
    vec!["add:cert", "remove:cert"]
  );

  // Clean up.
  unsafe {
    envoy_dynamic_module_on_bootstrap_extension_config_destroy(config_ptr);
  }
}

// =============================================================================
// MockEnvoyNetworkFilter Tests
// =============================================================================

#[test]
fn test_mock_envoy_network_filter_on_new_connection() {
  struct TestNetworkFilter;
  impl NetworkFilter<network::MockEnvoyNetworkFilter> for TestNetworkFilter {
    fn on_new_connection(
      &self,
      envoy_filter: &mut network::MockEnvoyNetworkFilter,
    ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
      assert_eq!(envoy_filter.get_connection_id(), 42);
      assert_eq!(
        envoy_filter.get_remote_address(),
        ("10.0.0.1".to_string(), 1234)
      );
      abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
    }
  }

  let mut mock = network::MockEnvoyNetworkFilter::new();
  mock.expect_get_connection_id().returning(|| 42);
  mock
    .expect_get_remote_address()
    .returning(|| ("10.0.0.1".to_string(), 1234));

  let filter = TestNetworkFilter;
  assert_eq!(
    filter.on_new_connection(&mut mock),
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  );
}

#[test]
fn test_mock_envoy_network_filter_on_read() {
  struct TestNetworkFilter;
  impl NetworkFilter<network::MockEnvoyNetworkFilter> for TestNetworkFilter {
    fn on_read(
      &self,
      envoy_filter: &mut network::MockEnvoyNetworkFilter,
      data_length: usize,
      _end_stream: bool,
    ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
      envoy_filter.drain_read_buffer(data_length);
      envoy_filter.append_write_buffer(b"response");
      abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
    }
  }

  let mut mock = network::MockEnvoyNetworkFilter::new();
  mock
    .expect_drain_read_buffer()
    .with(mockall::predicate::eq(100))
    .times(1)
    .returning(|_| ());
  mock
    .expect_append_write_buffer()
    .with(mockall::predicate::eq(b"response".as_slice()))
    .times(1)
    .returning(|_| ());

  let filter = TestNetworkFilter;
  assert_eq!(
    filter.on_read(&mut mock, 100, false),
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  );
}

// =============================================================================
// Access Logger unit tests
// =============================================================================

#[test]
fn test_envoy_dynamic_module_on_access_logger_config_new_impl() {
  struct TestAccessLoggerConfig;
  impl access_log::AccessLoggerConfig for TestAccessLoggerConfig {
    fn new(_ctx: &access_log::ConfigContext, _name: &str, _config: &[u8]) -> Result<Self, String> {
      Ok(TestAccessLoggerConfig)
    }
    fn create_logger(
      &self,
      _metrics: access_log::MetricsContext,
      _logger_envoy_ptr: *mut std::ffi::c_void,
    ) -> Box<dyn access_log::AccessLogger> {
      unimplemented!()
    }
  }

  let ctx = access_log::ConfigContext::new(std::ptr::null_mut());
  let mut new_fn: NewAccessLoggerConfigFunction = |_, _, _| Some(Box::new(TestAccessLoggerConfig));
  let result = access_log::envoy_dynamic_module_on_access_logger_config_new_impl(
    &ctx,
    "test_logger",
    b"test_config",
    &new_fn,
    std::ptr::null_mut(),
  );
  assert!(!result.is_null());

  unsafe {
    access_log::envoy_dynamic_module_on_access_logger_config_destroy(result);
  }

  // None should result in a null pointer (e.g. unknown logger name).
  new_fn = |_, _, _| None;
  let result = access_log::envoy_dynamic_module_on_access_logger_config_new_impl(
    &ctx,
    "test_logger",
    b"test_config",
    &new_fn,
    std::ptr::null_mut(),
  );
  assert!(result.is_null());
}

#[test]
fn test_envoy_dynamic_module_on_access_logger_config_destroy() {
  // This test ensures the wrapped trait object is dropped exactly once on `_destroy`.
  static DROPPED: AtomicBool = AtomicBool::new(false);
  struct TestAccessLoggerConfig;
  impl access_log::AccessLoggerConfig for TestAccessLoggerConfig {
    fn new(_ctx: &access_log::ConfigContext, _name: &str, _config: &[u8]) -> Result<Self, String> {
      Ok(TestAccessLoggerConfig)
    }
    fn create_logger(
      &self,
      _metrics: access_log::MetricsContext,
      _logger_envoy_ptr: *mut std::ffi::c_void,
    ) -> Box<dyn access_log::AccessLogger> {
      unimplemented!()
    }
  }
  impl Drop for TestAccessLoggerConfig {
    fn drop(&mut self) {
      DROPPED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let ctx = access_log::ConfigContext::new(std::ptr::null_mut());
  let new_fn: NewAccessLoggerConfigFunction = |_, _, _| Some(Box::new(TestAccessLoggerConfig));
  let config_ptr = access_log::envoy_dynamic_module_on_access_logger_config_new_impl(
    &ctx,
    "test_logger",
    b"test_config",
    &new_fn,
    std::ptr::null_mut(),
  );
  assert!(!config_ptr.is_null());

  unsafe {
    access_log::envoy_dynamic_module_on_access_logger_config_destroy(config_ptr);
  }
  assert!(DROPPED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_envoy_dynamic_module_on_access_logger_new_destroy() {
  // Round-trip the per-worker logger to ensure both `_new` and `_destroy` correctly own and
  // free the boxed trait object.
  static LOGGER_DROPPED: AtomicBool = AtomicBool::new(false);

  struct TestAccessLoggerConfig;
  impl access_log::AccessLoggerConfig for TestAccessLoggerConfig {
    fn new(_ctx: &access_log::ConfigContext, _name: &str, _config: &[u8]) -> Result<Self, String> {
      Ok(TestAccessLoggerConfig)
    }
    fn create_logger(
      &self,
      _metrics: access_log::MetricsContext,
      _logger_envoy_ptr: *mut std::ffi::c_void,
    ) -> Box<dyn access_log::AccessLogger> {
      Box::new(TestAccessLogger)
    }
  }

  struct TestAccessLogger;
  impl access_log::AccessLogger for TestAccessLogger {
    fn log(&mut self, _ctx: &access_log::LogContext) {}
  }
  impl Drop for TestAccessLogger {
    fn drop(&mut self) {
      LOGGER_DROPPED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let ctx = access_log::ConfigContext::new(std::ptr::null_mut());
  let new_fn: NewAccessLoggerConfigFunction = |_, _, _| Some(Box::new(TestAccessLoggerConfig));
  let config_ptr = access_log::envoy_dynamic_module_on_access_logger_config_new_impl(
    &ctx,
    "test_logger",
    b"test_config",
    &new_fn,
    std::ptr::null_mut(),
  );
  assert!(!config_ptr.is_null());

  let logger_ptr = unsafe {
    access_log::envoy_dynamic_module_on_access_logger_new(config_ptr, std::ptr::null_mut())
  };
  assert!(!logger_ptr.is_null());

  unsafe {
    access_log::envoy_dynamic_module_on_access_logger_destroy(logger_ptr as *mut _);
    access_log::envoy_dynamic_module_on_access_logger_config_destroy(config_ptr);
  }
  assert!(LOGGER_DROPPED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_response_flag_to_bitmask() {
  use abi::envoy_dynamic_module_type_response_flag as Flag;

  assert_eq!(Flag::FailedLocalHealthCheck.to_bitmask(), 0x1);
  assert_eq!(Flag::NoHealthyUpstream.to_bitmask(), 0x2);
  assert_eq!(Flag::UnconditionalDropOverload.to_bitmask(), 1u64 << 29);
}

#[test]
fn test_response_flag_iter_from_bitmask_empty() {
  use abi::envoy_dynamic_module_type_response_flag as Flag;

  assert_eq!(Flag::iter_from_bitmask(0).collect::<Vec<_>>(), Vec::new());
}

#[test]
fn test_response_flag_iter_from_bitmask_selected_flags() {
  use abi::envoy_dynamic_module_type_response_flag as Flag;

  let bitmask = Flag::NoHealthyUpstream.to_bitmask() | Flag::RateLimited.to_bitmask();
  assert_eq!(
    Flag::iter_from_bitmask(bitmask).collect::<Vec<_>>(),
    vec![Flag::NoHealthyUpstream, Flag::RateLimited]
  );
}

#[test]
fn test_response_flag_iter_from_bitmask_ignores_unknown_bits() {
  use abi::envoy_dynamic_module_type_response_flag as Flag;

  // Bit 63 doesn't correspond to any known flag (today, this enum only defines bits 0..=29); it
  // should be silently skipped rather than panicking or producing a bogus value. `bitmask` is a
  // `u64` specifically so a bit this high is representable at all.
  let bitmask = Flag::LocalReset.to_bitmask() | (1u64 << 63);
  assert_eq!(
    Flag::iter_from_bitmask(bitmask).collect::<Vec<_>>(),
    vec![Flag::LocalReset]
  );
}

#[test]
fn test_response_flag_iter_from_bitmask_full_mask_matches_from_repr() {
  use abi::envoy_dynamic_module_type_response_flag as Flag;

  let all = <Flag as strum::VariantArray>::VARIANTS;
  let full_bitmask = all.iter().fold(0u64, |acc, &flag| acc | flag.to_bitmask());
  assert_eq!(
    Flag::iter_from_bitmask(full_bitmask).collect::<Vec<_>>(),
    all
  );
}

#[test]
fn test_response_flag_iter_from_bitmask_is_exact_size_iterator() {
  use abi::envoy_dynamic_module_type_response_flag as Flag;

  let bitmask = Flag::NoHealthyUpstream.to_bitmask()
    | Flag::RateLimited.to_bitmask()
    | Flag::LocalReset.to_bitmask();
  let mut iter = Flag::iter_from_bitmask(bitmask);
  assert_eq!(iter.len(), 3);
  assert_eq!(iter.size_hint(), (3, Some(3)));
  iter.next();
  assert_eq!(iter.len(), 2);
  assert_eq!(iter.size_hint(), (2, Some(2)));
}

#[test]
fn test_response_flag_iter_from_bitmask_exact_size_ignores_unknown_bits() {
  use abi::envoy_dynamic_module_type_response_flag as Flag;

  // Unknown bits are pruned at construction, so len() doesn't overcount them.
  let bitmask = Flag::LocalReset.to_bitmask() | (1u64 << 63);
  assert_eq!(Flag::iter_from_bitmask(bitmask).len(), 1);
}

// =================================================================================================
// FFI panic-handling helpers
// =================================================================================================

#[test]
fn test_panic_payload_to_string_handles_string_payload() {
  let payload: Box<dyn std::any::Any + Send> = Box::new(String::from("formatted panic message"));
  assert_eq!(panic_payload_to_string(payload), "formatted panic message");
}

#[test]
fn test_panic_payload_to_string_handles_str_payload() {
  let payload: Box<dyn std::any::Any + Send> = Box::new("static panic message");
  assert_eq!(panic_payload_to_string(payload), "static panic message");
}

#[test]
fn test_panic_payload_to_string_falls_back_for_unknown_payload() {
  let payload: Box<dyn std::any::Any + Send> = Box::new(42_i32);
  assert_eq!(
    panic_payload_to_string(payload),
    "<non-string panic payload>"
  );
}

#[test]
fn test_log_ffi_panic_handles_unknown_payload_without_panicking() {
  // The logging path must not itself panic when the payload type is not recognized; otherwise
  // the secondary panic would unwind across the FFI boundary that the outer `catch_unwind` is
  // there to prevent.
  let payload: Box<dyn std::any::Any + Send> = Box::new(42_i32);
  log_ffi_panic("test_entry_point", payload);
}

#[test]
fn test_outer_ffi_pattern_returns_fail_closed_pointer_on_panic() {
  // Mirrors the exact `catch_unwind` + `unwrap_or_else` shape used by every FFI entry that
  // returns a pointer, exercised end-to-end with the SDK's `log_ffi_panic` helper.
  let result: *const std::ffi::c_void = std::panic::catch_unwind(std::panic::AssertUnwindSafe(
    || -> *const std::ffi::c_void {
      panic!("simulated factory panic");
    },
  ))
  .unwrap_or_else(|payload| {
    log_ffi_panic(
      "test_outer_ffi_pattern_returns_fail_closed_pointer_on_panic",
      payload,
    );
    std::ptr::null()
  });
  assert!(result.is_null());
}

#[test]
fn test_outer_ffi_pattern_returns_fail_closed_bool_on_panic() {
  // Mirrors the FFI shape used by entries that return a bool (e.g. `on_program_init`).
  let result: bool = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| -> bool {
    panic!("simulated factory panic");
  }))
  .unwrap_or_else(|payload| {
    log_ffi_panic(
      "test_outer_ffi_pattern_returns_fail_closed_bool_on_panic",
      payload,
    );
    false
  });
  assert!(!result);
}

// Regression tests for the `*const EnvoyBuffer` / `*const (EnvoyBuffer, EnvoyBuffer)`
// null-guard migration. Each test invokes a migrated FFI entry with `(null, 0)` for the
// header- and body-array pairs and verifies that the trait callback receives the empty
// representation (`None` or `Vec::new()`) without dereferencing the null pointer.

#[test]
fn test_http_filter_callout_done_with_null_buffers_yields_none() {
  static GOT_NONE_HEADERS: AtomicBool = AtomicBool::new(false);
  static GOT_NONE_BODY: AtomicBool = AtomicBool::new(false);

  struct TestHttpFilterConfig;
  impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for TestHttpFilterConfig {
    fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
      Box::new(TestHttpFilter)
    }
  }

  struct TestHttpFilter;
  impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for TestHttpFilter {
    fn on_http_callout_done(
      &self,
      _envoy_filter: &mut EHF,
      _callout_id: u64,
      _result: abi::envoy_dynamic_module_type_http_callout_result,
      response_headers: Option<&[(EnvoyBuffer, EnvoyBuffer)]>,
      response_body: Option<&[EnvoyBuffer]>,
    ) {
      if response_headers.is_none() {
        GOT_NONE_HEADERS.store(true, std::sync::atomic::Ordering::SeqCst);
      }
      if response_body.is_none() {
        GOT_NONE_BODY.store(true, std::sync::atomic::Ordering::SeqCst);
      }
    }
  }

  let filter_config = TestHttpFilterConfig;
  let filter = envoy_dynamic_module_on_http_filter_new_impl(
    &mut EnvoyHttpFilterImpl {
      raw_ptr: std::ptr::null_mut(),
    },
    &filter_config,
  );

  unsafe {
    http::envoy_dynamic_module_on_http_filter_http_callout_done(
      std::ptr::null_mut(),
      filter,
      1,
      abi::envoy_dynamic_module_type_http_callout_result::Success,
      std::ptr::null(),
      0,
      std::ptr::null(),
      0,
    );
    envoy_dynamic_module_on_http_filter_destroy(filter);
  }

  assert!(GOT_NONE_HEADERS.load(std::sync::atomic::Ordering::SeqCst));
  assert!(GOT_NONE_BODY.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_network_filter_callout_done_with_null_buffers_yields_empty_vecs() {
  static GOT_EMPTY_HEADERS: AtomicBool = AtomicBool::new(false);
  static GOT_EMPTY_BODY: AtomicBool = AtomicBool::new(false);

  struct TestNetworkFilterConfig;
  impl<ENF: EnvoyNetworkFilter> NetworkFilterConfig<ENF> for TestNetworkFilterConfig {
    fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>> {
      Box::new(TestNetworkFilter)
    }
  }

  struct TestNetworkFilter;
  impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for TestNetworkFilter {
    fn on_http_callout_done(
      &self,
      _envoy_filter: &mut ENF,
      _callout_id: u64,
      _result: abi::envoy_dynamic_module_type_http_callout_result,
      headers: Vec<(EnvoyBuffer, EnvoyBuffer)>,
      body_chunks: Vec<EnvoyBuffer>,
    ) {
      if headers.is_empty() {
        GOT_EMPTY_HEADERS.store(true, std::sync::atomic::Ordering::SeqCst);
      }
      if body_chunks.is_empty() {
        GOT_EMPTY_BODY.store(true, std::sync::atomic::Ordering::SeqCst);
      }
    }
  }

  let filter_config = TestNetworkFilterConfig;
  let filter = network::envoy_dynamic_module_on_network_filter_new_impl(
    &mut EnvoyNetworkFilterImpl {
      raw: std::ptr::null_mut(),
    },
    &filter_config,
  );

  unsafe {
    network::envoy_dynamic_module_on_network_filter_http_callout_done(
      std::ptr::null_mut(),
      filter,
      1,
      abi::envoy_dynamic_module_type_http_callout_result::Success,
      std::ptr::null(),
      0,
      std::ptr::null(),
      0,
    );
    envoy_dynamic_module_on_network_filter_destroy(filter);
  }

  assert!(GOT_EMPTY_HEADERS.load(std::sync::atomic::Ordering::SeqCst));
  assert!(GOT_EMPTY_BODY.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_listener_filter_callout_done_with_null_buffers_yields_empty_vecs() {
  static GOT_EMPTY_HEADERS: AtomicBool = AtomicBool::new(false);
  static GOT_EMPTY_BODY: AtomicBool = AtomicBool::new(false);

  struct TestListenerFilterConfig;
  impl<ELF: EnvoyListenerFilter> ListenerFilterConfig<ELF> for TestListenerFilterConfig {
    fn new_listener_filter(&self, _envoy: &mut ELF) -> Box<dyn ListenerFilter<ELF>> {
      Box::new(TestListenerFilter)
    }
  }

  struct TestListenerFilter;
  impl<ELF: EnvoyListenerFilter> ListenerFilter<ELF> for TestListenerFilter {
    fn on_http_callout_done(
      &self,
      _envoy_filter: &mut ELF,
      _callout_id: u64,
      _result: abi::envoy_dynamic_module_type_http_callout_result,
      response_headers: Vec<(EnvoyBuffer, EnvoyBuffer)>,
      response_body: Vec<EnvoyBuffer>,
    ) {
      if response_headers.is_empty() {
        GOT_EMPTY_HEADERS.store(true, std::sync::atomic::Ordering::SeqCst);
      }
      if response_body.is_empty() {
        GOT_EMPTY_BODY.store(true, std::sync::atomic::Ordering::SeqCst);
      }
    }
  }

  let filter_config = TestListenerFilterConfig;
  let filter = listener::envoy_dynamic_module_on_listener_filter_new_impl(
    &mut EnvoyListenerFilterImpl {
      raw: std::ptr::null_mut(),
    },
    &filter_config,
  );

  unsafe {
    listener::envoy_dynamic_module_on_listener_filter_http_callout_done(
      std::ptr::null_mut(),
      filter,
      1,
      abi::envoy_dynamic_module_type_http_callout_result::Success,
      std::ptr::null(),
      0,
      std::ptr::null(),
      0,
    );
    envoy_dynamic_module_on_listener_filter_destroy(filter);
  }

  assert!(GOT_EMPTY_HEADERS.load(std::sync::atomic::Ordering::SeqCst));
  assert!(GOT_EMPTY_BODY.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_bootstrap_extension_callout_done_with_null_buffers_yields_none() {
  static GOT_NONE_HEADERS: AtomicBool = AtomicBool::new(false);
  static GOT_NONE_BODY: AtomicBool = AtomicBool::new(false);

  struct TestBootstrapExtensionConfig;
  impl BootstrapExtensionConfig for TestBootstrapExtensionConfig {
    fn new_bootstrap_extension(
      &self,
      _envoy_extension: &mut dyn EnvoyBootstrapExtension,
    ) -> Box<dyn BootstrapExtension> {
      Box::new(TestBootstrapExtension)
    }

    fn on_http_callout_done(
      &self,
      _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
      _callout_id: u64,
      _result: abi::envoy_dynamic_module_type_http_callout_result,
      response_headers: Option<&[(EnvoyBuffer, EnvoyBuffer)]>,
      response_body: Option<&[EnvoyBuffer]>,
    ) {
      if response_headers.is_none() {
        GOT_NONE_HEADERS.store(true, std::sync::atomic::Ordering::SeqCst);
      }
      if response_body.is_none() {
        GOT_NONE_BODY.store(true, std::sync::atomic::Ordering::SeqCst);
      }
    }
  }

  struct TestBootstrapExtension;
  impl BootstrapExtension for TestBootstrapExtension {}

  fn new_config(
    _envoy_extension_config: &mut dyn EnvoyBootstrapExtensionConfig,
    _name: &str,
    _config: &[u8],
  ) -> Option<Box<dyn BootstrapExtensionConfig>> {
    Some(Box::new(TestBootstrapExtensionConfig))
  }

  let mut envoy_config = bootstrap::EnvoyBootstrapExtensionConfigImpl::new(std::ptr::null_mut());
  let config_ptr = bootstrap::init_bootstrap_extension_config(
    &mut envoy_config,
    "test",
    b"config",
    &(new_config as NewBootstrapExtensionConfigFunction),
  );
  assert!(!config_ptr.is_null());

  unsafe {
    bootstrap::envoy_dynamic_module_on_bootstrap_extension_http_callout_done(
      std::ptr::null_mut(),
      config_ptr,
      1,
      abi::envoy_dynamic_module_type_http_callout_result::Success,
      std::ptr::null(),
      0,
      std::ptr::null(),
      0,
    );
    envoy_dynamic_module_on_bootstrap_extension_config_destroy(config_ptr);
  }

  assert!(GOT_NONE_HEADERS.load(std::sync::atomic::Ordering::SeqCst));
  assert!(GOT_NONE_BODY.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_cluster_callout_done_with_null_buffers_yields_none() {
  use cluster::{Cluster, ClusterLb, EnvoyCluster, EnvoyClusterLoadBalancer};

  static GOT_NONE_HEADERS: AtomicBool = AtomicBool::new(false);
  static GOT_NONE_BODY: AtomicBool = AtomicBool::new(false);

  struct TestCluster;
  impl Cluster for TestCluster {
    fn on_init(&self, _envoy_cluster: &dyn EnvoyCluster) {}
    fn new_load_balancer(
      &self,
      _envoy_lb: &dyn EnvoyClusterLoadBalancer,
    ) -> Option<Box<dyn ClusterLb>> {
      unimplemented!("not exercised by this test")
    }

    fn on_http_callout_done(
      &self,
      _envoy_cluster: &dyn EnvoyCluster,
      _callout_id: u64,
      _result: abi::envoy_dynamic_module_type_http_callout_result,
      response_headers: Option<&[(EnvoyBuffer, EnvoyBuffer)]>,
      response_body: Option<&[EnvoyBuffer]>,
    ) {
      if response_headers.is_none() {
        GOT_NONE_HEADERS.store(true, std::sync::atomic::Ordering::SeqCst);
      }
      if response_body.is_none() {
        GOT_NONE_BODY.store(true, std::sync::atomic::Ordering::SeqCst);
      }
    }
  }

  // Construct the cluster_module_ptr directly without going through the factory chain;
  // the FFI entry only requires a `*mut Box<dyn Cluster>`, which is what the SDK's
  // `wrap_into_c_void_ptr!` produces internally.
  let test_cluster: Box<dyn Cluster> = Box::new(TestCluster);
  let cluster_ptr =
    Box::into_raw(Box::new(test_cluster)) as abi::envoy_dynamic_module_type_cluster_module_ptr;
  let cluster_envoy_ptr = std::ptr::null_mut::<std::os::raw::c_void>()
    as abi::envoy_dynamic_module_type_cluster_envoy_ptr;

  unsafe {
    cluster::envoy_dynamic_module_on_cluster_http_callout_done(
      cluster_envoy_ptr,
      cluster_ptr,
      1,
      abi::envoy_dynamic_module_type_http_callout_result::Success,
      std::ptr::null(),
      0,
      std::ptr::null(),
      0,
    );

    drop(Box::from_raw(cluster_ptr as *mut Box<dyn Cluster>));
  }

  assert!(GOT_NONE_HEADERS.load(std::sync::atomic::Ordering::SeqCst));
  assert!(GOT_NONE_BODY.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
// Envoy runs `on_worker_event` and `new_load_balancer` on worker threads while a main thread hook
// of the same cluster is running, so two threads then hold a reference to the module cluster at
// once. The main thread hooks therefore take a shared reference, and the cluster keeps what they
// change behind a lock. The trait signature is what keeps this sound, so a hook that takes
// `&mut self` again fails to compile here. Miri's default aliasing model reports undefined behavior
// for the same overlap on the original `&mut self` signature, and none here.
fn test_cluster_main_thread_hooks_overlap_worker_hooks() {
  use cluster::{Cluster, ClusterLb, EnvoyCluster, EnvoyClusterLoadBalancer};

  // The hooks below get a null Envoy pointer, so the cluster must never call back into Envoy.
  struct OverlapCluster {
    // The main thread hook and the worker meet here once when the hook is running and once when
    // the worker's hooks returned.
    overlap: std::sync::Arc<std::sync::Barrier>,
    calls: std::sync::Arc<std::sync::Mutex<Vec<&'static str>>>,
  }
  impl OverlapCluster {
    fn record(&self, call: &'static str) {
      self.calls.lock().unwrap().push(call);
    }

    fn run_main_thread_hook(&self, start: &'static str, end: &'static str) {
      self.record(start);
      self.overlap.wait();
      self.overlap.wait();
      self.record(end);
    }
  }
  impl Cluster for OverlapCluster {
    fn on_init(&self, _envoy_cluster: &dyn EnvoyCluster) {
      self.run_main_thread_hook("on_init start", "on_init end");
    }

    fn new_load_balancer(
      &self,
      _envoy_lb: &dyn EnvoyClusterLoadBalancer,
    ) -> Option<Box<dyn ClusterLb>> {
      self.record("new_load_balancer");
      None
    }

    fn on_worker_event(&self, _envoy_cluster: &dyn EnvoyCluster, _event_id: u64) {
      self.record("on_worker_event");
    }

    fn on_drain_started(&self, _envoy_cluster: &dyn EnvoyCluster) {
      self.run_main_thread_hook("on_drain_started start", "on_drain_started end");
    }

    fn on_shutdown(&self, _envoy_cluster: &dyn EnvoyCluster, completion: CompletionCallback) {
      self.run_main_thread_hook("on_shutdown start", "on_shutdown end");
      completion.done();
    }

    fn on_http_callout_done(
      &self,
      _envoy_cluster: &dyn EnvoyCluster,
      _callout_id: u64,
      _result: abi::envoy_dynamic_module_type_http_callout_result,
      _response_headers: Option<&[(EnvoyBuffer, EnvoyBuffer)]>,
      _response_body: Option<&[EnvoyBuffer]>,
    ) {
      self.run_main_thread_hook("on_http_callout_done start", "on_http_callout_done end");
    }
  }

  const MAIN_THREAD_HOOKS: usize = 4;
  let overlap = std::sync::Arc::new(std::sync::Barrier::new(2));
  let calls = std::sync::Arc::new(std::sync::Mutex::new(Vec::new()));
  let overlap_cluster: Box<dyn Cluster> = Box::new(OverlapCluster {
    overlap: overlap.clone(),
    calls: calls.clone(),
  });
  let cluster_ptr =
    Box::into_raw(Box::new(overlap_cluster)) as abi::envoy_dynamic_module_type_cluster_module_ptr;

  let worker_cluster_ptr = cluster_ptr as usize;
  let worker = std::thread::spawn(move || {
    let cluster_ptr = worker_cluster_ptr as abi::envoy_dynamic_module_type_cluster_module_ptr;
    // An assertion that failed here would leave the main thread hook waiting for this thread, so
    // the test checks the results after it joined.
    let mut no_load_balancer = Vec::new();
    for _ in 0 .. MAIN_THREAD_HOOKS {
      overlap.wait();
      unsafe {
        cluster::envoy_dynamic_module_on_cluster_worker_event(std::ptr::null_mut(), cluster_ptr, 1);
        no_load_balancer.push(
          cluster::envoy_dynamic_module_on_cluster_lb_new(cluster_ptr, std::ptr::null_mut())
            .is_null(),
        );
      }
      overlap.wait();
    }
    no_load_balancer
  });

  unsafe {
    cluster::envoy_dynamic_module_on_cluster_init(std::ptr::null_mut(), cluster_ptr);
    cluster::envoy_dynamic_module_on_cluster_http_callout_done(
      std::ptr::null_mut(),
      cluster_ptr,
      1,
      abi::envoy_dynamic_module_type_http_callout_result::Success,
      std::ptr::null(),
      0,
      std::ptr::null(),
      0,
    );
    cluster::envoy_dynamic_module_on_cluster_drain_started(std::ptr::null_mut(), cluster_ptr);
    cluster::envoy_dynamic_module_on_cluster_shutdown(
      std::ptr::null_mut(),
      cluster_ptr,
      None,
      std::ptr::null_mut(),
    );
  }
  let no_load_balancer = worker.join().unwrap();
  unsafe {
    cluster::envoy_dynamic_module_on_cluster_destroy(cluster_ptr);
  }

  assert_eq!(no_load_balancer, [true; MAIN_THREAD_HOOKS]);

  assert_eq!(
    *calls.lock().unwrap(),
    [
      "on_init start",
      "on_worker_event",
      "new_load_balancer",
      "on_init end",
      "on_http_callout_done start",
      "on_worker_event",
      "new_load_balancer",
      "on_http_callout_done end",
      "on_drain_started start",
      "on_worker_event",
      "new_load_balancer",
      "on_drain_started end",
      "on_shutdown start",
      "on_worker_event",
      "new_load_balancer",
      "on_shutdown end",
    ]
  );
}

#[test]
// Envoy calls `new_load_balancer` on a cluster from inside its `on_server_initialized` hook when
// the module removes the last hosts that wait for their first health check, since that finishes
// warming the cluster. Both trampolines then hold a reference to the same module cluster at once,
// so the hook takes a shared reference. Miri's default aliasing model reports undefined behavior
// for the same nesting on the original `&mut self` signature, and none here.
fn test_cluster_load_balancer_created_from_server_initialized_hook() {
  use cluster::{Cluster, ClusterLb, EnvoyCluster, EnvoyClusterLoadBalancer};

  thread_local! {
    static CLUSTER_PTR: std::cell::Cell<abi::envoy_dynamic_module_type_cluster_module_ptr> =
      const { std::cell::Cell::new(std::ptr::null()) };
  }

  // The hooks below get a null Envoy pointer, so the cluster must never call back into Envoy.
  struct NestedCluster {
    calls: std::sync::Arc<std::sync::Mutex<Vec<&'static str>>>,
  }
  impl Cluster for NestedCluster {
    fn on_init(&self, _envoy_cluster: &dyn EnvoyCluster) {}

    fn new_load_balancer(
      &self,
      _envoy_lb: &dyn EnvoyClusterLoadBalancer,
    ) -> Option<Box<dyn ClusterLb>> {
      self.calls.lock().unwrap().push("new_load_balancer");
      None
    }

    fn on_server_initialized(&self, _envoy_cluster: &dyn EnvoyCluster) {
      self
        .calls
        .lock()
        .unwrap()
        .push("on_server_initialized start");
      // Envoy's re-entry, as `remove_hosts` triggers it through the health checker.
      unsafe {
        cluster::envoy_dynamic_module_on_cluster_lb_new(
          CLUSTER_PTR.with(std::cell::Cell::get),
          std::ptr::null_mut(),
        );
      }
      self.calls.lock().unwrap().push("on_server_initialized end");
    }
  }

  let calls = std::sync::Arc::new(std::sync::Mutex::new(Vec::new()));
  let nested_cluster: Box<dyn Cluster> = Box::new(NestedCluster {
    calls: calls.clone(),
  });
  let cluster_ptr =
    Box::into_raw(Box::new(nested_cluster)) as abi::envoy_dynamic_module_type_cluster_module_ptr;
  CLUSTER_PTR.with(|ptr| ptr.set(cluster_ptr));

  unsafe {
    cluster::envoy_dynamic_module_on_cluster_server_initialized(std::ptr::null_mut(), cluster_ptr);
    cluster::envoy_dynamic_module_on_cluster_destroy(cluster_ptr);
  }

  assert_eq!(
    *calls.lock().unwrap(),
    [
      "on_server_initialized start",
      "new_load_balancer",
      "on_server_initialized end",
    ]
  );
}

// =============================================================================
// Matcher Header Retrieval FFI stubs and tests.
// =============================================================================

const MOCK_MATCHER_HEADERS: [(&[u8], &[u8]); 2] =
  [(b":path", b"/index"), (b"content-type", b"text/plain")];

// The size stub derives its count from the fixture so it can never disagree with the number of
// entries the fill stub writes.
static MOCK_MATCHER_MAP_EMPTY: AtomicBool = AtomicBool::new(false);
static MOCK_MATCHER_FILL_SUCCEEDS: AtomicBool = AtomicBool::new(true);

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_matcher_get_headers_size(
  _matcher_input_envoy_ptr: abi::envoy_dynamic_module_type_matcher_input_envoy_ptr,
  _header_type: abi::envoy_dynamic_module_type_http_header_type,
) -> usize {
  if MOCK_MATCHER_MAP_EMPTY.load(std::sync::atomic::Ordering::SeqCst) {
    0
  } else {
    MOCK_MATCHER_HEADERS.len()
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_matcher_get_headers(
  _matcher_input_envoy_ptr: abi::envoy_dynamic_module_type_matcher_input_envoy_ptr,
  _header_type: abi::envoy_dynamic_module_type_http_header_type,
  result_headers: *mut abi::envoy_dynamic_module_type_envoy_http_header,
) -> bool {
  if !MOCK_MATCHER_FILL_SUCCEEDS.load(std::sync::atomic::Ordering::SeqCst) {
    return false;
  }
  // An empty header map is filled successfully with no entries, as Envoy does.
  let count = if MOCK_MATCHER_MAP_EMPTY.load(std::sync::atomic::Ordering::SeqCst) {
    0
  } else {
    MOCK_MATCHER_HEADERS.len()
  };
  for (i, (key, value)) in MOCK_MATCHER_HEADERS.iter().take(count).enumerate() {
    unsafe {
      *result_headers.add(i) = abi::envoy_dynamic_module_type_envoy_http_header {
        key_ptr: key.as_ptr() as *mut _,
        key_length: key.len(),
        value_ptr: value.as_ptr() as *mut _,
        value_length: value.len(),
      };
    }
  }
  true
}

// Records whether the panic barrier reported a matcher error, so the barrier test below can assert
// the reporting callback ran.
static MATCHER_SET_ERROR_CALLED: AtomicBool = AtomicBool::new(false);

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_matcher_set_error(
  _matcher_input_envoy_ptr: abi::envoy_dynamic_module_type_matcher_input_envoy_ptr,
) {
  MATCHER_SET_ERROR_CALLED.store(true, std::sync::atomic::Ordering::SeqCst);
}

// A matcher whose match hook panics, used to exercise the panic barrier that declare_matcher!
// generates.
struct PanicMatcherConfig;

impl crate::matcher::MatcherConfig for PanicMatcherConfig {
  fn new(_name: &str, _config: &[u8]) -> Result<Self, String> {
    Ok(Self)
  }

  fn on_matcher_match(&self, _ctx: &crate::matcher::MatchContext) -> bool {
    panic!("matcher hook panicked on purpose");
  }
}

crate::declare_matcher!(PanicMatcherConfig);

#[test]
fn test_matcher_panic_reports_error_and_returns_false() {
  use std::sync::atomic::Ordering;
  MATCHER_SET_ERROR_CALLED.store(false, Ordering::SeqCst);

  let empty = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: std::ptr::null_mut(),
    length: 0,
  };
  let config = envoy_dynamic_module_on_matcher_config_new(std::ptr::null_mut(), empty, empty);
  assert!(!config.is_null());

  // The hook panics, so the barrier must report the error and return false rather than unwind.
  let matched = envoy_dynamic_module_on_matcher_match(config, std::ptr::null_mut());
  assert!(!matched);
  assert!(MATCHER_SET_ERROR_CALLED.load(Ordering::SeqCst));

  envoy_dynamic_module_on_matcher_config_destroy(config);
}

#[test]
fn test_matcher_get_all_headers() {
  let ctx = crate::matcher::MatchContext::new(std::ptr::null_mut());

  // A populated map yields every key-value pair in fill order.
  MOCK_MATCHER_MAP_EMPTY.store(false, std::sync::atomic::Ordering::SeqCst);
  MOCK_MATCHER_FILL_SUCCEEDS.store(true, std::sync::atomic::Ordering::SeqCst);
  let headers = ctx.get_all_headers(abi::envoy_dynamic_module_type_http_header_type::RequestHeader);
  assert_eq!(2, headers.len());
  assert_eq!(headers[0].0, b":path");
  assert_eq!(headers[0].1, b"/index");
  assert_eq!(headers[1].0, b"content-type");
  assert_eq!(headers[1].1, b"text/plain");

  // An empty map yields an empty vector.
  MOCK_MATCHER_MAP_EMPTY.store(true, std::sync::atomic::Ordering::SeqCst);
  assert!(ctx
    .get_all_headers(abi::envoy_dynamic_module_type_http_header_type::RequestHeader)
    .is_empty());

  // A failed fill yields an empty vector rather than exposing the uninitialized capacity.
  MOCK_MATCHER_MAP_EMPTY.store(false, std::sync::atomic::Ordering::SeqCst);
  MOCK_MATCHER_FILL_SUCCEEDS.store(false, std::sync::atomic::Ordering::SeqCst);
  assert!(ctx
    .get_all_headers(abi::envoy_dynamic_module_type_http_header_type::RequestHeader)
    .is_empty());
}

// =============================================================================
// Matcher Data Input FFI stubs and tests.
// =============================================================================

// Controls whether the data input header lookup stub reports the header as present.
thread_local! {
  // Per thread, so tests running in parallel do not see each other's stub header.
  static STUB_DATA_INPUT_HEADER_PRESENT: std::cell::Cell<bool> =
    const { std::cell::Cell::new(true) };
}
// Canned request header value returned by the data input header lookup stub.
const STUB_DATA_INPUT_HEADER_VALUE: &[u8] = b"cluster_0";

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_matcher_data_input_get_header_value(
  _data_input_envoy_ptr: abi::envoy_dynamic_module_type_matcher_data_input_envoy_ptr,
  _header_type: abi::envoy_dynamic_module_type_http_header_type,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
  _index: usize,
  total_count_out: *mut usize,
) -> bool {
  if !STUB_DATA_INPUT_HEADER_PRESENT.get() {
    if !total_count_out.is_null() {
      unsafe { *total_count_out = 0 };
    }
    return false;
  }
  if !total_count_out.is_null() {
    unsafe { *total_count_out = 1 };
  }
  unsafe {
    *result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: STUB_DATA_INPUT_HEADER_VALUE.as_ptr() as *mut _,
      length: STUB_DATA_INPUT_HEADER_VALUE.len(),
    };
  }
  true
}

thread_local! {
  // Captures the value the module hands back through set_result so tests can assert on it. Per
  // thread, so tests running in parallel do not see each other's result.
  static CAPTURED_DATA_INPUT_RESULT: std::cell::RefCell<Vec<u8>> =
    const { std::cell::RefCell::new(Vec::new()) };
  static DATA_INPUT_RESULT_SET: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_matcher_data_input_set_result(
  _data_input_envoy_ptr: abi::envoy_dynamic_module_type_matcher_data_input_envoy_ptr,
  result: abi::envoy_dynamic_module_type_module_buffer,
) {
  let bytes =
    unsafe { crate::ffi_helpers::slice_from_raw_or_empty(result.ptr as *const u8, result.length) };
  CAPTURED_DATA_INPUT_RESULT.set(bytes.to_vec());
  DATA_INPUT_RESULT_SET.set(true);
}

// Test data input that echoes the request header named by its config bytes.
struct TestStringDataInput {
  header: String,
}

impl crate::matcher_data_input::MatcherDataInput for TestStringDataInput {
  fn new(_name: &str, config: &[u8]) -> Result<Self, String> {
    if config.is_empty() {
      return Err("a header name is required".to_string());
    }
    Ok(Self {
      header: String::from_utf8_lossy(config).to_string(),
    })
  }

  fn get(&self, ctx: &crate::matcher_data_input::DataInputContext) -> Option<Vec<u8>> {
    // The sentinel header name drives the fail-closed panic path in a test.
    if self.header == "panic" {
      panic!("test panic in data input get");
    }
    ctx.get_request_header(&self.header).map(<[u8]>::to_vec)
  }
}

declare_matcher_data_input!(TestStringDataInput);

#[test]
fn test_matcher_data_input_context_reads_header() {
  let ctx = crate::matcher_data_input::DataInputContext::new(std::ptr::null_mut());

  STUB_DATA_INPUT_HEADER_PRESENT.set(true);
  assert_eq!(
    ctx.get_request_header("x-route"),
    Some(STUB_DATA_INPUT_HEADER_VALUE)
  );

  // Response header and response trailer lookups reach the same callback.
  assert_eq!(
    ctx.get_response_header("x-route"),
    Some(STUB_DATA_INPUT_HEADER_VALUE)
  );
  assert_eq!(
    ctx.get_response_trailer("x-route"),
    Some(STUB_DATA_INPUT_HEADER_VALUE)
  );

  // An absent header is reported as None.
  STUB_DATA_INPUT_HEADER_PRESENT.set(false);
  assert_eq!(ctx.get_request_header("x-route"), None);
}

#[test]
fn test_matcher_data_input_hooks() {
  let name = b"test";
  let name_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: name.as_ptr() as *mut _,
    length: name.len(),
  };

  // config_new rejects an empty config by returning null.
  let empty_config = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: std::ptr::null_mut(),
    length: 0,
  };
  let null_config = envoy_dynamic_module_on_matcher_data_input_config_new(
    std::ptr::null_mut(),
    name_buf,
    empty_config,
  );
  assert!(null_config.is_null());

  // config_new succeeds when a header name is provided.
  let header_name = b"x-route";
  let config_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: header_name.as_ptr() as *mut _,
    length: header_name.len(),
  };
  let config_ptr = envoy_dynamic_module_on_matcher_data_input_config_new(
    std::ptr::null_mut(),
    name_buf,
    config_buf,
  );
  assert!(!config_ptr.is_null());

  // A present header is handed back through set_result.
  STUB_DATA_INPUT_HEADER_PRESENT.set(true);
  DATA_INPUT_RESULT_SET.set(false);
  envoy_dynamic_module_on_matcher_data_input_get(config_ptr, std::ptr::null_mut());
  assert!(DATA_INPUT_RESULT_SET.get());
  assert_eq!(
    CAPTURED_DATA_INPUT_RESULT.take(),
    STUB_DATA_INPUT_HEADER_VALUE
  );

  // An absent header leaves the result unset, so the input has no value.
  STUB_DATA_INPUT_HEADER_PRESENT.set(false);
  DATA_INPUT_RESULT_SET.set(false);
  envoy_dynamic_module_on_matcher_data_input_get(config_ptr, std::ptr::null_mut());
  assert!(!DATA_INPUT_RESULT_SET.get());

  envoy_dynamic_module_on_matcher_data_input_config_destroy(config_ptr);
}

#[test]
fn test_matcher_data_input_get_recovers_from_panic() {
  let name = b"test";
  let name_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: name.as_ptr() as *mut _,
    length: name.len(),
  };
  // The config selects the header name "panic", which makes the test get() panic.
  let panic_header = b"panic";
  let config_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: panic_header.as_ptr() as *mut _,
    length: panic_header.len(),
  };
  let config_ptr = envoy_dynamic_module_on_matcher_data_input_config_new(
    std::ptr::null_mut(),
    name_buf,
    config_buf,
  );
  assert!(!config_ptr.is_null());

  // A panic in get() is caught and no result is set, so the input has no value.
  DATA_INPUT_RESULT_SET.set(false);
  envoy_dynamic_module_on_matcher_data_input_get(config_ptr, std::ptr::null_mut());
  assert!(!DATA_INPUT_RESULT_SET.get());

  envoy_dynamic_module_on_matcher_data_input_config_destroy(config_ptr);
}

// =============================================================================
// Stats Sink unit tests
// =============================================================================

// Canned snapshot data returned by the stubbed snapshot callbacks below.
const STUB_COUNTERS: [(&str, u64, u64); 2] = [("counter_0", 10, 5), ("counter_1", 20, 0)];
const STUB_GAUGES: [(&str, u64); 1] = [("gauge_0", 42)];
const STUB_TEXT_READOUTS: [(&str, &str); 1] = [("text_0", "value_0")];
// name, sample_count, sample_sum, then the (upper_bound, cumulative_count) buckets.
const STUB_HISTOGRAM_NAME: &str = "http.ingress_http.downstream_rq_time";
const STUB_HISTOGRAM_SAMPLE_COUNT: u64 = 7;
const STUB_HISTOGRAM_SAMPLE_SUM: f64 = 123.5;
const STUB_HISTOGRAM_BUCKETS: [(f64, u64); 3] = [(1.0, 2), (5.0, 5), (10.0, 7)];
const STUB_HISTOGRAM_TAG_EXTRACTED_NAME: &str = "http.downstream_rq_time";
const STUB_HISTOGRAM_TAGS: [(&str, &str); 2] = [
  ("envoy.http_conn_manager_prefix", "ingress_http"),
  ("custom.tag", "quoted\"value\\\n"),
];

// Tag-extracted names and tags, indexed to match STUB_COUNTERS. counter_0 carries two tags,
// counter_1 carries none, exercising both the empty and multi-tag paths.
const STUB_COUNTER_TAG_EXTRACTED_NAMES: [&str; 2] = ["cluster.rq_total", "counter_1"];
const STUB_COUNTER_TAGS: [&[(&str, &str)]; 2] = [
  &[
    ("envoy.cluster_name", "foo"),
    ("envoy.response_code", "200"),
  ],
  &[],
];

// Tag data for the single stub gauge and text readout, matching STUB_GAUGES / STUB_TEXT_READOUTS.
// Both carry one tag so the gauge and text-readout tag wrappers are exercised distinctly from the
// counter ones, guarding against a wrapper wired to the wrong ABI callback.
const STUB_GAUGE_TAG_EXTRACTED_NAMES: [&str; 1] = ["cluster.cx_active"];
const STUB_GAUGE_TAGS: [&[(&str, &str)]; 1] = [&[("envoy.cluster_name", "bar")]];
const STUB_TEXT_READOUT_TAG_EXTRACTED_NAMES: [&str; 1] = ["control_plane.identifier"];
const STUB_TEXT_READOUT_TAGS: [&[(&str, &str)]; 1] = [&[("envoy.control_plane", "xds")]];

// Counts stub_write invocations on the calling thread so tests can assert the grow-and-retry
// behavior (each ABI getter call writes its name once, plus a value for text readouts). It is
// thread-local so it stays correct even if tests run in parallel.
thread_local! {
  static STUB_WRITE_CALLS: std::cell::Cell<usize> = const { std::cell::Cell::new(0) };
}

fn reset_stub_write_calls() {
  STUB_WRITE_CALLS.with(|c| c.set(0));
}

fn stub_write_calls() -> usize {
  STUB_WRITE_CALLS.with(|c| c.get())
}

// Mirrors Envoy's snprintf-style name writer. It copies up to `capacity` bytes with no null
// terminator and reports the full source length, exercising the SDK's grow-and-retry path.
//
// # Safety
// `buffer` must point to at least `capacity` writable bytes and `size_out` must be valid.
unsafe fn stub_write(
  src: &str,
  buffer: *mut std::ffi::c_char,
  capacity: usize,
  size_out: *mut usize,
) {
  STUB_WRITE_CALLS.with(|c| c.set(c.get() + 1));
  let bytes = src.as_bytes();
  let copy = bytes.len().min(capacity);
  if copy > 0 {
    std::ptr::copy_nonoverlapping(bytes.as_ptr(), buffer as *mut u8, copy);
  }
  *size_out = bytes.len();
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_count(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
) -> usize {
  STUB_COUNTERS.len()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_counter(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  index: usize,
  name_buffer: *mut std::ffi::c_char,
  name_buffer_capacity: usize,
  name_size: *mut usize,
  value_out: *mut u64,
  delta_out: *mut u64,
) -> bool {
  if index >= STUB_COUNTERS.len() {
    return false;
  }
  let (name, value, delta) = STUB_COUNTERS[index];
  unsafe {
    stub_write(name, name_buffer, name_buffer_capacity, name_size);
    *value_out = value;
    *delta_out = delta;
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_extracted_name(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  index: usize,
  name_buffer: *mut std::ffi::c_char,
  name_buffer_capacity: usize,
  name_size: *mut usize,
) -> bool {
  if index >= STUB_COUNTER_TAG_EXTRACTED_NAMES.len() {
    return false;
  }
  unsafe {
    stub_write(
      STUB_COUNTER_TAG_EXTRACTED_NAMES[index],
      name_buffer,
      name_buffer_capacity,
      name_size,
    );
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_count(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  index: usize,
  tag_count: *mut usize,
) -> bool {
  if index >= STUB_COUNTER_TAGS.len() {
    return false;
  }
  unsafe {
    *tag_count = STUB_COUNTER_TAGS[index].len();
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  index: usize,
  tag_index: usize,
  name_buffer: *mut std::ffi::c_char,
  name_buffer_capacity: usize,
  name_size: *mut usize,
  value_buffer: *mut std::ffi::c_char,
  value_buffer_capacity: usize,
  value_size: *mut usize,
) -> bool {
  if index >= STUB_COUNTER_TAGS.len() || tag_index >= STUB_COUNTER_TAGS[index].len() {
    return false;
  }
  let (name, value) = STUB_COUNTER_TAGS[index][tag_index];
  unsafe {
    stub_write(name, name_buffer, name_buffer_capacity, name_size);
    stub_write(value, value_buffer, value_buffer_capacity, value_size);
  }
  true
}

// The gauge and text-readout tag callbacks share the counter tag code paths, but each stub serves
// its own canned data so the corresponding SDK wrappers are exercised distinctly.
#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_tag_extracted_name(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  index: usize,
  name_buffer: *mut std::ffi::c_char,
  name_buffer_capacity: usize,
  name_size: *mut usize,
) -> bool {
  if index >= STUB_GAUGE_TAG_EXTRACTED_NAMES.len() {
    return false;
  }
  unsafe {
    stub_write(
      STUB_GAUGE_TAG_EXTRACTED_NAMES[index],
      name_buffer,
      name_buffer_capacity,
      name_size,
    );
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_tag_count(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  index: usize,
  tag_count: *mut usize,
) -> bool {
  if index >= STUB_GAUGE_TAGS.len() {
    return false;
  }
  unsafe { *tag_count = STUB_GAUGE_TAGS[index].len() };
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_tag(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  index: usize,
  tag_index: usize,
  name_buffer: *mut std::ffi::c_char,
  name_buffer_capacity: usize,
  name_size: *mut usize,
  value_buffer: *mut std::ffi::c_char,
  value_buffer_capacity: usize,
  value_size: *mut usize,
) -> bool {
  if index >= STUB_GAUGE_TAGS.len() || tag_index >= STUB_GAUGE_TAGS[index].len() {
    return false;
  }
  let (name, value) = STUB_GAUGE_TAGS[index][tag_index];
  unsafe {
    stub_write(name, name_buffer, name_buffer_capacity, name_size);
    stub_write(value, value_buffer, value_buffer_capacity, value_size);
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_tag_extracted_name(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  index: usize,
  name_buffer: *mut std::ffi::c_char,
  name_buffer_capacity: usize,
  name_size: *mut usize,
) -> bool {
  if index >= STUB_TEXT_READOUT_TAG_EXTRACTED_NAMES.len() {
    return false;
  }
  unsafe {
    stub_write(
      STUB_TEXT_READOUT_TAG_EXTRACTED_NAMES[index],
      name_buffer,
      name_buffer_capacity,
      name_size,
    );
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_tag_count(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  index: usize,
  tag_count: *mut usize,
) -> bool {
  if index >= STUB_TEXT_READOUT_TAGS.len() {
    return false;
  }
  unsafe { *tag_count = STUB_TEXT_READOUT_TAGS[index].len() };
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_tag(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  index: usize,
  tag_index: usize,
  name_buffer: *mut std::ffi::c_char,
  name_buffer_capacity: usize,
  name_size: *mut usize,
  value_buffer: *mut std::ffi::c_char,
  value_buffer_capacity: usize,
  value_size: *mut usize,
) -> bool {
  if index >= STUB_TEXT_READOUT_TAGS.len() || tag_index >= STUB_TEXT_READOUT_TAGS[index].len() {
    return false;
  }
  let (name, value) = STUB_TEXT_READOUT_TAGS[index][tag_index];
  unsafe {
    stub_write(name, name_buffer, name_buffer_capacity, name_size);
    stub_write(value, value_buffer, value_buffer_capacity, value_size);
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_count(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
) -> usize {
  STUB_GAUGES.len()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  index: usize,
  name_buffer: *mut std::ffi::c_char,
  name_buffer_capacity: usize,
  name_size: *mut usize,
  value_out: *mut u64,
) -> bool {
  if index >= STUB_GAUGES.len() {
    return false;
  }
  let (name, value) = STUB_GAUGES[index];
  unsafe {
    stub_write(name, name_buffer, name_buffer_capacity, name_size);
    *value_out = value;
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_count(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
) -> usize {
  STUB_TEXT_READOUTS.len()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  index: usize,
  name_buffer: *mut std::ffi::c_char,
  name_buffer_capacity: usize,
  name_size: *mut usize,
  value_buffer: *mut std::ffi::c_char,
  value_buffer_capacity: usize,
  value_size: *mut usize,
) -> bool {
  if index >= STUB_TEXT_READOUTS.len() {
    return false;
  }
  let (name, value) = STUB_TEXT_READOUTS[index];
  unsafe {
    stub_write(name, name_buffer, name_buffer_capacity, name_size);
    stub_write(value, value_buffer, value_buffer_capacity, value_size);
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_count(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
) -> usize {
  1
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  index: usize,
  name_buffer: *mut std::ffi::c_char,
  name_buffer_capacity: usize,
  name_size: *mut usize,
  sample_count_out: *mut u64,
  sample_sum_out: *mut f64,
) -> bool {
  if index != 0 {
    return false;
  }
  unsafe {
    stub_write(
      STUB_HISTOGRAM_NAME,
      name_buffer,
      name_buffer_capacity,
      name_size,
    );
    *sample_count_out = STUB_HISTOGRAM_SAMPLE_COUNT;
    *sample_sum_out = STUB_HISTOGRAM_SAMPLE_SUM;
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag_extracted_name(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  index: usize,
  name_buffer: *mut std::ffi::c_char,
  name_buffer_capacity: usize,
  name_size: *mut usize,
) -> bool {
  if index != 0 {
    return false;
  }
  unsafe {
    stub_write(
      STUB_HISTOGRAM_TAG_EXTRACTED_NAME,
      name_buffer,
      name_buffer_capacity,
      name_size,
    );
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag_count(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  index: usize,
  tag_count: *mut usize,
) -> bool {
  if index != 0 {
    return false;
  }
  unsafe { *tag_count = STUB_HISTOGRAM_TAGS.len() };
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  index: usize,
  tag_index: usize,
  name_buffer: *mut std::ffi::c_char,
  name_buffer_capacity: usize,
  name_size: *mut usize,
  value_buffer: *mut std::ffi::c_char,
  value_buffer_capacity: usize,
  value_size: *mut usize,
) -> bool {
  if index != 0 || tag_index >= STUB_HISTOGRAM_TAGS.len() {
    return false;
  }
  let (name, value) = STUB_HISTOGRAM_TAGS[tag_index];
  unsafe {
    stub_write(name, name_buffer, name_buffer_capacity, name_size);
    stub_write(value, value_buffer, value_buffer_capacity, value_size);
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_bucket_count(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  histogram_index: usize,
) -> usize {
  if histogram_index != 0 {
    return 0;
  }
  STUB_HISTOGRAM_BUCKETS.len()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_bucket(
  _snapshot: abi::envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
  histogram_index: usize,
  bucket_index: usize,
  upper_bound_out: *mut f64,
  cumulative_count_out: *mut u64,
) -> bool {
  if histogram_index != 0 || bucket_index >= STUB_HISTOGRAM_BUCKETS.len() {
    return false;
  }
  let (upper_bound, cumulative_count) = STUB_HISTOGRAM_BUCKETS[bucket_index];
  unsafe {
    *upper_bound_out = upper_bound;
    *cumulative_count_out = cumulative_count;
  }
  true
}

#[test]
fn test_envoy_dynamic_module_on_stat_sink_config_new_impl() {
  struct TestStatSink;
  impl stats_sink::StatSink for TestStatSink {
    fn on_flush(&self, _snapshot: &stats_sink::MetricSnapshot<'_>) {}
    fn on_histogram_complete(&self, _name: EnvoyBuffer<'_>, _value: u64) {}
  }

  let mut envoy_config = stats_sink::EnvoyStatSinkConfig::new(std::ptr::null_mut());
  let mut new_fn: NewStatSinkConfigFunction = |_, _, _| Some(Box::new(TestStatSink));
  let result = stats_sink::envoy_dynamic_module_on_stat_sink_config_new_impl(
    "test_sink",
    b"config",
    &mut envoy_config,
    &new_fn,
  );
  assert!(!result.is_null());
  unsafe {
    stats_sink::envoy_dynamic_module_on_stat_sink_config_destroy(result);
  }

  // None should result in a null pointer (for example an unknown sink name).
  new_fn = |_, _, _| None;
  let result = stats_sink::envoy_dynamic_module_on_stat_sink_config_new_impl(
    "test_sink",
    b"config",
    &mut envoy_config,
    &new_fn,
  );
  assert!(result.is_null());
}

#[test]
fn test_envoy_dynamic_module_on_stat_sink_config_destroy() {
  // Ensure the wrapped trait object is dropped exactly once on destroy.
  static DROPPED: AtomicBool = AtomicBool::new(false);
  struct TestStatSink;
  impl stats_sink::StatSink for TestStatSink {
    fn on_flush(&self, _snapshot: &stats_sink::MetricSnapshot<'_>) {}
    fn on_histogram_complete(&self, _name: EnvoyBuffer<'_>, _value: u64) {}
  }
  impl Drop for TestStatSink {
    fn drop(&mut self) {
      DROPPED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let new_fn: NewStatSinkConfigFunction = |_, _, _| Some(Box::new(TestStatSink));
  let mut envoy_config = stats_sink::EnvoyStatSinkConfig::new(std::ptr::null_mut());
  let config_ptr = stats_sink::envoy_dynamic_module_on_stat_sink_config_new_impl(
    "test_sink",
    b"config",
    &mut envoy_config,
    &new_fn,
  );
  assert!(!config_ptr.is_null());
  unsafe {
    stats_sink::envoy_dynamic_module_on_stat_sink_config_destroy(config_ptr);
  }
  assert!(DROPPED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_metric_snapshot_reads_all_entry_types() {
  let mut dummy = 0u8;
  let snapshot = stats_sink::MetricSnapshot::new(&mut dummy as *mut _ as *mut std::ffi::c_void);

  // A single reusable buffer, starting empty, serves every read and is grown by the SDK.
  let mut name = Vec::new();

  assert_eq!(snapshot.counter_count(), 2);
  let counter = snapshot.counter(0, &mut name).unwrap();
  assert_eq!(name.as_slice(), b"counter_0");
  assert_eq!(counter.value, 10);
  assert_eq!(counter.delta, 5);
  let counter = snapshot.counter(1, &mut name).unwrap();
  assert_eq!(name.as_slice(), b"counter_1");
  assert_eq!(counter.value, 20);
  assert_eq!(counter.delta, 0);
  // An out-of-range read returns None and leaves the buffer untouched.
  assert!(snapshot.counter(2, &mut name).is_none());
  assert_eq!(name.as_slice(), b"counter_1");

  assert_eq!(snapshot.gauge_count(), 1);
  let value = snapshot.gauge(0, &mut name).unwrap();
  assert_eq!(name.as_slice(), b"gauge_0");
  assert_eq!(value, 42);
  // An out-of-range read returns None and leaves the buffer untouched.
  assert!(snapshot.gauge(1, &mut name).is_none());
  assert_eq!(name.as_slice(), b"gauge_0");

  assert_eq!(snapshot.text_readout_count(), 1);
  let mut text_value = Vec::new();
  assert!(snapshot.text_readout(0, &mut name, &mut text_value));
  assert_eq!(name.as_slice(), b"text_0");
  assert_eq!(text_value.as_slice(), b"value_0");
  // An out-of-range read returns false and leaves both buffers untouched.
  assert!(!snapshot.text_readout(1, &mut name, &mut text_value));
  assert_eq!(name.as_slice(), b"text_0");
  assert_eq!(text_value.as_slice(), b"value_0");

  assert_eq!(snapshot.histogram_count(), 1);
  let histogram = snapshot.histogram(0, &mut name).unwrap();
  assert_eq!(name.as_slice(), STUB_HISTOGRAM_NAME.as_bytes());
  assert_eq!(histogram.sample_count, 7);
  assert_eq!(histogram.sample_sum, 123.5);
  // An out-of-range read returns None and leaves the buffer untouched.
  assert!(snapshot.histogram(1, &mut name).is_none());
  assert_eq!(name.as_slice(), STUB_HISTOGRAM_NAME.as_bytes());

  // The buckets are cumulative and carry Envoy's resolved upper bounds.
  assert_eq!(snapshot.histogram_bucket_count(0), 3);
  assert_eq!(snapshot.histogram_bucket_count(1), 0);
  assert_eq!(
    snapshot.histogram_bucket(0, 1),
    Some(stats_sink::HistogramBucket {
      upper_bound: 5.0,
      cumulative_count: 5,
    })
  );
  // Out-of-range histogram or bucket index returns None.
  assert!(snapshot.histogram_bucket(0, 3).is_none());
  assert!(snapshot.histogram_bucket(1, 0).is_none());
}

#[test]
fn test_metric_snapshot_reads_tags() {
  let mut dummy = 0u8;
  let snapshot = stats_sink::MetricSnapshot::new(&mut dummy as *mut _ as *mut std::ffi::c_void);

  let mut name = Vec::new();
  let mut value = Vec::new();

  // counter_0: tag-extracted name plus two tags.
  assert!(snapshot.counter_tag_extracted_name(0, &mut name));
  assert_eq!(name.as_slice(), b"cluster.rq_total");
  assert_eq!(snapshot.counter_tag_count(0), Some(2));
  assert!(snapshot.counter_tag(0, 0, &mut name, &mut value));
  assert_eq!(name.as_slice(), b"envoy.cluster_name");
  assert_eq!(value.as_slice(), b"foo");
  assert!(snapshot.counter_tag(0, 1, &mut name, &mut value));
  assert_eq!(name.as_slice(), b"envoy.response_code");
  assert_eq!(value.as_slice(), b"200");

  // counter_1: no tags.
  assert_eq!(snapshot.counter_tag_count(1), Some(0));

  // Out-of-range metric and tag indices return None/false.
  assert_eq!(snapshot.counter_tag_count(2), None);
  assert!(!snapshot.counter_tag(0, 2, &mut name, &mut value));
  assert!(!snapshot.counter_tag(2, 0, &mut name, &mut value));

  // gauge_0: one tag. Exercises the gauge tag wrappers, which are distinct entry points from the
  // counter ones.
  assert!(snapshot.gauge_tag_extracted_name(0, &mut name));
  assert_eq!(name.as_slice(), b"cluster.cx_active");
  assert_eq!(snapshot.gauge_tag_count(0), Some(1));
  assert!(snapshot.gauge_tag(0, 0, &mut name, &mut value));
  assert_eq!(name.as_slice(), b"envoy.cluster_name");
  assert_eq!(value.as_slice(), b"bar");
  assert_eq!(snapshot.gauge_tag_count(1), None);
  assert!(!snapshot.gauge_tag(0, 1, &mut name, &mut value));

  // text_0: one tag. Exercises the text-readout tag wrappers.
  assert!(snapshot.text_readout_tag_extracted_name(0, &mut name));
  assert_eq!(name.as_slice(), b"control_plane.identifier");
  assert_eq!(snapshot.text_readout_tag_count(0), Some(1));
  assert!(snapshot.text_readout_tag(0, 0, &mut name, &mut value));
  assert_eq!(name.as_slice(), b"envoy.control_plane");
  assert_eq!(value.as_slice(), b"xds");
  assert_eq!(snapshot.text_readout_tag_count(1), None);
  assert!(!snapshot.text_readout_tag(0, 1, &mut name, &mut value));
}

#[test]
fn test_metric_snapshot_reads_histogram_tags() {
  let mut dummy = 0u8;
  let snapshot = stats_sink::MetricSnapshot::new(&mut dummy as *mut _ as *mut std::ffi::c_void);
  let mut raw_name = Vec::new();
  let mut name = Vec::new();
  let mut value = Vec::new();

  // Associate the same raw name used by on_histogram_complete with its native decomposition.
  assert!(snapshot.histogram(0, &mut raw_name).is_some());
  assert_eq!(raw_name.as_slice(), b"http.ingress_http.downstream_rq_time");
  reset_stub_write_calls();
  assert!(snapshot.histogram_tag_extracted_name(0, &mut name));
  assert_eq!(name.as_slice(), b"http.downstream_rq_time");
  assert_eq!(stub_write_calls(), 2); // Empty buffer: size query then retry.
  assert_eq!(snapshot.histogram_tag_count(0), Some(2));
  for (index, (expected_name, expected_value)) in STUB_HISTOGRAM_TAGS.iter().enumerate() {
    assert!(snapshot.histogram_tag(0, index, &mut name, &mut value));
    assert_eq!(name.as_slice(), expected_name.as_bytes());
    assert_eq!(value.as_slice(), expected_value.as_bytes());
  }

  // Invalid metric or tag indices must preserve previously read buffers.
  let previous_name = name.clone();
  let previous_value = value.clone();
  assert_eq!(snapshot.histogram_tag_count(1), None);
  assert!(!snapshot.histogram_tag_extracted_name(1, &mut name));
  assert!(!snapshot.histogram_tag(1, 0, &mut name, &mut value));
  assert!(!snapshot.histogram_tag(0, 2, &mut name, &mut value));
  assert_eq!(name, previous_name);
  assert_eq!(value, previous_value);
}

#[test]
fn test_metric_snapshot_histogram_tag_buffers_grow_then_reuse() {
  let mut dummy = 0u8;
  let snapshot = stats_sink::MetricSnapshot::new(&mut dummy as *mut _ as *mut std::ffi::c_void);
  let mut name = Vec::new();
  let mut value = Vec::new();

  reset_stub_write_calls();
  assert!(snapshot.histogram_tag(0, 0, &mut name, &mut value));
  assert_eq!(stub_write_calls(), 4); // Two buffers, each written on query and retry.
  assert_eq!(name.as_slice(), b"envoy.http_conn_manager_prefix");
  assert_eq!(value.as_slice(), b"ingress_http");

  let name_ptr = name.as_ptr();
  let value_ptr = value.as_ptr();
  reset_stub_write_calls();
  assert!(snapshot.histogram_tag(0, 0, &mut name, &mut value));
  assert_eq!(stub_write_calls(), 2); // One call, with no buffer growth.
  assert_eq!(name.as_ptr(), name_ptr);
  assert_eq!(value.as_ptr(), value_ptr);
}

#[test]
fn test_metric_snapshot_reuses_buffer_without_reallocating() {
  let mut dummy = 0u8;
  let snapshot = stats_sink::MetricSnapshot::new(&mut dummy as *mut _ as *mut std::ffi::c_void);

  // A buffer larger than the name is reused in place. Its length is set to the name length, not
  // the capacity, and no reallocation occurs.
  let mut name = Vec::with_capacity(64);
  let ptr_before = name.as_ptr();
  snapshot.counter(0, &mut name).unwrap();
  assert_eq!(name.as_slice(), b"counter_0");
  assert_eq!(name.as_ptr(), ptr_before);
  assert!(name.capacity() >= 64);

  // The next read overwrites the same buffer with a different name.
  snapshot.counter(1, &mut name).unwrap();
  assert_eq!(name.as_slice(), b"counter_1");
  assert_eq!(name.as_ptr(), ptr_before);
}

#[test]
fn test_metric_snapshot_grows_then_reuses_buffer() {
  let mut dummy = 0u8;
  let snapshot = stats_sink::MetricSnapshot::new(&mut dummy as *mut _ as *mut std::ffi::c_void);

  // Starting empty forces a length query (writes nothing) followed by a grow-and-retry, so the
  // getter is invoked twice for the first name.
  let mut name = Vec::new();
  reset_stub_write_calls();
  snapshot.counter(0, &mut name).unwrap();
  assert_eq!(name.as_slice(), b"counter_0");
  assert!(name.capacity() >= b"counter_0".len());
  assert_eq!(stub_write_calls(), 2);

  // The grown buffer is large enough for the next equal-length name, so it is reused in place with
  // a single getter call and no reallocation.
  let ptr_after_grow = name.as_ptr();
  reset_stub_write_calls();
  snapshot.counter(1, &mut name).unwrap();
  assert_eq!(name.as_slice(), b"counter_1");
  assert_eq!(name.as_ptr(), ptr_after_grow);
  assert_eq!(stub_write_calls(), 1);
}

#[test]
fn test_metric_snapshot_text_readout_grows_both_buffers() {
  let mut dummy = 0u8;
  let snapshot = stats_sink::MetricSnapshot::new(&mut dummy as *mut _ as *mut std::ffi::c_void);

  // Both buffers start empty, so the first getter call truncates both. The SDK grows both and
  // retries, giving two getter calls that each write a name and a value, for four stub_write calls.
  let mut name = Vec::new();
  let mut value = Vec::new();
  reset_stub_write_calls();
  assert!(snapshot.text_readout(0, &mut name, &mut value));
  assert_eq!(name.as_slice(), b"text_0");
  assert_eq!(value.as_slice(), b"value_0");
  assert_eq!(stub_write_calls(), 4);
}

#[test]
fn test_metric_snapshot_text_readout_grows_name_only() {
  let mut dummy = 0u8;
  let snapshot = stats_sink::MetricSnapshot::new(&mut dummy as *mut _ as *mut std::ffi::c_void);

  // The name buffer is too small but the value buffer already fits, so only the name is grown and
  // retried. The value buffer keeps its allocation, proving the value side is not regrown.
  let mut name = Vec::with_capacity(2);
  let mut value = Vec::with_capacity(16);
  let value_ptr_before = value.as_ptr();
  reset_stub_write_calls();
  assert!(snapshot.text_readout(0, &mut name, &mut value));
  assert_eq!(name.as_slice(), b"text_0");
  assert_eq!(value.as_slice(), b"value_0");
  assert_eq!(value.as_ptr(), value_ptr_before);
  assert!(name.capacity() >= b"text_0".len());
  assert_eq!(stub_write_calls(), 4);
}

#[test]
fn test_envoy_dynamic_module_on_stat_sink_flush_reads_snapshot() {
  static SEEN_COUNTERS: std::sync::Mutex<Vec<(String, u64, u64)>> =
    std::sync::Mutex::new(Vec::new());
  struct RecordingStatSink;
  impl stats_sink::StatSink for RecordingStatSink {
    fn on_flush(&self, snapshot: &stats_sink::MetricSnapshot<'_>) {
      let mut seen = SEEN_COUNTERS.lock().unwrap();
      let mut name = Vec::new();
      for index in 0 .. snapshot.counter_count() {
        if let Some(counter) = snapshot.counter(index, &mut name) {
          seen.push((
            String::from_utf8_lossy(&name).into_owned(),
            counter.value,
            counter.delta,
          ));
        }
      }
    }
    fn on_histogram_complete(&self, _name: EnvoyBuffer<'_>, _value: u64) {}
  }

  let sink: Box<dyn stats_sink::StatSink> = Box::new(RecordingStatSink);
  let config_ptr = Box::into_raw(Box::new(sink)) as *const std::ffi::c_void;
  let mut dummy = 0u8;
  unsafe {
    stats_sink::envoy_dynamic_module_on_stat_sink_flush(
      config_ptr,
      &mut dummy as *mut _ as *mut std::ffi::c_void,
    );
    stats_sink::envoy_dynamic_module_on_stat_sink_config_destroy(config_ptr);
  }

  let seen = SEEN_COUNTERS.lock().unwrap();
  assert_eq!(
    *seen,
    vec![
      ("counter_0".to_string(), 10, 5),
      ("counter_1".to_string(), 20, 0),
    ]
  );
}

#[test]
fn test_envoy_dynamic_module_on_stat_sink_on_histogram_complete_passes_name_and_value() {
  static SEEN: std::sync::Mutex<Vec<(String, u64)>> = std::sync::Mutex::new(Vec::new());
  struct RecordingStatSink;
  impl stats_sink::StatSink for RecordingStatSink {
    fn on_flush(&self, _snapshot: &stats_sink::MetricSnapshot<'_>) {}
    fn on_histogram_complete(&self, name: EnvoyBuffer<'_>, value: u64) {
      let name = String::from_utf8_lossy(name.as_slice()).into_owned();
      SEEN.lock().unwrap().push((name, value));
    }
  }

  let sink: Box<dyn stats_sink::StatSink> = Box::new(RecordingStatSink);
  let config_ptr = Box::into_raw(Box::new(sink)) as *const std::ffi::c_void;
  let name = "my_histogram";
  let name_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: name.as_ptr() as *const _,
    length: name.len(),
  };
  unsafe {
    stats_sink::envoy_dynamic_module_on_stat_sink_on_histogram_complete(config_ptr, name_buf, 123);
    stats_sink::envoy_dynamic_module_on_stat_sink_config_destroy(config_ptr);
  }

  let seen = SEEN.lock().unwrap();
  assert_eq!(*seen, vec![("my_histogram".to_string(), 123)]);
}

#[test]
fn test_envoy_dynamic_module_on_stat_sink_flush_recovers_from_panic() {
  // A panic in on_flush must be caught at the FFI boundary so it never unwinds into Envoy.
  struct PanicStatSink;
  impl stats_sink::StatSink for PanicStatSink {
    fn on_flush(&self, _snapshot: &stats_sink::MetricSnapshot<'_>) {
      panic!("intentional panic in on_flush");
    }
    fn on_histogram_complete(&self, _name: EnvoyBuffer<'_>, _value: u64) {}
  }

  let sink: Box<dyn stats_sink::StatSink> = Box::new(PanicStatSink);
  let config_ptr = Box::into_raw(Box::new(sink)) as *const std::ffi::c_void;
  let mut dummy = 0u8;
  unsafe {
    stats_sink::envoy_dynamic_module_on_stat_sink_flush(
      config_ptr,
      &mut dummy as *mut _ as *mut std::ffi::c_void,
    );
    stats_sink::envoy_dynamic_module_on_stat_sink_config_destroy(config_ptr);
  }
}

#[test]
fn test_envoy_dynamic_module_on_stat_sink_on_histogram_complete_recovers_from_panic() {
  // on_histogram_complete runs on worker threads, so a panic must be caught at the FFI boundary.
  struct PanicStatSink;
  impl stats_sink::StatSink for PanicStatSink {
    fn on_flush(&self, _snapshot: &stats_sink::MetricSnapshot<'_>) {}
    fn on_histogram_complete(&self, _name: EnvoyBuffer<'_>, _value: u64) {
      panic!("intentional panic in on_histogram_complete");
    }
  }

  let sink: Box<dyn stats_sink::StatSink> = Box::new(PanicStatSink);
  let config_ptr = Box::into_raw(Box::new(sink)) as *const std::ffi::c_void;
  let name = "my_histogram";
  let name_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: name.as_ptr() as *const _,
    length: name.len(),
  };
  unsafe {
    stats_sink::envoy_dynamic_module_on_stat_sink_on_histogram_complete(config_ptr, name_buf, 456);
    stats_sink::envoy_dynamic_module_on_stat_sink_config_destroy(config_ptr);
  }
}

// Recording stubs and shared state for the stats sink gauge and scheduler callbacks. Tests that
// exercise these callbacks must hold STAT_SINK_TEST_LOCK and call reset_stat_sink_stubs() so the
// shared state is deterministic despite the parallel test runner.
static STAT_SINK_TEST_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());
static SS_DEFINE_GAUGE_NAMES: std::sync::Mutex<Vec<String>> = std::sync::Mutex::new(Vec::new());
static SS_SET_GAUGE_CALLS: std::sync::Mutex<Vec<(usize, u64)>> = std::sync::Mutex::new(Vec::new());
static SS_DEFINE_GAUGE_FROZEN: AtomicBool = AtomicBool::new(false);
static SS_SCHEDULER_COMMITS: std::sync::Mutex<Vec<u64>> = std::sync::Mutex::new(Vec::new());
static SS_SCHEDULER_NEW_COUNT: AtomicUsize = AtomicUsize::new(0);
static SS_SCHEDULER_DELETE_COUNT: AtomicUsize = AtomicUsize::new(0);

fn reset_stat_sink_stubs() {
  SS_DEFINE_GAUGE_NAMES.lock().unwrap().clear();
  SS_SET_GAUGE_CALLS.lock().unwrap().clear();
  SS_DEFINE_GAUGE_FROZEN.store(false, std::sync::atomic::Ordering::SeqCst);
  SS_SCHEDULER_COMMITS.lock().unwrap().clear();
  SS_SCHEDULER_NEW_COUNT.store(0, std::sync::atomic::Ordering::SeqCst);
  SS_SCHEDULER_DELETE_COUNT.store(0, std::sync::atomic::Ordering::SeqCst);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_config_define_gauge(
  _config: abi::envoy_dynamic_module_type_stat_sink_config_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
  gauge_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  if SS_DEFINE_GAUGE_FROZEN.load(std::sync::atomic::Ordering::SeqCst) {
    return abi::envoy_dynamic_module_type_metrics_result::Frozen;
  }
  let name = unsafe { std::slice::from_raw_parts(name.ptr as *const u8, name.length) };
  let mut names = SS_DEFINE_GAUGE_NAMES.lock().unwrap();
  names.push(String::from_utf8_lossy(name).into_owned());
  unsafe { *gauge_id_ptr = names.len() }; // 1-based ID, mirroring the host.
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_config_set_gauge(
  _config: abi::envoy_dynamic_module_type_stat_sink_config_envoy_ptr,
  gauge_id: usize,
  value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  let defined = SS_DEFINE_GAUGE_NAMES.lock().unwrap().len();
  if gauge_id == 0 || gauge_id > defined {
    return abi::envoy_dynamic_module_type_metrics_result::MetricNotFound;
  }
  SS_SET_GAUGE_CALLS.lock().unwrap().push((gauge_id, value));
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_config_scheduler_new(
  _config: abi::envoy_dynamic_module_type_stat_sink_config_envoy_ptr,
) -> abi::envoy_dynamic_module_type_stat_sink_config_scheduler_module_ptr {
  SS_SCHEDULER_NEW_COUNT.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
  // Allocate a token so commit and delete receive a real, non-null pointer just like the host.
  Box::into_raw(Box::new(0u8)) as *mut std::ffi::c_void
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_config_scheduler_commit(
  _scheduler: abi::envoy_dynamic_module_type_stat_sink_config_scheduler_module_ptr,
  event_id: u64,
) {
  SS_SCHEDULER_COMMITS.lock().unwrap().push(event_id);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_stat_sink_config_scheduler_delete(
  scheduler: abi::envoy_dynamic_module_type_stat_sink_config_scheduler_module_ptr,
) {
  SS_SCHEDULER_DELETE_COUNT.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
  unsafe { drop(Box::from_raw(scheduler as *mut u8)) };
}

#[test]
fn test_metric_snapshot_to_owned_copies_all_entries() {
  // This drives only the read-only snapshot getter stubs, not the shared SS_* state, so unlike the
  // gauge and scheduler tests below it does not need STAT_SINK_TEST_LOCK.
  let mut dummy = 0u8;
  let snapshot = stats_sink::MetricSnapshot::new(&mut dummy as *mut _ as *mut std::ffi::c_void);
  let owned = snapshot.to_owned();

  assert_eq!(
    owned.counters,
    vec![
      stats_sink::OwnedCounter {
        name: "counter_0".to_string(),
        value: 10,
        delta: 5,
      },
      stats_sink::OwnedCounter {
        name: "counter_1".to_string(),
        value: 20,
        delta: 0,
      },
    ]
  );
  assert_eq!(
    owned.gauges,
    vec![stats_sink::OwnedGauge {
      name: "gauge_0".to_string(),
      value: 42,
    }]
  );
  assert_eq!(
    owned.text_readouts,
    vec![stats_sink::OwnedTextReadout {
      name: "text_0".to_string(),
      value: "value_0".to_string(),
    }]
  );
  assert_eq!(
    owned.histograms,
    vec![stats_sink::OwnedHistogram {
      name: STUB_HISTOGRAM_NAME.to_string(),
      sample_count: 7,
      sample_sum: 123.5,
      buckets: vec![
        stats_sink::HistogramBucket {
          upper_bound: 1.0,
          cumulative_count: 2,
        },
        stats_sink::HistogramBucket {
          upper_bound: 5.0,
          cumulative_count: 5,
        },
        stats_sink::HistogramBucket {
          upper_bound: 10.0,
          cumulative_count: 7,
        },
      ],
    }]
  );

  // The owned snapshot is Send, so it can be moved to another thread for aggregation.
  let handle = std::thread::spawn(move || owned.counters.iter().map(|c| c.value).sum::<u64>());
  assert_eq!(handle.join().unwrap(), 30);
}

#[test]
fn test_envoy_stat_sink_config_define_and_set_gauge() {
  let _guard = STAT_SINK_TEST_LOCK.lock().unwrap();
  reset_stat_sink_stubs();

  let mut config = stats_sink::EnvoyStatSinkConfig::new(std::ptr::null_mut());
  assert_eq!(config.define_gauge("gauge_a").unwrap(), EnvoyGaugeId(1));
  assert_eq!(config.define_gauge("gauge_b").unwrap(), EnvoyGaugeId(2));
  assert_eq!(
    *SS_DEFINE_GAUGE_NAMES.lock().unwrap(),
    vec!["gauge_a", "gauge_b"]
  );

  config.set_gauge(EnvoyGaugeId(2), 99).unwrap();
  assert_eq!(*SS_SET_GAUGE_CALLS.lock().unwrap(), vec![(2, 99)]);

  // An unknown gauge id is rejected, whether zero or past the last defined gauge.
  assert_eq!(
    config.set_gauge(EnvoyGaugeId(0), 1),
    Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound)
  );
  assert_eq!(
    config.set_gauge(EnvoyGaugeId(3), 1),
    Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound)
  );

  // Defining a gauge after stat creation is frozen is rejected.
  SS_DEFINE_GAUGE_FROZEN.store(true, std::sync::atomic::Ordering::SeqCst);
  assert_eq!(
    config.define_gauge("too_late"),
    Err(abi::envoy_dynamic_module_type_metrics_result::Frozen)
  );
}

#[test]
fn test_envoy_stat_sink_config_scheduler_mock() {
  // The scheduler is a trait so module authors can unit test their off-thread logic with a mock.
  use crate::stats_sink::EnvoyStatSinkConfigScheduler;
  let mut mock_scheduler = stats_sink::MockEnvoyStatSinkConfigScheduler::new();
  mock_scheduler
    .expect_commit()
    .with(mockall::predicate::eq(42u64))
    .times(1)
    .return_const(());
  mock_scheduler.commit(42);
}

#[test]
fn test_envoy_stat_sink_config_scheduler_commit_and_delete() {
  use crate::stats_sink::EnvoyStatSinkConfigScheduler;
  let _guard = STAT_SINK_TEST_LOCK.lock().unwrap();
  reset_stat_sink_stubs();

  let config = stats_sink::EnvoyStatSinkConfig::new(std::ptr::null_mut());
  let scheduler = config.new_config_scheduler();
  assert_eq!(
    SS_SCHEDULER_NEW_COUNT.load(std::sync::atomic::Ordering::SeqCst),
    1
  );
  scheduler.commit(7);

  // The scheduler is Send, so it can be moved to a worker thread and committed from there.
  let handle = std::thread::spawn(move || {
    scheduler.commit(8);
    // The scheduler is dropped here, which must delete the Envoy-side resource.
  });
  handle.join().unwrap();

  assert_eq!(
    SS_SCHEDULER_DELETE_COUNT.load(std::sync::atomic::Ordering::SeqCst),
    1
  );
  assert_eq!(*SS_SCHEDULER_COMMITS.lock().unwrap(), vec![7, 8]);
}

#[test]
fn test_envoy_dynamic_module_on_stat_sink_config_scheduled_invokes_hook() {
  let _guard = STAT_SINK_TEST_LOCK.lock().unwrap();
  reset_stat_sink_stubs();
  // Pretend a single gauge was defined during configuration so the publish below succeeds.
  SS_DEFINE_GAUGE_NAMES
    .lock()
    .unwrap()
    .push("aggregated".to_string());

  struct PublishingStatSink;
  impl stats_sink::StatSink for PublishingStatSink {
    fn on_flush(&self, _snapshot: &stats_sink::MetricSnapshot<'_>) {}
    fn on_histogram_complete(&self, _name: EnvoyBuffer<'_>, _value: u64) {}
    fn on_config_scheduled(
      &self,
      envoy_config: &mut stats_sink::EnvoyStatSinkConfig,
      event_id: u64,
    ) {
      envoy_config.set_gauge(EnvoyGaugeId(1), event_id).unwrap();
    }
  }

  let sink: Box<dyn stats_sink::StatSink> = Box::new(PublishingStatSink);
  let config_ptr = Box::into_raw(Box::new(sink)) as *const std::ffi::c_void;
  unsafe {
    stats_sink::envoy_dynamic_module_on_stat_sink_config_scheduled(
      std::ptr::null_mut(),
      config_ptr,
      55,
    );
    stats_sink::envoy_dynamic_module_on_stat_sink_config_destroy(config_ptr);
  }

  assert_eq!(*SS_SET_GAUGE_CALLS.lock().unwrap(), vec![(1, 55)]);
}

#[test]
fn test_stat_sink_default_on_config_scheduled_is_noop() {
  let _guard = STAT_SINK_TEST_LOCK.lock().unwrap();
  reset_stat_sink_stubs();

  struct DefaultStatSink;
  impl stats_sink::StatSink for DefaultStatSink {
    fn on_flush(&self, _snapshot: &stats_sink::MetricSnapshot<'_>) {}
    fn on_histogram_complete(&self, _name: EnvoyBuffer<'_>, _value: u64) {}
  }

  let sink: Box<dyn stats_sink::StatSink> = Box::new(DefaultStatSink);
  let config_ptr = Box::into_raw(Box::new(sink)) as *const std::ffi::c_void;
  unsafe {
    stats_sink::envoy_dynamic_module_on_stat_sink_config_scheduled(
      std::ptr::null_mut(),
      config_ptr,
      1,
    );
    stats_sink::envoy_dynamic_module_on_stat_sink_config_destroy(config_ptr);
  }

  assert!(SS_SET_GAUGE_CALLS.lock().unwrap().is_empty());
}

#[test]
fn test_envoy_dynamic_module_on_stat_sink_config_scheduled_recovers_from_panic() {
  // A panic in on_config_scheduled runs on the main thread, so it must be caught at the FFI
  // boundary so it never unwinds into Envoy.
  struct PanicStatSink;
  impl stats_sink::StatSink for PanicStatSink {
    fn on_flush(&self, _snapshot: &stats_sink::MetricSnapshot<'_>) {}
    fn on_histogram_complete(&self, _name: EnvoyBuffer<'_>, _value: u64) {}
    fn on_config_scheduled(
      &self,
      _envoy_config: &mut stats_sink::EnvoyStatSinkConfig,
      _event_id: u64,
    ) {
      panic!("intentional panic in on_config_scheduled");
    }
  }

  let sink: Box<dyn stats_sink::StatSink> = Box::new(PanicStatSink);
  let config_ptr = Box::into_raw(Box::new(sink)) as *const std::ffi::c_void;
  unsafe {
    stats_sink::envoy_dynamic_module_on_stat_sink_config_scheduled(
      std::ptr::null_mut(),
      config_ptr,
      1,
    );
    stats_sink::envoy_dynamic_module_on_stat_sink_config_destroy(config_ptr);
  }
}

// =============================================================================
// Transport Socket Tests
// =============================================================================

#[test]
fn test_transport_socket_io_result_conversions() {
  let keep = IoResult::keep_open(7, true);
  assert_eq!(keep.action, PostIoAction::KeepOpen);
  assert_eq!(keep.bytes_processed, 7);
  assert!(keep.end_stream_read);

  let close = IoResult::close(3, false);
  assert_eq!(close.action, PostIoAction::Close);
  assert_eq!(close.bytes_processed, 3);
  assert!(!close.end_stream_read);

  let reset = IoResult::reset(5);
  assert_eq!(reset.action, PostIoAction::Reset);
  assert_eq!(reset.bytes_processed, 5);
  assert!(!reset.end_stream_read);

  // Round-trip through the ABI representation in both directions.
  let abi_result: abi::envoy_dynamic_module_type_transport_socket_io_result = keep.into();
  assert_eq!(abi_result.bytes_processed, 7);
  assert!(abi_result.end_stream_read);
  assert_eq!(IoResult::from(abi_result), keep);
}

#[test]
fn test_transport_socket_post_io_action_conversions() {
  for action in [
    PostIoAction::KeepOpen,
    PostIoAction::Close,
    PostIoAction::Reset,
  ] {
    let abi_action: abi::envoy_dynamic_module_type_transport_socket_post_io_action = action.into();
    assert_eq!(PostIoAction::from(abi_action), action);
  }
}

#[test]
fn test_transport_socket_io_status_conversions() {
  assert_eq!(
    IoStatus::from(abi::envoy_dynamic_module_type_transport_socket_io_status::Success),
    IoStatus::Success
  );
  assert_eq!(
    IoStatus::from(abi::envoy_dynamic_module_type_transport_socket_io_status::Again),
    IoStatus::Again
  );
  assert_eq!(
    IoStatus::from(abi::envoy_dynamic_module_type_transport_socket_io_status::Error),
    IoStatus::Error
  );
}

#[test]
fn test_transport_socket_connection_event_conversions() {
  for event in [
    ConnectionEvent::RemoteClose,
    ConnectionEvent::LocalClose,
    ConnectionEvent::Connected,
    ConnectionEvent::ConnectedZeroRtt,
  ] {
    let abi_event: abi::envoy_dynamic_module_type_network_connection_event = event.into();
    assert_eq!(ConnectionEvent::from(abi_event), event);
  }
}

#[test]
fn test_envoy_dynamic_module_on_transport_socket_hooks() {
  static DROPPED: AtomicBool = AtomicBool::new(false);

  struct TestConfig;
  impl TransportSocketFactoryConfig<EnvoyTransportSocketImpl> for TestConfig {
    fn new_transport_socket(
      &self,
      _envoy: &mut EnvoyTransportSocketImpl,
    ) -> Box<dyn TransportSocket<EnvoyTransportSocketImpl>> {
      Box::new(TestSocket)
    }
  }

  // The hooks below pass a null Envoy pointer, so the socket must never call back into Envoy.
  struct TestSocket;
  impl Drop for TestSocket {
    fn drop(&mut self) {
      DROPPED.store(true, std::sync::atomic::Ordering::SeqCst);
    }
  }
  impl TransportSocket<EnvoyTransportSocketImpl> for TestSocket {
    fn on_set_callbacks(&self, _envoy: &mut EnvoyTransportSocketImpl) {}
    fn on_connected(&self, _envoy: &mut EnvoyTransportSocketImpl) {}
    fn on_do_read(&self, _envoy: &mut EnvoyTransportSocketImpl) -> IoResult {
      IoResult::keep_open(0, true)
    }
    fn on_do_write(&self, _envoy: &mut EnvoyTransportSocketImpl, _end_stream: bool) -> IoResult {
      IoResult::close(0, false)
    }
    fn on_close(
      &self,
      _envoy: &mut EnvoyTransportSocketImpl,
      _event: ConnectionEvent,
      _abort_reset: bool,
    ) {
    }
    fn get_protocol(&self, _envoy: &mut EnvoyTransportSocketImpl) -> String {
      "test-proto".to_string()
    }
    fn get_failure_reason(&self, _envoy: &mut EnvoyTransportSocketImpl) -> String {
      "test-failure".to_string()
    }
    fn can_flush_close(&self, _envoy: &mut EnvoyTransportSocketImpl) -> bool {
      true
    }
    fn start_secure_transport(&self, _envoy: &mut EnvoyTransportSocketImpl) -> bool {
      true
    }
  }

  let config: Box<dyn TransportSocketFactoryConfig<EnvoyTransportSocketImpl>> =
    Box::new(TestConfig);
  let config_ptr = wrap_into_c_void_ptr!(config);
  let socket_ptr = unsafe {
    transport_socket::envoy_dynamic_module_on_transport_socket_new(config_ptr, std::ptr::null_mut())
  };
  assert!(!socket_ptr.is_null());

  unsafe {
    transport_socket::envoy_dynamic_module_on_transport_socket_set_callbacks(
      std::ptr::null_mut(),
      socket_ptr,
    );
    transport_socket::envoy_dynamic_module_on_transport_socket_on_connected(
      std::ptr::null_mut(),
      socket_ptr,
    );

    let read = transport_socket::envoy_dynamic_module_on_transport_socket_do_read(
      std::ptr::null_mut(),
      socket_ptr,
    );
    assert_eq!(
      read.action,
      abi::envoy_dynamic_module_type_transport_socket_post_io_action::KeepOpen
    );
    assert!(read.end_stream_read);

    let write = transport_socket::envoy_dynamic_module_on_transport_socket_do_write(
      std::ptr::null_mut(),
      socket_ptr,
      true,
    );
    assert_eq!(
      write.action,
      abi::envoy_dynamic_module_type_transport_socket_post_io_action::Close
    );

    assert!(
      transport_socket::envoy_dynamic_module_on_transport_socket_can_flush_close(
        std::ptr::null_mut(),
        socket_ptr,
      )
    );
    assert!(
      transport_socket::envoy_dynamic_module_on_transport_socket_start_secure_transport(
        std::ptr::null_mut(),
        socket_ptr,
      )
    );

    let mut protocol_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    transport_socket::envoy_dynamic_module_on_transport_socket_get_protocol(
      std::ptr::null_mut(),
      socket_ptr,
      &mut protocol_buf,
    );
    let protocol = std::slice::from_raw_parts(protocol_buf.ptr as *const u8, protocol_buf.length);
    assert_eq!(protocol, b"test-proto");

    let mut failure_buf = abi::envoy_dynamic_module_type_module_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    transport_socket::envoy_dynamic_module_on_transport_socket_get_failure_reason(
      std::ptr::null_mut(),
      socket_ptr,
      &mut failure_buf,
    );
    let failure = std::slice::from_raw_parts(failure_buf.ptr as *const u8, failure_buf.length);
    assert_eq!(failure, b"test-failure");

    transport_socket::envoy_dynamic_module_on_transport_socket_close(
      std::ptr::null_mut(),
      socket_ptr,
      abi::envoy_dynamic_module_type_network_connection_event::LocalClose,
      false,
    );

    transport_socket::envoy_dynamic_module_on_transport_socket_destroy(socket_ptr);
    transport_socket::envoy_dynamic_module_on_transport_socket_factory_config_destroy(config_ptr);
  }

  assert!(DROPPED.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
// Envoy calls `on_do_write` on a socket from inside its `on_connected` hook, which is what
// `flush_write_buffer` makes it do for a socket that has bytes queued when the connection
// completes, and `raise_event` can reach `on_close` the same way. Both trampolines then hold a
// reference to the same module socket at once, so the hooks take a shared reference and the socket
// keeps what they change in cells. The trait signature is what keeps this sound. Miri reports
// undefined behavior for the same nesting on the original `&mut self` signature, and none here.
fn test_transport_socket_hook_reentered_from_another_hook() {
  thread_local! {
    static SOCKET_PTR: std::cell::Cell<abi::envoy_dynamic_module_type_transport_socket_module_ptr> =
      const { std::cell::Cell::new(std::ptr::null()) };
  }

  struct NestedConfig;
  impl TransportSocketFactoryConfig<EnvoyTransportSocketImpl> for NestedConfig {
    fn new_transport_socket(
      &self,
      _envoy: &mut EnvoyTransportSocketImpl,
    ) -> Box<dyn TransportSocket<EnvoyTransportSocketImpl>> {
      Box::new(NestedSocket {
        state: std::cell::Cell::new(0),
      })
    }
  }

  // The hooks below pass a null Envoy pointer, so the socket must never call back into Envoy.
  struct NestedSocket {
    state: std::cell::Cell<u32>,
  }
  impl TransportSocket<EnvoyTransportSocketImpl> for NestedSocket {
    fn on_set_callbacks(&self, _envoy: &mut EnvoyTransportSocketImpl) {}
    fn on_connected(&self, _envoy: &mut EnvoyTransportSocketImpl) {
      self.state.set(1);
      // Envoy's re-entry, as `flush_write_buffer` triggers it.
      let io = unsafe {
        transport_socket::envoy_dynamic_module_on_transport_socket_do_write(
          std::ptr::null_mut(),
          SOCKET_PTR.with(std::cell::Cell::get),
          false,
        )
      };
      assert_eq!(IoResult::from(io), IoResult::keep_open(5, false));
      // The nested hook's change is visible here.
      assert_eq!(self.state.get(), 2);
      // And the close that `raise_event` can reach.
      unsafe {
        transport_socket::envoy_dynamic_module_on_transport_socket_close(
          std::ptr::null_mut(),
          SOCKET_PTR.with(std::cell::Cell::get),
          abi::envoy_dynamic_module_type_network_connection_event::LocalClose,
          false,
        )
      };
      assert_eq!(self.state.get(), 3);
      self.state.set(4);
    }
    fn on_do_read(&self, _envoy: &mut EnvoyTransportSocketImpl) -> IoResult {
      IoResult::keep_open(0, false)
    }
    fn on_do_write(&self, _envoy: &mut EnvoyTransportSocketImpl, _end_stream: bool) -> IoResult {
      assert_eq!(self.state.get(), 1);
      self.state.set(2);
      IoResult::keep_open(5, false)
    }
    fn on_close(
      &self,
      _envoy: &mut EnvoyTransportSocketImpl,
      _event: ConnectionEvent,
      _abort_reset: bool,
    ) {
      assert_eq!(self.state.get(), 2);
      self.state.set(3);
    }
    fn get_protocol(&self, _envoy: &mut EnvoyTransportSocketImpl) -> String {
      self.state.get().to_string()
    }
    fn get_failure_reason(&self, _envoy: &mut EnvoyTransportSocketImpl) -> String {
      String::new()
    }
    fn can_flush_close(&self, _envoy: &mut EnvoyTransportSocketImpl) -> bool {
      true
    }
    fn start_secure_transport(&self, _envoy: &mut EnvoyTransportSocketImpl) -> bool {
      false
    }
  }

  let config: Box<dyn TransportSocketFactoryConfig<EnvoyTransportSocketImpl>> =
    Box::new(NestedConfig);
  let config_ptr = wrap_into_c_void_ptr!(config);
  let socket_ptr = unsafe {
    transport_socket::envoy_dynamic_module_on_transport_socket_new(config_ptr, std::ptr::null_mut())
  };
  assert!(!socket_ptr.is_null());
  SOCKET_PTR.with(|ptr| ptr.set(socket_ptr));

  unsafe {
    transport_socket::envoy_dynamic_module_on_transport_socket_on_connected(
      std::ptr::null_mut(),
      socket_ptr,
    );
    // The outer hook ran to the end after the nested one, so the socket holds the last write.
    let mut protocol = abi::envoy_dynamic_module_type_module_buffer {
      ptr: std::ptr::null_mut(),
      length: 0,
    };
    transport_socket::envoy_dynamic_module_on_transport_socket_get_protocol(
      std::ptr::null_mut(),
      socket_ptr,
      &mut protocol,
    );
    assert_eq!(
      std::slice::from_raw_parts(protocol.ptr as *const u8, protocol.length),
      b"4"
    );
    transport_socket::envoy_dynamic_module_on_transport_socket_destroy(socket_ptr);
    transport_socket::envoy_dynamic_module_on_transport_socket_factory_config_destroy(config_ptr);
  }
}

// =============================================================================
// MockEnvoyTransportSocket Tests
// =============================================================================

#[test]
fn test_mock_envoy_transport_socket_do_read() {
  struct EchoTransportSocket;
  impl TransportSocket<transport_socket::MockEnvoyTransportSocket> for EchoTransportSocket {
    fn on_set_callbacks(&self, _envoy: &mut transport_socket::MockEnvoyTransportSocket) {}
    fn on_connected(&self, _envoy: &mut transport_socket::MockEnvoyTransportSocket) {}
    fn on_do_read(&self, envoy: &mut transport_socket::MockEnvoyTransportSocket) -> IoResult {
      let mut buffer = [0u8; 8];
      let (status, n) = envoy.io_read(&mut buffer);
      assert_eq!(status, IoStatus::Success);
      envoy.read_buffer_add(&buffer[.. n]);
      IoResult::keep_open(n, false)
    }
    fn on_do_write(
      &self,
      _envoy: &mut transport_socket::MockEnvoyTransportSocket,
      _end_stream: bool,
    ) -> IoResult {
      IoResult::keep_open(0, false)
    }
    fn on_close(
      &self,
      _envoy: &mut transport_socket::MockEnvoyTransportSocket,
      _event: ConnectionEvent,
      _abort_reset: bool,
    ) {
    }
    fn get_protocol(&self, _envoy: &mut transport_socket::MockEnvoyTransportSocket) -> String {
      String::new()
    }
    fn get_failure_reason(
      &self,
      _envoy: &mut transport_socket::MockEnvoyTransportSocket,
    ) -> String {
      String::new()
    }
    fn can_flush_close(&self, _envoy: &mut transport_socket::MockEnvoyTransportSocket) -> bool {
      true
    }
    fn start_secure_transport(
      &self,
      _envoy: &mut transport_socket::MockEnvoyTransportSocket,
    ) -> bool {
      false
    }
  }

  let mut mock = transport_socket::MockEnvoyTransportSocket::new();
  mock.expect_io_read().times(1).returning(|buffer| {
    buffer[.. 5].copy_from_slice(b"hello");
    (IoStatus::Success, 5)
  });
  mock
    .expect_read_buffer_add()
    .with(mockall::predicate::eq(b"hello".as_slice()))
    .times(1)
    .returning(|_| ());

  let socket = EchoTransportSocket;
  assert_eq!(socket.on_do_read(&mut mock), IoResult::keep_open(5, false));
}

// =============================================================================
// Formatter unit tests
// =============================================================================

#[test]
fn test_envoy_dynamic_module_on_formatter_config_new_impl() {
  struct TestFormatterConfig;
  impl formatter::FormatterConfig for TestFormatterConfig {
    fn parse(
      &self,
      _command: &str,
      _command_arg: &str,
      _max_length: Option<usize>,
    ) -> Option<Box<dyn formatter::FormatterProvider>> {
      None
    }
  }

  let mut new_fn: NewFormatterConfigFunction = |_, _| Some(Box::new(TestFormatterConfig));
  let result = formatter::envoy_dynamic_module_on_formatter_config_new_impl(
    "test_formatter",
    b"config",
    &new_fn,
  );
  assert!(!result.is_null());
  unsafe {
    formatter::envoy_dynamic_module_on_formatter_config_destroy(result);
  }

  // None should result in a null pointer (e.g. unknown formatter name).
  new_fn = |_, _| None;
  let result = formatter::envoy_dynamic_module_on_formatter_config_new_impl(
    "test_formatter",
    b"config",
    &new_fn,
  );
  assert!(result.is_null());
}

#[test]
fn test_envoy_dynamic_module_on_formatter_config_destroy() {
  // This test ensures the wrapped trait object is dropped exactly once on `_destroy`.
  static DROP_COUNT: AtomicU32 = AtomicU32::new(0);
  struct TestFormatterConfig;
  impl formatter::FormatterConfig for TestFormatterConfig {
    fn parse(
      &self,
      _command: &str,
      _command_arg: &str,
      _max_length: Option<usize>,
    ) -> Option<Box<dyn formatter::FormatterProvider>> {
      None
    }
  }
  impl Drop for TestFormatterConfig {
    fn drop(&mut self) {
      DROP_COUNT.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let new_fn: NewFormatterConfigFunction = |_, _| Some(Box::new(TestFormatterConfig));
  let config_ptr =
    formatter::envoy_dynamic_module_on_formatter_config_new_impl("test_formatter", b"", &new_fn);
  assert!(!config_ptr.is_null());
  unsafe {
    formatter::envoy_dynamic_module_on_formatter_config_destroy(config_ptr);
  }
  assert_eq!(1, DROP_COUNT.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_envoy_dynamic_module_on_formatter_parse_format_and_destroy() {
  // Round-trip the provider to ensure parse, format, and destroy correctly own and free the boxed
  // trait object and that the produced value is returned through the result buffer.
  static PROVIDER_DROP_COUNT: AtomicU32 = AtomicU32::new(0);

  struct TestFormatterConfig;
  impl formatter::FormatterConfig for TestFormatterConfig {
    fn parse(
      &self,
      command: &str,
      _command_arg: &str,
      max_length: Option<usize>,
    ) -> Option<Box<dyn formatter::FormatterProvider>> {
      match command {
        "value" => Some(Box::new(TestProvider {
          value: Some("hello".to_string()),
        })),
        "absent" => Some(Box::new(TestProvider { value: None })),
        // Recognized only when the configured truncation length is threaded through as `Some(3)`.
        "withlen" if max_length == Some(3) => Some(Box::new(TestProvider {
          value: Some("len".to_string()),
        })),
        _ => None,
      }
    }
  }

  struct TestProvider {
    value: Option<String>,
  }
  impl formatter::FormatterProvider for TestProvider {
    fn format(&self, _ctx: &formatter::FormatterContext) -> Option<String> {
      self.value.clone()
    }
  }
  impl Drop for TestProvider {
    fn drop(&mut self) {
      PROVIDER_DROP_COUNT.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let new_fn: NewFormatterConfigFunction = |_, _| Some(Box::new(TestFormatterConfig));
  let config_ptr =
    formatter::envoy_dynamic_module_on_formatter_config_new_impl("test_formatter", b"", &new_fn);
  assert!(!config_ptr.is_null());

  let make_buf = |s: &str| abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: s.as_ptr() as *const _,
    length: s.len(),
  };
  let empty_buf = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: std::ptr::null(),
    length: 0,
  };

  // An unrecognized command yields a null provider.
  let none_provider = unsafe {
    formatter::envoy_dynamic_module_on_formatter_parse(
      config_ptr,
      make_buf("unknown"),
      empty_buf,
      false,
      0,
    )
  };
  assert!(none_provider.is_null());

  // A recognized command yields a provider that fills the result buffer.
  let provider = unsafe {
    formatter::envoy_dynamic_module_on_formatter_parse(
      config_ptr,
      make_buf("value"),
      empty_buf,
      false,
      0,
    )
  };
  assert!(!provider.is_null());

  let mut result = abi::envoy_dynamic_module_type_module_buffer {
    ptr: std::ptr::null(),
    length: 0,
  };
  let produced = unsafe {
    formatter::envoy_dynamic_module_on_formatter_format(provider, std::ptr::null_mut(), &mut result)
  };
  assert!(produced);
  let value = unsafe { std::slice::from_raw_parts(result.ptr as *const u8, result.length) };
  assert_eq!(value, b"hello");

  unsafe {
    formatter::envoy_dynamic_module_on_formatter_provider_destroy(provider);
  }
  assert_eq!(
    1,
    PROVIDER_DROP_COUNT.load(std::sync::atomic::Ordering::SeqCst)
  );

  // A configured truncation length is threaded through to parse as `Some`, while its absence
  // yields `None`.
  let with_len = unsafe {
    formatter::envoy_dynamic_module_on_formatter_parse(
      config_ptr,
      make_buf("withlen"),
      empty_buf,
      true,
      3,
    )
  };
  assert!(!with_len.is_null());
  unsafe {
    formatter::envoy_dynamic_module_on_formatter_provider_destroy(with_len);
  }
  let without_len = unsafe {
    formatter::envoy_dynamic_module_on_formatter_parse(
      config_ptr,
      make_buf("withlen"),
      empty_buf,
      false,
      3,
    )
  };
  assert!(without_len.is_null());

  // A provider that returns None makes the format hook report the value is absent.
  let absent_provider = unsafe {
    formatter::envoy_dynamic_module_on_formatter_parse(
      config_ptr,
      make_buf("absent"),
      empty_buf,
      false,
      0,
    )
  };
  assert!(!absent_provider.is_null());
  let produced = unsafe {
    formatter::envoy_dynamic_module_on_formatter_format(
      absent_provider,
      std::ptr::null_mut(),
      &mut result,
    )
  };
  assert!(!produced);
  unsafe {
    formatter::envoy_dynamic_module_on_formatter_provider_destroy(absent_provider);
    formatter::envoy_dynamic_module_on_formatter_config_destroy(config_ptr);
  }
}

#[test]
fn test_envoy_dynamic_module_on_formatter_format_recovers_from_panic() {
  // format runs on worker threads, so a panic must be caught at the FFI boundary and reported as an
  // absent value rather than unwinding across the ABI.
  struct PanicProvider;
  impl formatter::FormatterProvider for PanicProvider {
    fn format(&self, _ctx: &formatter::FormatterContext) -> Option<String> {
      panic!("intentional panic in format");
    }
  }

  let provider: Box<dyn formatter::FormatterProvider> = Box::new(PanicProvider);
  let provider_ptr = Box::into_raw(Box::new(provider)) as *const std::ffi::c_void;
  let mut result = abi::envoy_dynamic_module_type_module_buffer {
    ptr: std::ptr::null(),
    length: 0,
  };
  let produced = unsafe {
    formatter::envoy_dynamic_module_on_formatter_format(
      provider_ptr,
      std::ptr::null_mut(),
      &mut result,
    )
  };
  assert!(!produced);
  unsafe {
    formatter::envoy_dynamic_module_on_formatter_provider_destroy(provider_ptr);
  }
}

#[test]
fn test_mock_envoy_transport_socket_fd_and_write_rearm() {
  // Exercises the raw socket callbacks a transport such as kTLS relies on. It reads the descriptor
  // on connect and, when it defers buffered bytes for its own reasons, re-arms the writable
  // notification so the write is retried later.
  struct ProbeTransportSocket {
    fd: std::cell::Cell<Option<i32>>,
  }
  impl TransportSocket<transport_socket::MockEnvoyTransportSocket> for ProbeTransportSocket {
    fn on_set_callbacks(&self, _envoy: &mut transport_socket::MockEnvoyTransportSocket) {}
    fn on_connected(&self, envoy: &mut transport_socket::MockEnvoyTransportSocket) {
      self.fd.set(envoy.get_fd());
    }
    fn on_do_read(&self, _envoy: &mut transport_socket::MockEnvoyTransportSocket) -> IoResult {
      IoResult::keep_open(0, false)
    }
    fn on_do_write(
      &self,
      envoy: &mut transport_socket::MockEnvoyTransportSocket,
      _end_stream: bool,
    ) -> IoResult {
      // A transport that defers the buffered bytes re-arms instead of sending, so it is driven
      // again on a later iteration.
      if envoy.write_buffer_length() > 0 {
        envoy.set_is_writable();
      }
      IoResult::keep_open(0, false)
    }
    fn on_close(
      &self,
      _envoy: &mut transport_socket::MockEnvoyTransportSocket,
      _event: ConnectionEvent,
      _abort_reset: bool,
    ) {
    }
    fn get_protocol(&self, _envoy: &mut transport_socket::MockEnvoyTransportSocket) -> String {
      String::new()
    }
    fn get_failure_reason(
      &self,
      _envoy: &mut transport_socket::MockEnvoyTransportSocket,
    ) -> String {
      String::new()
    }
    fn can_flush_close(&self, _envoy: &mut transport_socket::MockEnvoyTransportSocket) -> bool {
      true
    }
    fn start_secure_transport(
      &self,
      _envoy: &mut transport_socket::MockEnvoyTransportSocket,
    ) -> bool {
      false
    }
  }

  let mut mock = transport_socket::MockEnvoyTransportSocket::new();
  mock.expect_get_fd().times(1).returning(|| Some(7));
  mock.expect_write_buffer_length().times(1).returning(|| 3);
  mock.expect_set_is_writable().times(1).returning(|| ());

  let socket = ProbeTransportSocket {
    fd: std::cell::Cell::new(None),
  };
  socket.on_connected(&mut mock);
  assert_eq!(socket.fd.get(), Some(7));
  assert_eq!(
    socket.on_do_write(&mut mock, false),
    IoResult::keep_open(0, false)
  );
}

// =============================================================================
// Transport Socket Relay FFI stubs and tests.
// =============================================================================

const STUB_TRANSPORT_SOCKET_CONNECTION_ID: u64 = 41;
const STUB_TRANSPORT_SOCKET_UPSTREAM_CONNECTION_ID: u64 = 42;
const STUB_TRANSPORT_SOCKET_BYTES_WRITTEN: usize = 4;

// Single-slot store backing the add_wire_bytes FFI stub below.
static STUB_TRANSPORT_SOCKET_WIRE_BYTES: std::sync::Mutex<(u64, u64)> =
  std::sync::Mutex::new((0, 0));

// A null pointer stands in for a transport socket whose callbacks are unavailable.
#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_transport_socket_io_read_to_read_buffer(
  envoy_ptr: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
  max_length: usize,
  bytes_read: *mut usize,
) -> abi::envoy_dynamic_module_type_transport_socket_io_status {
  if envoy_ptr.is_null() {
    return abi::envoy_dynamic_module_type_transport_socket_io_status::Error;
  }
  unsafe { *bytes_read = max_length };
  abi::envoy_dynamic_module_type_transport_socket_io_status::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_transport_socket_io_write_from_write_buffer(
  envoy_ptr: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
  bytes_written: *mut usize,
) -> abi::envoy_dynamic_module_type_transport_socket_io_status {
  if envoy_ptr.is_null() {
    return abi::envoy_dynamic_module_type_transport_socket_io_status::Error;
  }
  unsafe { *bytes_written = STUB_TRANSPORT_SOCKET_BYTES_WRITTEN };
  abi::envoy_dynamic_module_type_transport_socket_io_status::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_transport_socket_get_connection_id(
  envoy_ptr: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
  connection_id_out: *mut u64,
) -> bool {
  if envoy_ptr.is_null() {
    return false;
  }
  unsafe { *connection_id_out = STUB_TRANSPORT_SOCKET_CONNECTION_ID };
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_transport_socket_get_upstream_connection_id(
  envoy_ptr: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
  connection_id_out: *mut u64,
) -> bool {
  if envoy_ptr.is_null() {
    return false;
  }
  unsafe { *connection_id_out = STUB_TRANSPORT_SOCKET_UPSTREAM_CONNECTION_ID };
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_transport_socket_add_wire_bytes(
  _envoy_ptr: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
  bytes_received: u64,
  bytes_sent: u64,
) {
  *STUB_TRANSPORT_SOCKET_WIRE_BYTES.lock().unwrap() = (bytes_received, bytes_sent);
}

// Any non-null pointer works because the stubs never dereference it.
fn stub_transport_socket_envoy_ptr() -> abi::envoy_dynamic_module_type_transport_socket_envoy_ptr {
  1 as abi::envoy_dynamic_module_type_transport_socket_envoy_ptr
}

#[test]
fn test_envoy_transport_socket_impl_envoy_ptr_round_trips() {
  let raw = stub_transport_socket_envoy_ptr();
  assert_eq!(EnvoyTransportSocketImpl::new(raw).envoy_ptr(), raw);
}

#[test]
fn test_envoy_transport_socket_impl_buffer_io() {
  let envoy = EnvoyTransportSocketImpl::new(stub_transport_socket_envoy_ptr());
  assert_eq!(envoy.io_read_to_read_buffer(3), (IoStatus::Success, 3));
  assert_eq!(
    envoy.io_write_from_write_buffer(),
    (IoStatus::Success, STUB_TRANSPORT_SOCKET_BYTES_WRITTEN)
  );

  let unset = EnvoyTransportSocketImpl::new(std::ptr::null_mut());
  assert_eq!(unset.io_read_to_read_buffer(3), (IoStatus::Error, 0));
  assert_eq!(unset.io_write_from_write_buffer(), (IoStatus::Error, 0));
}

#[test]
fn test_envoy_transport_socket_impl_connection_ids() {
  let envoy = EnvoyTransportSocketImpl::new(stub_transport_socket_envoy_ptr());
  assert_eq!(
    envoy.get_connection_id(),
    Some(STUB_TRANSPORT_SOCKET_CONNECTION_ID)
  );
  assert_eq!(
    envoy.get_upstream_connection_id(),
    Some(STUB_TRANSPORT_SOCKET_UPSTREAM_CONNECTION_ID)
  );

  let unset = EnvoyTransportSocketImpl::new(std::ptr::null_mut());
  assert_eq!(unset.get_connection_id(), None);
  assert_eq!(unset.get_upstream_connection_id(), None);
}

#[test]
fn test_envoy_transport_socket_impl_add_wire_bytes() {
  let envoy = EnvoyTransportSocketImpl::new(stub_transport_socket_envoy_ptr());
  envoy.add_wire_bytes(5, 7);
  assert_eq!(*STUB_TRANSPORT_SOCKET_WIRE_BYTES.lock().unwrap(), (5, 7));
}

// =============================================================================
// Cluster Specifier FFI stubs and unit tests
// =============================================================================

// Canned request state returned by the stubbed read callbacks below.
const STUB_SPECIFIER_HEADERS: [(&[u8], &[u8]); 2] = [(b":path", b"/index"), (b"env", b"prod")];
const STUB_SPECIFIER_ROUTE_NAME: &str = "named-route";
const STUB_SPECIFIER_RANDOM_VALUE: u64 = 0xabcd;
const STUB_SPECIFIER_OVERRIDE_NAME: &str = "canary";

// Toggles that let a single test drive both the found and the not-found branch of a callback.
static STUB_SPECIFIER_HEADERS_EMPTY: AtomicBool = AtomicBool::new(false);
static STUB_SPECIFIER_FILL_SUCCEEDS: AtomicBool = AtomicBool::new(true);
static STUB_SPECIFIER_STATE_PRESENT: AtomicBool = AtomicBool::new(true);

// Selection the setter stubs record, so the tests can assert what reached the ABI boundary.
#[derive(Default)]
struct StubSpecifierSelection {
  cluster_name: Option<String>,
  timeout_ms: Option<u64>,
  idle_timeout_ms: Option<u64>,
  request_body_buffer_limit: Option<u64>,
  priority: Option<abi::envoy_dynamic_module_type_resource_priority>,
  cluster_not_found_response_code: Option<u32>,
  route_action_override: Option<String>,
  route_metadata_number: Option<(String, String, f64)>,
  route_metadata_string: Option<(String, String, String)>,
  route_metadata_bool: Option<(String, String, bool)>,
  route_metadata_struct: Option<(String, Vec<u8>)>,
  route_typed_metadata: Option<(String, Vec<u8>)>,
}

static STUB_SPECIFIER_SELECTION: std::sync::Mutex<StubSpecifierSelection> =
  std::sync::Mutex::new(StubSpecifierSelection {
    cluster_name: None,
    timeout_ms: None,
    idle_timeout_ms: None,
    request_body_buffer_limit: None,
    priority: None,
    cluster_not_found_response_code: None,
    route_action_override: None,
    route_metadata_number: None,
    route_metadata_string: None,
    route_metadata_bool: None,
    route_metadata_struct: None,
    route_typed_metadata: None,
  });

// Copies a module buffer into an owned string the way Envoy copies it out of the module.
unsafe fn stub_specifier_string(buffer: abi::envoy_dynamic_module_type_module_buffer) -> String {
  String::from_utf8_lossy(std::slice::from_raw_parts(
    buffer.ptr as *const u8,
    buffer.length,
  ))
  .into_owned()
}

// Copies a module buffer into owned bytes, used for the serialized metadata setters.
unsafe fn stub_specifier_bytes(buffer: abi::envoy_dynamic_module_type_module_buffer) -> Vec<u8> {
  std::slice::from_raw_parts(buffer.ptr as *const u8, buffer.length).to_vec()
}

// Points the result buffer at a static value and reports it as present.
unsafe fn stub_specifier_result(
  value: &'static str,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  if !STUB_SPECIFIER_STATE_PRESENT.load(std::sync::atomic::Ordering::SeqCst) {
    return false;
  }
  *result = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: value.as_ptr() as *const _,
    length: value.len(),
  };
  true
}

// Shared header fixture for the single-allocation `get_all_headers` getters.
const GETTER_HEADERS: [(&[u8], &[u8]); 2] = [(b"h1", b"v1"), (b"h2", b"v2")];
static EHM_HEADERS_EMPTY: AtomicBool = AtomicBool::new(false);
static EHM_FILL_SUCCEEDS: AtomicBool = AtomicBool::new(true);
static FMT_HEADERS_EMPTY: AtomicBool = AtomicBool::new(false);
static FMT_FILL_SUCCEEDS: AtomicBool = AtomicBool::new(true);

// An empty header map is filled successfully with no entries, as Envoy does.
fn fill_getter_headers(
  result_headers: *mut abi::envoy_dynamic_module_type_envoy_http_header,
  empty: bool,
) {
  let count = if empty { 0 } else { GETTER_HEADERS.len() };
  for (i, (key, value)) in GETTER_HEADERS.iter().take(count).enumerate() {
    unsafe {
      *result_headers.add(i) = abi::envoy_dynamic_module_type_envoy_http_header {
        key_ptr: key.as_ptr() as *mut _,
        key_length: key.len(),
        value_ptr: value.as_ptr() as *mut _,
        value_length: value.len(),
      };
    }
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_early_header_mutation_get_headers_size(
  _envoy_ptr: abi::envoy_dynamic_module_type_early_header_mutation_context_envoy_ptr,
) -> usize {
  if EHM_HEADERS_EMPTY.load(std::sync::atomic::Ordering::SeqCst) {
    0
  } else {
    GETTER_HEADERS.len()
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_early_header_mutation_get_headers(
  _envoy_ptr: abi::envoy_dynamic_module_type_early_header_mutation_context_envoy_ptr,
  result_headers: *mut abi::envoy_dynamic_module_type_envoy_http_header,
) -> bool {
  if !EHM_FILL_SUCCEEDS.load(std::sync::atomic::Ordering::SeqCst) {
    return false;
  }
  fill_getter_headers(
    result_headers,
    EHM_HEADERS_EMPTY.load(std::sync::atomic::Ordering::SeqCst),
  );
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_formatter_get_headers_size(
  _envoy_ptr: abi::envoy_dynamic_module_type_formatter_context_envoy_ptr,
  _header_type: abi::envoy_dynamic_module_type_http_header_type,
) -> usize {
  if FMT_HEADERS_EMPTY.load(std::sync::atomic::Ordering::SeqCst) {
    0
  } else {
    GETTER_HEADERS.len()
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_formatter_get_headers(
  _envoy_ptr: abi::envoy_dynamic_module_type_formatter_context_envoy_ptr,
  _header_type: abi::envoy_dynamic_module_type_http_header_type,
  result_headers: *mut abi::envoy_dynamic_module_type_envoy_http_header,
) -> bool {
  if !FMT_FILL_SUCCEEDS.load(std::sync::atomic::Ordering::SeqCst) {
    return false;
  }
  fill_getter_headers(
    result_headers,
    FMT_HEADERS_EMPTY.load(std::sync::atomic::Ordering::SeqCst),
  );
  true
}

// The getters read the headers through the shared size and fill helper, so cover the three
// branches.
#[test]
fn test_early_header_mutation_get_all_headers_single_allocation() {
  let ctx = unsafe { early_header_mutation::EarlyHeaderMutationContext::new(std::ptr::null_mut()) };

  EHM_HEADERS_EMPTY.store(false, std::sync::atomic::Ordering::SeqCst);
  EHM_FILL_SUCCEEDS.store(true, std::sync::atomic::Ordering::SeqCst);
  let headers = ctx.get_all_headers();
  assert_eq!(headers.len(), 2);
  assert_eq!(headers[0].0, b"h1");
  assert_eq!(headers[0].1, b"v1");
  assert_eq!(headers[1].0, b"h2");
  assert_eq!(headers[1].1, b"v2");

  EHM_HEADERS_EMPTY.store(true, std::sync::atomic::Ordering::SeqCst);
  assert!(ctx.get_all_headers().is_empty());

  EHM_HEADERS_EMPTY.store(false, std::sync::atomic::Ordering::SeqCst);
  EHM_FILL_SUCCEEDS.store(false, std::sync::atomic::Ordering::SeqCst);
  assert!(ctx.get_all_headers().is_empty());
}

#[test]
fn test_formatter_get_all_headers_single_allocation() {
  let ctx = formatter::FormatterContext::new(std::ptr::null_mut());
  let request = abi::envoy_dynamic_module_type_http_header_type::RequestHeader;

  FMT_HEADERS_EMPTY.store(false, std::sync::atomic::Ordering::SeqCst);
  FMT_FILL_SUCCEEDS.store(true, std::sync::atomic::Ordering::SeqCst);
  let headers = ctx.get_all_headers(request);
  assert_eq!(headers.len(), 2);
  assert_eq!(headers[0].0, b"h1");
  assert_eq!(headers[0].1, b"v1");
  assert_eq!(headers[1].0, b"h2");
  assert_eq!(headers[1].1, b"v2");

  FMT_HEADERS_EMPTY.store(true, std::sync::atomic::Ordering::SeqCst);
  assert!(ctx.get_all_headers(request).is_empty());

  FMT_HEADERS_EMPTY.store(false, std::sync::atomic::Ordering::SeqCst);
  FMT_FILL_SUCCEEDS.store(false, std::sync::atomic::Ordering::SeqCst);
  assert!(ctx.get_all_headers(request).is_empty());
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_get_request_headers_size(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
) -> usize {
  if STUB_SPECIFIER_HEADERS_EMPTY.load(std::sync::atomic::Ordering::SeqCst) {
    0
  } else {
    STUB_SPECIFIER_HEADERS.len()
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_get_request_headers(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  result_headers: *mut abi::envoy_dynamic_module_type_envoy_http_header,
) -> bool {
  if !STUB_SPECIFIER_FILL_SUCCEEDS.load(std::sync::atomic::Ordering::SeqCst) {
    return false;
  }
  // An empty header map is filled successfully with no entries, as Envoy does.
  let count = if STUB_SPECIFIER_HEADERS_EMPTY.load(std::sync::atomic::Ordering::SeqCst) {
    0
  } else {
    STUB_SPECIFIER_HEADERS.len()
  };
  for (i, (key, value)) in STUB_SPECIFIER_HEADERS.iter().take(count).enumerate() {
    unsafe {
      *result_headers.add(i) = abi::envoy_dynamic_module_type_envoy_http_header {
        key_ptr: key.as_ptr() as *mut _,
        key_length: key.len(),
        value_ptr: value.as_ptr() as *mut _,
        value_length: value.len(),
      };
    }
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_get_request_header_value(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  key: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
  index: usize,
  total_count_out: *mut usize,
) -> bool {
  let key = unsafe { std::slice::from_raw_parts(key.ptr as *const u8, key.length) };
  let matches: Vec<&(&[u8], &[u8])> = STUB_SPECIFIER_HEADERS
    .iter()
    .filter(|(header_key, _)| *header_key == key)
    .collect();
  if !total_count_out.is_null() {
    unsafe { *total_count_out = matches.len() };
  }
  match matches.get(index) {
    Some((_, value)) => {
      unsafe {
        *result = abi::envoy_dynamic_module_type_envoy_buffer {
          ptr: value.as_ptr() as *const _,
          length: value.len(),
        };
      }
      true
    },
    None => false,
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_get_attribute_string(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  _attribute_id: abi::envoy_dynamic_module_type_attribute_id,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  unsafe { stub_specifier_result("HTTP/2", result) }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_get_attribute_int(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  _attribute_id: abi::envoy_dynamic_module_type_attribute_id,
  result: *mut u64,
) -> bool {
  if !STUB_SPECIFIER_STATE_PRESENT.load(std::sync::atomic::Ordering::SeqCst) {
    return false;
  }
  unsafe { *result = 7 };
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_get_attribute_bool(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  _attribute_id: abi::envoy_dynamic_module_type_attribute_id,
  result: *mut bool,
) -> bool {
  if !STUB_SPECIFIER_STATE_PRESENT.load(std::sync::atomic::Ordering::SeqCst) {
    return false;
  }
  unsafe { *result = true };
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_get_dynamic_metadata(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  _filter_name: abi::envoy_dynamic_module_type_module_buffer,
  _path: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  unsafe { stub_specifier_result("shard-a", result) }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_get_dynamic_metadata_number(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  _filter_name: abi::envoy_dynamic_module_type_module_buffer,
  _path: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut f64,
) -> bool {
  if !STUB_SPECIFIER_STATE_PRESENT.load(std::sync::atomic::Ordering::SeqCst) {
    return false;
  }
  unsafe { *result = 0.25 };
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_get_dynamic_metadata_bool(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  _filter_name: abi::envoy_dynamic_module_type_module_buffer,
  _path: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut bool,
) -> bool {
  if !STUB_SPECIFIER_STATE_PRESENT.load(std::sync::atomic::Ordering::SeqCst) {
    return false;
  }
  unsafe { *result = true };
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_get_cluster_host_count(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  _cluster_name: abi::envoy_dynamic_module_type_module_buffer,
  _priority: u32,
  total_count: *mut usize,
  healthy_count: *mut usize,
  degraded_count: *mut usize,
) -> bool {
  if !STUB_SPECIFIER_STATE_PRESENT.load(std::sync::atomic::Ordering::SeqCst) {
    return false;
  }
  unsafe {
    *total_count = 5;
    *healthy_count = 3;
    *degraded_count = 1;
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_get_route_name(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  unsafe { stub_specifier_result(STUB_SPECIFIER_ROUTE_NAME, result) }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_get_random_value(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
) -> u64 {
  STUB_SPECIFIER_RANDOM_VALUE
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_set_cluster_name(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  cluster_name: abi::envoy_dynamic_module_type_module_buffer,
) {
  STUB_SPECIFIER_SELECTION.lock().unwrap().cluster_name =
    Some(unsafe { stub_specifier_string(cluster_name) });
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_set_timeout(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  timeout_ms: u64,
) {
  STUB_SPECIFIER_SELECTION.lock().unwrap().timeout_ms = Some(timeout_ms);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_set_idle_timeout(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  idle_timeout_ms: u64,
) {
  STUB_SPECIFIER_SELECTION.lock().unwrap().idle_timeout_ms = Some(idle_timeout_ms);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_set_request_body_buffer_limit(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  limit: u64,
) {
  STUB_SPECIFIER_SELECTION
    .lock()
    .unwrap()
    .request_body_buffer_limit = Some(limit);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_set_priority(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  priority: abi::envoy_dynamic_module_type_resource_priority,
) {
  STUB_SPECIFIER_SELECTION.lock().unwrap().priority = Some(priority);
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_set_cluster_not_found_response_code(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  status_code: u32,
) -> bool {
  if !(200 .. 600).contains(&status_code) {
    return false;
  }
  STUB_SPECIFIER_SELECTION
    .lock()
    .unwrap()
    .cluster_not_found_response_code = Some(status_code);
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_set_route_action_override(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  let name = unsafe { stub_specifier_string(name) };
  if name != STUB_SPECIFIER_OVERRIDE_NAME {
    return false;
  }
  STUB_SPECIFIER_SELECTION
    .lock()
    .unwrap()
    .route_action_override = Some(name);
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_set_route_metadata_number(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  ns: abi::envoy_dynamic_module_type_module_buffer,
  key: abi::envoy_dynamic_module_type_module_buffer,
  value: f64,
) {
  STUB_SPECIFIER_SELECTION
    .lock()
    .unwrap()
    .route_metadata_number = Some((
    unsafe { stub_specifier_string(ns) },
    unsafe { stub_specifier_string(key) },
    value,
  ));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_set_route_metadata_string(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  ns: abi::envoy_dynamic_module_type_module_buffer,
  key: abi::envoy_dynamic_module_type_module_buffer,
  value: abi::envoy_dynamic_module_type_module_buffer,
) {
  STUB_SPECIFIER_SELECTION
    .lock()
    .unwrap()
    .route_metadata_string = Some((
    unsafe { stub_specifier_string(ns) },
    unsafe { stub_specifier_string(key) },
    unsafe { stub_specifier_string(value) },
  ));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_set_route_metadata_bool(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  ns: abi::envoy_dynamic_module_type_module_buffer,
  key: abi::envoy_dynamic_module_type_module_buffer,
  value: bool,
) {
  STUB_SPECIFIER_SELECTION.lock().unwrap().route_metadata_bool = Some((
    unsafe { stub_specifier_string(ns) },
    unsafe { stub_specifier_string(key) },
    value,
  ));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_set_route_metadata_struct(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  ns: abi::envoy_dynamic_module_type_module_buffer,
  serialized_struct: abi::envoy_dynamic_module_type_module_buffer,
) {
  STUB_SPECIFIER_SELECTION
    .lock()
    .unwrap()
    .route_metadata_struct = Some((unsafe { stub_specifier_string(ns) }, unsafe {
    stub_specifier_bytes(serialized_struct)
  }));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_cluster_specifier_set_route_typed_metadata(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_cluster_specifier_context_envoy_ptr,
  ns: abi::envoy_dynamic_module_type_module_buffer,
  serialized_any: abi::envoy_dynamic_module_type_module_buffer,
) {
  STUB_SPECIFIER_SELECTION
    .lock()
    .unwrap()
    .route_typed_metadata = Some((unsafe { stub_specifier_string(ns) }, unsafe {
    stub_specifier_bytes(serialized_any)
  }));
}

#[test]
fn test_envoy_dynamic_module_on_cluster_specifier_config_new_impl() {
  struct TestClusterSpecifierConfig;
  impl cluster_specifier::ClusterSpecifierConfig for TestClusterSpecifierConfig {
    fn on_select(&self, _ctx: &mut cluster_specifier::ClusterSpecifierContext) -> bool {
      false
    }
  }

  let mut new_fn: NewClusterSpecifierConfigFunction =
    |_, _, _| Some(Box::new(TestClusterSpecifierConfig));
  let result = cluster_specifier::envoy_dynamic_module_on_cluster_specifier_config_new_impl(
    std::ptr::null_mut(),
    "test_cluster_specifier",
    b"config",
    &new_fn,
  );
  assert!(!result.is_null());
  unsafe {
    cluster_specifier::envoy_dynamic_module_on_cluster_specifier_config_destroy(result);
  }

  // None should result in a null pointer (e.g. unknown specifier name).
  new_fn = |_, _, _| None;
  let result = cluster_specifier::envoy_dynamic_module_on_cluster_specifier_config_new_impl(
    std::ptr::null_mut(),
    "test_cluster_specifier",
    b"config",
    &new_fn,
  );
  assert!(result.is_null());
}

#[test]
fn test_envoy_dynamic_module_on_cluster_specifier_config_destroy() {
  // This test ensures the wrapped trait object is dropped exactly once on `_destroy`.
  static DROP_COUNT: AtomicU32 = AtomicU32::new(0);
  struct TestClusterSpecifierConfig;
  impl cluster_specifier::ClusterSpecifierConfig for TestClusterSpecifierConfig {
    fn on_select(&self, _ctx: &mut cluster_specifier::ClusterSpecifierContext) -> bool {
      false
    }
  }
  impl Drop for TestClusterSpecifierConfig {
    fn drop(&mut self) {
      DROP_COUNT.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let new_fn: NewClusterSpecifierConfigFunction =
    |_, _, _| Some(Box::new(TestClusterSpecifierConfig));
  let config_ptr = cluster_specifier::envoy_dynamic_module_on_cluster_specifier_config_new_impl(
    std::ptr::null_mut(),
    "test_cluster_specifier",
    b"",
    &new_fn,
  );
  assert!(!config_ptr.is_null());
  unsafe {
    cluster_specifier::envoy_dynamic_module_on_cluster_specifier_config_destroy(config_ptr);
  }
  assert_eq!(1, DROP_COUNT.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_envoy_dynamic_module_on_cluster_specifier_select() {
  // Drives the select hook through the FFI entry point so the boxed trait object, the context
  // wrapper, and the return value that commits the selection are all exercised.
  static CONFIG_BYTES_SEEN: std::sync::Mutex<Vec<u8>> = std::sync::Mutex::new(Vec::new());
  static RANDOM_VALUE_SEEN: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);

  struct TestClusterSpecifierConfig {
    decide: bool,
  }
  impl cluster_specifier::ClusterSpecifierConfig for TestClusterSpecifierConfig {
    fn on_select(&self, ctx: &mut cluster_specifier::ClusterSpecifierContext) -> bool {
      RANDOM_VALUE_SEEN.store(ctx.random_value(), std::sync::atomic::Ordering::SeqCst);
      self.decide
    }
  }

  let new_fn: NewClusterSpecifierConfigFunction = |_, config, _| {
    CONFIG_BYTES_SEEN.lock().unwrap().extend_from_slice(config);
    Some(Box::new(TestClusterSpecifierConfig { decide: true }))
  };
  let config_ptr = cluster_specifier::envoy_dynamic_module_on_cluster_specifier_config_new_impl(
    std::ptr::null_mut(),
    "test_cluster_specifier",
    b"prefix",
    &new_fn,
  );
  assert!(!config_ptr.is_null());
  assert_eq!(
    b"prefix".as_slice(),
    CONFIG_BYTES_SEEN.lock().unwrap().as_slice()
  );

  let decided = unsafe {
    cluster_specifier::envoy_dynamic_module_on_cluster_specifier_select(
      config_ptr,
      std::ptr::null_mut(),
    )
  };
  assert!(decided);
  assert_eq!(
    STUB_SPECIFIER_RANDOM_VALUE,
    RANDOM_VALUE_SEEN.load(std::sync::atomic::Ordering::SeqCst)
  );

  unsafe {
    cluster_specifier::envoy_dynamic_module_on_cluster_specifier_config_destroy(config_ptr);
  }

  // A config that reports no decision is reported as such, which makes Envoy discard everything
  // the module set.
  let new_fn: NewClusterSpecifierConfigFunction =
    |_, _, _| Some(Box::new(TestClusterSpecifierConfig { decide: false }));
  let config_ptr = cluster_specifier::envoy_dynamic_module_on_cluster_specifier_config_new_impl(
    std::ptr::null_mut(),
    "test_cluster_specifier",
    b"",
    &new_fn,
  );
  let decided = unsafe {
    cluster_specifier::envoy_dynamic_module_on_cluster_specifier_select(
      config_ptr,
      std::ptr::null_mut(),
    )
  };
  assert!(!decided);
  unsafe {
    cluster_specifier::envoy_dynamic_module_on_cluster_specifier_config_destroy(config_ptr);
  }
}

#[test]
fn test_envoy_dynamic_module_on_cluster_specifier_select_recovers_from_panic() {
  // Selection runs on worker threads, so a panic must be caught at the FFI boundary and reported as
  // no decision rather than unwinding across the ABI.
  struct PanicConfig;
  impl cluster_specifier::ClusterSpecifierConfig for PanicConfig {
    fn on_select(&self, _ctx: &mut cluster_specifier::ClusterSpecifierContext) -> bool {
      panic!("intentional panic in on_select");
    }
  }

  let config: Box<dyn cluster_specifier::ClusterSpecifierConfig> = Box::new(PanicConfig);
  let config_ptr = Box::into_raw(Box::new(config)) as *const std::ffi::c_void;
  let decided = unsafe {
    cluster_specifier::envoy_dynamic_module_on_cluster_specifier_select(
      config_ptr,
      std::ptr::null_mut(),
    )
  };
  assert!(!decided);
  unsafe {
    cluster_specifier::envoy_dynamic_module_on_cluster_specifier_config_destroy(config_ptr);
  }
}

#[test]
fn test_cluster_specifier_context_reads_request_state() {
  let ctx = unsafe { cluster_specifier::ClusterSpecifierContext::new(std::ptr::null_mut()) };

  STUB_SPECIFIER_HEADERS_EMPTY.store(false, std::sync::atomic::Ordering::SeqCst);
  STUB_SPECIFIER_FILL_SUCCEEDS.store(true, std::sync::atomic::Ordering::SeqCst);
  STUB_SPECIFIER_STATE_PRESENT.store(true, std::sync::atomic::Ordering::SeqCst);

  assert_eq!(2, ctx.get_request_headers_count());
  let all_headers = ctx.get_all_request_headers();
  let headers: Vec<(&[u8], &[u8])> = all_headers
    .iter()
    .map(|(key, value)| (key.as_slice(), value.as_slice()))
    .collect();
  assert_eq!(
    vec![
      (b":path".as_slice(), b"/index".as_slice()),
      (b"env".as_slice(), b"prod".as_slice()),
    ],
    headers
  );

  assert_eq!(ctx.get_request_header("env").unwrap(), b"prod");
  // The indexed accessor also reports how many values the key has, which stays zero if the callback
  // leaves the out parameter alone.
  let (value, total_count) = ctx.get_request_header_value("env", 0).unwrap();
  assert_eq!(value, b"prod");
  assert_eq!(1, total_count);
  assert!(ctx.get_request_header("x-absent").is_none());
  assert!(ctx.get_request_header_value("env", 1).is_none());

  assert_eq!(
    ctx
      .get_attribute_string(abi::envoy_dynamic_module_type_attribute_id::RequestProtocol)
      .unwrap(),
    b"HTTP/2"
  );
  assert_eq!(
    Some(7),
    ctx.get_attribute_int(abi::envoy_dynamic_module_type_attribute_id::ConnectionId)
  );
  assert_eq!(
    Some(true),
    ctx.get_attribute_bool(abi::envoy_dynamic_module_type_attribute_id::HealthCheck)
  );
  assert_eq!(
    ctx.get_dynamic_metadata("envoy.test", "shard").unwrap(),
    b"shard-a"
  );
  assert_eq!(
    Some(0.25),
    ctx.get_dynamic_metadata_number("envoy.test", "weight")
  );
  assert_eq!(
    Some(true),
    ctx.get_dynamic_metadata_bool("envoy.test", "canary")
  );
  assert_eq!(
    ctx.route_name().unwrap(),
    STUB_SPECIFIER_ROUTE_NAME.as_bytes()
  );
  assert_eq!(STUB_SPECIFIER_RANDOM_VALUE, ctx.random_value());
  let counts = ctx.get_cluster_host_count("prod", 0).unwrap();
  assert_eq!(5, counts.total);
  assert_eq!(3, counts.healthy);
  assert_eq!(1, counts.degraded);

  // An empty header map returns an empty vector without invoking the fill callback.
  STUB_SPECIFIER_HEADERS_EMPTY.store(true, std::sync::atomic::Ordering::SeqCst);
  assert_eq!(0, ctx.get_request_headers_count());
  assert!(ctx.get_all_request_headers().is_empty());

  // A failed fill returns an empty vector rather than exposing the uninitialized capacity.
  STUB_SPECIFIER_HEADERS_EMPTY.store(false, std::sync::atomic::Ordering::SeqCst);
  STUB_SPECIFIER_FILL_SUCCEEDS.store(false, std::sync::atomic::Ordering::SeqCst);
  assert!(ctx.get_all_request_headers().is_empty());
  STUB_SPECIFIER_FILL_SUCCEEDS.store(true, std::sync::atomic::Ordering::SeqCst);

  // Absent stream info and route state is reported as None.
  STUB_SPECIFIER_STATE_PRESENT.store(false, std::sync::atomic::Ordering::SeqCst);
  assert!(ctx
    .get_attribute_string(abi::envoy_dynamic_module_type_attribute_id::RequestProtocol)
    .is_none());
  assert!(ctx
    .get_attribute_int(abi::envoy_dynamic_module_type_attribute_id::ConnectionId)
    .is_none());
  assert!(ctx
    .get_attribute_bool(abi::envoy_dynamic_module_type_attribute_id::HealthCheck)
    .is_none());
  assert!(ctx.get_dynamic_metadata("envoy.test", "shard").is_none());
  assert!(ctx
    .get_dynamic_metadata_number("envoy.test", "weight")
    .is_none());
  assert!(ctx
    .get_dynamic_metadata_bool("envoy.test", "canary")
    .is_none());
  assert!(ctx.get_cluster_host_count("prod", 0).is_none());
  assert!(ctx.route_name().is_none());
  STUB_SPECIFIER_STATE_PRESENT.store(true, std::sync::atomic::Ordering::SeqCst);
}

#[test]
fn test_attribute_id_ordering() {
  assert_eq!(
    67,
    abi::envoy_dynamic_module_type_attribute_id::HealthCheck as u32
  );
  assert_eq!(
    68,
    abi::envoy_dynamic_module_type_attribute_id::UpstreamRequestedServerName as u32
  );
  assert_eq!(
    69,
    abi::envoy_dynamic_module_type_attribute_id::XdsVirtualClusterName as u32
  );
  assert_eq!(
    70,
    abi::envoy_dynamic_module_type_attribute_id::UpstreamProtocol as u32
  );
}

#[test]
fn test_cluster_specifier_context_records_selection() {
  use cluster_specifier::ResourcePriority;

  let mut ctx = unsafe { cluster_specifier::ClusterSpecifierContext::new(std::ptr::null_mut()) };
  *STUB_SPECIFIER_SELECTION.lock().unwrap() = StubSpecifierSelection::default();

  ctx.set_cluster_name("prod");
  ctx.set_timeout(std::time::Duration::from_millis(1234));
  ctx.set_idle_timeout(std::time::Duration::from_millis(4321));
  ctx.set_request_body_buffer_limit(9999);
  ctx.set_priority(ResourcePriority::High);
  assert!(ctx.set_cluster_not_found_response_code(404));
  assert!(ctx.set_route_action_override(STUB_SPECIFIER_OVERRIDE_NAME));
  ctx.set_route_metadata_number("envoy.lb", "weight", 0.75);
  ctx.set_route_metadata_string("envoy.lb", "shard", "a");
  ctx.set_route_metadata_bool("envoy.lb", "canary", true);
  ctx.set_route_metadata_struct("envoy.filters.http.ext_authz", b"struct-bytes");
  ctx.set_route_typed_metadata("envoy.filters.http.ext_authz", b"any-bytes");

  {
    let selection = STUB_SPECIFIER_SELECTION.lock().unwrap();
    assert_eq!(Some("prod".to_string()), selection.cluster_name);
    assert_eq!(Some(1234), selection.timeout_ms);
    assert_eq!(Some(4321), selection.idle_timeout_ms);
    assert_eq!(Some(9999), selection.request_body_buffer_limit);
    assert_eq!(
      Some(abi::envoy_dynamic_module_type_resource_priority::High),
      selection.priority
    );
    assert_eq!(Some(404), selection.cluster_not_found_response_code);
    assert_eq!(
      Some(STUB_SPECIFIER_OVERRIDE_NAME.to_string()),
      selection.route_action_override
    );
    assert_eq!(
      Some(("envoy.lb".to_string(), "weight".to_string(), 0.75)),
      selection.route_metadata_number
    );
    assert_eq!(
      Some(("envoy.lb".to_string(), "shard".to_string(), "a".to_string())),
      selection.route_metadata_string
    );
    assert_eq!(
      Some(("envoy.lb".to_string(), "canary".to_string(), true)),
      selection.route_metadata_bool
    );
    assert_eq!(
      Some((
        "envoy.filters.http.ext_authz".to_string(),
        b"struct-bytes".to_vec()
      )),
      selection.route_metadata_struct
    );
    assert_eq!(
      Some((
        "envoy.filters.http.ext_authz".to_string(),
        b"any-bytes".to_vec()
      )),
      selection.route_typed_metadata
    );
  }

  // Sub-millisecond precision is truncated, and the default priority maps to its own ABI value.
  ctx.set_timeout(std::time::Duration::from_micros(1500));
  ctx.set_priority(ResourcePriority::Default);
  // An override that the configuration does not declare is reported as not found, and so is a
  // status code that is not an HTTP response code.
  assert!(!ctx.set_route_action_override("unknown"));
  assert!(!ctx.set_cluster_not_found_response_code(600));

  {
    let selection = STUB_SPECIFIER_SELECTION.lock().unwrap();
    assert_eq!(Some(1), selection.timeout_ms);
    assert_eq!(
      Some(abi::envoy_dynamic_module_type_resource_priority::Default),
      selection.priority
    );
    assert_eq!(Some(404), selection.cluster_not_found_response_code);
    assert_eq!(
      Some(STUB_SPECIFIER_OVERRIDE_NAME.to_string()),
      selection.route_action_override
    );
  }

  // A duration whose millisecond count does not fit the ABI representation saturates rather than
  // wrapping, because a wrapped value would reach Envoy as an arbitrary timeout.
  ctx.set_timeout(std::time::Duration::MAX);
  ctx.set_idle_timeout(std::time::Duration::MAX);

  let selection = STUB_SPECIFIER_SELECTION.lock().unwrap();
  assert_eq!(Some(u64::MAX), selection.timeout_ms);
  assert_eq!(Some(u64::MAX), selection.idle_timeout_ms);
}

// =============================================================================
// Cluster Specifier Metrics Tests
// =============================================================================

// The cluster specifier module is not glob re-exported at the crate root, so bring its metrics
// trait into scope to call it on the generated mock.
use crate::cluster_specifier::EnvoyClusterSpecifierMetrics;

#[test]
fn test_cluster_specifier_metrics_define_counter() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock
    .expect_define_counter()
    .with(mockall::predicate::eq("test_counter"))
    .returning(|_| Ok(EnvoyCounterId(1)));
  let result = mock.define_counter("test_counter");
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyCounterId(1));
}

#[test]
fn test_cluster_specifier_metrics_define_gauge() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock
    .expect_define_gauge()
    .with(mockall::predicate::eq("test_gauge"))
    .returning(|_| Ok(EnvoyGaugeId(1)));
  let result = mock.define_gauge("test_gauge");
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyGaugeId(1));
}

#[test]
fn test_cluster_specifier_metrics_define_histogram() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock
    .expect_define_histogram()
    .with(mockall::predicate::eq("test_histogram"))
    .returning(|_| Ok(EnvoyHistogramId(1)));
  let result = mock.define_histogram("test_histogram");
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyHistogramId(1));
}

#[test]
fn test_cluster_specifier_metrics_increment_counter() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock
    .expect_increment_counter()
    .with(
      mockall::predicate::eq(EnvoyCounterId(1)),
      mockall::predicate::eq(5u64),
    )
    .returning(|_, _| Ok(()));
  assert!(mock.increment_counter(EnvoyCounterId(1), 5).is_ok());
}

#[test]
fn test_cluster_specifier_metrics_increment_counter_invalid_id() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock
    .expect_increment_counter()
    .returning(|_, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  assert!(mock.increment_counter(EnvoyCounterId(999), 1).is_err());
}

#[test]
fn test_cluster_specifier_metrics_gauge_operations() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock
    .expect_set_gauge()
    .with(
      mockall::predicate::eq(EnvoyGaugeId(1)),
      mockall::predicate::eq(42u64),
    )
    .returning(|_, _| Ok(()));
  mock
    .expect_increase_gauge()
    .with(
      mockall::predicate::eq(EnvoyGaugeId(1)),
      mockall::predicate::eq(10u64),
    )
    .returning(|_, _| Ok(()));
  mock
    .expect_decrease_gauge()
    .with(
      mockall::predicate::eq(EnvoyGaugeId(1)),
      mockall::predicate::eq(5u64),
    )
    .returning(|_, _| Ok(()));
  assert!(mock.set_gauge(EnvoyGaugeId(1), 42).is_ok());
  assert!(mock.increase_gauge(EnvoyGaugeId(1), 10).is_ok());
  assert!(mock.decrease_gauge(EnvoyGaugeId(1), 5).is_ok());
}

#[test]
fn test_cluster_specifier_metrics_gauge_invalid_id() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock
    .expect_set_gauge()
    .returning(|_, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  mock
    .expect_increase_gauge()
    .returning(|_, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  mock
    .expect_decrease_gauge()
    .returning(|_, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  assert!(mock.set_gauge(EnvoyGaugeId(999), 1).is_err());
  assert!(mock.increase_gauge(EnvoyGaugeId(999), 1).is_err());
  assert!(mock.decrease_gauge(EnvoyGaugeId(999), 1).is_err());
}

#[test]
fn test_cluster_specifier_metrics_record_histogram_value() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock
    .expect_record_histogram_value()
    .with(
      mockall::predicate::eq(EnvoyHistogramId(1)),
      mockall::predicate::eq(42u64),
    )
    .returning(|_, _| Ok(()));
  assert!(mock.record_histogram_value(EnvoyHistogramId(1), 42).is_ok());
}

#[test]
fn test_cluster_specifier_metrics_record_histogram_value_invalid_id() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock
    .expect_record_histogram_value()
    .returning(|_, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  assert!(mock
    .record_histogram_value(EnvoyHistogramId(999), 1)
    .is_err());
}

#[test]
fn test_cluster_specifier_metrics_define_all_metric_types_and_use() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock
    .expect_define_counter()
    .returning(|_| Ok(EnvoyCounterId(1)));
  mock
    .expect_define_gauge()
    .returning(|_| Ok(EnvoyGaugeId(1)));
  mock
    .expect_define_histogram()
    .returning(|_| Ok(EnvoyHistogramId(1)));
  mock.expect_increment_counter().returning(|_, _| Ok(()));
  mock.expect_set_gauge().returning(|_, _| Ok(()));
  mock
    .expect_record_histogram_value()
    .returning(|_, _| Ok(()));

  let counter_id = mock.define_counter("c").unwrap();
  let gauge_id = mock.define_gauge("g").unwrap();
  let histogram_id = mock.define_histogram("h").unwrap();
  assert!(mock.increment_counter(counter_id, 1).is_ok());
  assert!(mock.set_gauge(gauge_id, 100).is_ok());
  assert!(mock.record_histogram_value(histogram_id, 50).is_ok());
}

#[test]
fn test_cluster_specifier_metrics_define_counter_vec() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock
    .expect_define_counter_vec()
    .returning(|_, _| Ok(EnvoyCounterVecId(1)));
  let result = mock.define_counter_vec("test_counter", &["region", "zone"]);
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyCounterVecId(1));
}

#[test]
fn test_cluster_specifier_metrics_define_gauge_vec() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock
    .expect_define_gauge_vec()
    .returning(|_, _| Ok(EnvoyGaugeVecId(1)));
  let result = mock.define_gauge_vec("test_gauge", &["env"]);
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyGaugeVecId(1));
}

#[test]
fn test_cluster_specifier_metrics_define_histogram_vec() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock
    .expect_define_histogram_vec()
    .returning(|_, _| Ok(EnvoyHistogramVecId(1)));
  let result = mock.define_histogram_vec("test_histogram", &["method"]);
  assert!(result.is_ok());
  assert_eq!(result.unwrap(), EnvoyHistogramVecId(1));
}

#[test]
fn test_cluster_specifier_metrics_increment_counter_vec() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock
    .expect_increment_counter_vec()
    .returning(|_, _, _| Ok(()));
  assert!(mock
    .increment_counter_vec(EnvoyCounterVecId(1), &["us-east-1"], 1)
    .is_ok());
}

#[test]
fn test_cluster_specifier_metrics_set_gauge_vec() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock.expect_set_gauge_vec().returning(|_, _, _| Ok(()));
  assert!(mock
    .set_gauge_vec(EnvoyGaugeVecId(1), &["prod"], 42)
    .is_ok());
}

#[test]
fn test_cluster_specifier_metrics_increase_gauge_vec() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock.expect_increase_gauge_vec().returning(|_, _, _| Ok(()));
  assert!(mock
    .increase_gauge_vec(EnvoyGaugeVecId(1), &["prod"], 10)
    .is_ok());
}

#[test]
fn test_cluster_specifier_metrics_decrease_gauge_vec() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock.expect_decrease_gauge_vec().returning(|_, _, _| Ok(()));
  assert!(mock
    .decrease_gauge_vec(EnvoyGaugeVecId(1), &["prod"], 5)
    .is_ok());
}

#[test]
fn test_cluster_specifier_metrics_record_histogram_value_vec() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock
    .expect_record_histogram_value_vec()
    .returning(|_, _, _| Ok(()));
  assert!(mock
    .record_histogram_value_vec(EnvoyHistogramVecId(1), &["GET"], 100)
    .is_ok());
}

#[test]
fn test_cluster_specifier_metrics_vec_metric_invalid_id() {
  let mut mock = cluster_specifier::MockEnvoyClusterSpecifierMetrics::new();
  mock
    .expect_increment_counter_vec()
    .returning(|_, _, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  mock
    .expect_set_gauge_vec()
    .returning(|_, _, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  mock
    .expect_record_histogram_value_vec()
    .returning(|_, _, _| Err(abi::envoy_dynamic_module_type_metrics_result::MetricNotFound));
  assert!(mock
    .increment_counter_vec(EnvoyCounterVecId(999), &["v1"], 1)
    .is_err());
  assert!(mock
    .set_gauge_vec(EnvoyGaugeVecId(999), &["v1"], 1)
    .is_err());
  assert!(mock
    .record_histogram_value_vec(EnvoyHistogramVecId(999), &["v1"], 1)
    .is_err());
}

// =============================================================================
// Route Specifier FFI stubs and unit tests
// =============================================================================

// Canned request and route state returned by the stubbed read callbacks below.
const STUB_ROUTE_HEADERS: [(&[u8], &[u8]); 2] = [(b":path", b"/index"), (b"env", b"prod")];
const STUB_ROUTE_VALUE: &str = "route-value";
const STUB_ROUTE_RANDOM_VALUE: u64 = 0x1234;
const STUB_ROUTE_TEMPLATE_ID: &str = "canary";
const STUB_ROUTE_VIRTUAL_CLUSTER: &str = "rides";

// Toggles that let a single test drive both the found and the not-found branch of a callback.
static STUB_ROUTE_HEADERS_EMPTY: AtomicBool = AtomicBool::new(false);
static STUB_ROUTE_FILL_SUCCEEDS: AtomicBool = AtomicBool::new(true);
static STUB_ROUTE_HAS_BUILT_ROUTE_CACHE: AtomicBool = AtomicBool::new(true);
// When set, the bulk input route stub reports a direct response instead of a route entry.
static STUB_ROUTE_DIRECT: AtomicBool = AtomicBool::new(false);
thread_local! {
  // Per thread, because tests that clear it would otherwise hide the route state from other tests.
  static STUB_ROUTE_STATE_PRESENT: std::cell::Cell<bool> = const { std::cell::Cell::new(true) };
}

// Decision the setter stubs record, so the tests can assert what reached the ABI boundary.
#[derive(Default)]
struct StubRouteDecision {
  template_id: Option<String>,
  decision: Option<abi::envoy_dynamic_module_type_route_specifier_decision>,
  cluster_name: Option<String>,
  timeout_ms: Option<u64>,
  idle_timeout_ms: Option<u64>,
  max_stream_duration_ms: Option<u64>,
  request_body_buffer_limit: Option<u64>,
  priority: Option<abi::envoy_dynamic_module_type_resource_priority>,
  cluster_not_found_response_code: Option<u32>,
  route_override: Option<String>,
  route_metadata_string: Option<(String, String, String)>,
  route_metadata_number: Option<(String, String, f64)>,
  route_metadata_bool: Option<(String, String, bool)>,
  route_typed_metadata: Option<(String, Vec<u8>)>,
  filter_disabled: Option<(String, bool)>,
  path: Option<String>,
  prefix_rewrite_rule: Option<(
    abi::envoy_dynamic_module_type_route_specifier_rewrite_span,
    String,
    String,
  )>,
  host: Option<String>,
  route_name: Option<String>,
  virtual_cluster: Option<String>,
  request_headers: Vec<(
    String,
    String,
    abi::envoy_dynamic_module_type_route_specifier_header_append_action,
  )>,
  removed_request_headers: Vec<String>,
  response_headers: Vec<(
    String,
    String,
    abi::envoy_dynamic_module_type_route_specifier_header_append_action,
  )>,
  removed_response_headers: Vec<String>,
}

thread_local! {
  // Per thread, so tests running in parallel do not see each other's decision.
  static STUB_ROUTE_DECISION: std::cell::RefCell<StubRouteDecision> =
    std::cell::RefCell::default();
}

// Points the result buffer at a static value and reports it as present.
unsafe fn stub_route_result(
  value: &'static str,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  if !STUB_ROUTE_STATE_PRESENT.get() {
    return false;
  }
  *result = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: value.as_ptr() as *const _,
    length: value.len(),
  };
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_config_get_template_count(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_config_envoy_ptr,
) -> usize {
  1
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_config_get_template_id(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_config_envoy_ptr,
  index: usize,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  if index != 0 {
    return false;
  }
  unsafe { stub_route_result(STUB_ROUTE_TEMPLATE_ID, result) }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_config_get_template_kind(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_config_envoy_ptr,
  template_id: abi::envoy_dynamic_module_type_module_buffer,
) -> abi::envoy_dynamic_module_type_route_specifier_route_kind {
  if unsafe { stub_specifier_string(template_id) } == STUB_ROUTE_TEMPLATE_ID {
    abi::envoy_dynamic_module_type_route_specifier_route_kind::RouteEntry
  } else {
    abi::envoy_dynamic_module_type_route_specifier_route_kind::None
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_config_has_route_override(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_config_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  unsafe { stub_specifier_string(name) == STUB_SPECIFIER_OVERRIDE_NAME }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_config_get_specifier_instance_id(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_config_envoy_ptr,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) {
  unsafe {
    *result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_config_has_built_route_cache(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_config_envoy_ptr,
) -> bool {
  STUB_ROUTE_HAS_BUILT_ROUTE_CACHE.load(std::sync::atomic::Ordering::SeqCst)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_config_register_route_template(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_config_envoy_ptr,
  template_id: abi::envoy_dynamic_module_type_module_buffer,
  serialized_route: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  // Accepts a non-empty identifier with non-empty bytes, so the test can drive both branches.
  unsafe { !stub_specifier_string(template_id).is_empty() && serialized_route.length > 0 }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_config_define_counter(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_config_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_names_length: usize,
  counter_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  unsafe {
    *counter_id_ptr = 1;
  }
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_config_increment_counter(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_config_define_gauge(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_config_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_names_length: usize,
  gauge_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  unsafe {
    *gauge_id_ptr = 2;
  }
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_config_set_gauge(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_config_increment_gauge(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_config_decrement_gauge(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_config_define_histogram(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_config_envoy_ptr,
  _name: abi::envoy_dynamic_module_type_module_buffer,
  _label_names: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_names_length: usize,
  histogram_id_ptr: *mut usize,
) -> abi::envoy_dynamic_module_type_metrics_result {
  unsafe {
    *histogram_id_ptr = 3;
  }
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_config_record_histogram_value(
  _config_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_config_envoy_ptr,
  _id: usize,
  _label_values: *mut abi::envoy_dynamic_module_type_module_buffer,
  _label_values_length: usize,
  _value: u64,
) -> abi::envoy_dynamic_module_type_metrics_result {
  abi::envoy_dynamic_module_type_metrics_result::Success
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_request_headers_size(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
) -> usize {
  if STUB_ROUTE_HEADERS_EMPTY.load(std::sync::atomic::Ordering::SeqCst) {
    0
  } else {
    STUB_ROUTE_HEADERS.len()
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_request_headers(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  result_headers: *mut abi::envoy_dynamic_module_type_envoy_http_header,
) -> bool {
  if !STUB_ROUTE_FILL_SUCCEEDS.load(std::sync::atomic::Ordering::SeqCst) {
    return false;
  }
  // An empty header map is filled successfully with no entries, as Envoy does.
  let count = if STUB_ROUTE_HEADERS_EMPTY.load(std::sync::atomic::Ordering::SeqCst) {
    0
  } else {
    STUB_ROUTE_HEADERS.len()
  };
  for (index, (key, value)) in STUB_ROUTE_HEADERS.iter().take(count).enumerate() {
    unsafe {
      *result_headers.add(index) = abi::envoy_dynamic_module_type_envoy_http_header {
        key_ptr: key.as_ptr() as *mut _,
        key_length: key.len(),
        value_ptr: value.as_ptr() as *mut _,
        value_length: value.len(),
      };
    }
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_request_header_value(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  key: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
  index: usize,
  total_count_out: *mut usize,
) -> bool {
  let key = unsafe { stub_specifier_string(key) };
  let Some((_, value)) = STUB_ROUTE_HEADERS
    .iter()
    .find(|(header_key, _)| *header_key == key.as_bytes())
  else {
    return false;
  };
  unsafe {
    *total_count_out = 1;
  }
  if index != 0 {
    return false;
  }
  unsafe {
    *result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: value.as_ptr() as *const _,
      length: value.len(),
    };
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_attribute_string(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  _attribute_id: abi::envoy_dynamic_module_type_attribute_id,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  unsafe { stub_route_result(STUB_ROUTE_VALUE, result) }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_attribute_int(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  _attribute_id: abi::envoy_dynamic_module_type_attribute_id,
  result: *mut u64,
) -> bool {
  if !STUB_ROUTE_STATE_PRESENT.get() {
    return false;
  }
  unsafe {
    *result = 42;
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_attribute_bool(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  _attribute_id: abi::envoy_dynamic_module_type_attribute_id,
  result: *mut bool,
) -> bool {
  if !STUB_ROUTE_STATE_PRESENT.get() {
    return false;
  }
  unsafe {
    *result = true;
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_dynamic_metadata(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  _filter_name: abi::envoy_dynamic_module_type_module_buffer,
  _path: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  unsafe { stub_route_result(STUB_ROUTE_VALUE, result) }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_dynamic_metadata_number(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  _filter_name: abi::envoy_dynamic_module_type_module_buffer,
  _path: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut f64,
) -> bool {
  if !STUB_ROUTE_STATE_PRESENT.get() {
    return false;
  }
  unsafe {
    *result = 2.5;
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_dynamic_metadata_bool(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  _filter_name: abi::envoy_dynamic_module_type_module_buffer,
  _path: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut bool,
) -> bool {
  if !STUB_ROUTE_STATE_PRESENT.get() {
    return false;
  }
  unsafe {
    *result = true;
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_filter_state_bytes(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  unsafe { stub_route_result(STUB_ROUTE_VALUE, result) }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_random_value(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
) -> u64 {
  STUB_ROUTE_RANDOM_VALUE
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_cluster_host_count(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  _cluster_name: abi::envoy_dynamic_module_type_module_buffer,
  _priority: u32,
  total_count: *mut usize,
  healthy_count: *mut usize,
  degraded_count: *mut usize,
) -> bool {
  if !STUB_ROUTE_STATE_PRESENT.get() {
    return false;
  }
  unsafe {
    *total_count = 5;
    *healthy_count = 4;
    *degraded_count = 1;
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_input_route(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  result: *mut abi::envoy_dynamic_module_type_route_specifier_input_route,
) -> bool {
  if !STUB_ROUTE_STATE_PRESENT.get() {
    return false;
  }
  let buffer = |value: &'static str| abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: value.as_ptr() as *const _,
    length: value.len(),
  };
  unsafe {
    (*result).name = buffer(STUB_SPECIFIER_ROUTE_NAME);
    (*result).virtual_host_name = buffer(STUB_ROUTE_VALUE);
    if STUB_ROUTE_DIRECT.load(std::sync::atomic::Ordering::SeqCst) {
      // A direct response carries a status code and no route entry properties.
      (*result).kind = abi::envoy_dynamic_module_type_route_specifier_route_kind::DirectResponse;
      (*result).response_code = 204;
      return true;
    }
    (*result).kind = abi::envoy_dynamic_module_type_route_specifier_route_kind::RouteEntry;
    (*result).has_metadata = true;
    (*result).cluster_name = buffer(STUB_ROUTE_VALUE);
    (*result).timeout_ms = 1500;
    (*result).has_idle_timeout = true;
    (*result).idle_timeout_ms = 2000;
    (*result).has_max_stream_duration = true;
    (*result).max_stream_duration_ms = 3000;
    (*result).priority = abi::envoy_dynamic_module_type_resource_priority::High;
    (*result).request_body_buffer_limit = 4096;
    (*result).cluster_not_found_response_code = 503;
    (*result).has_metadata_match = true;
    (*result).has_hash_policy = true;
    (*result).has_rate_limits = true;
    (*result).request_mirror_policies_count = 2;
    (*result).response_code = 0;
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_input_route_kind(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
) -> abi::envoy_dynamic_module_type_route_specifier_route_kind {
  abi::envoy_dynamic_module_type_route_specifier_route_kind::RouteEntry
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_input_route_name(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  unsafe { stub_route_result(STUB_SPECIFIER_ROUTE_NAME, result) }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_input_route_virtual_host_name(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  unsafe { stub_route_result(STUB_ROUTE_VALUE, result) }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_input_route_cluster_name(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  unsafe { stub_route_result(STUB_ROUTE_VALUE, result) }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_input_route_timeout(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  timeout_ms: *mut u64,
) -> bool {
  if !STUB_ROUTE_STATE_PRESENT.get() {
    return false;
  }
  unsafe {
    *timeout_ms = 1500;
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_input_route_response_code(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  status_code: *mut u32,
) -> bool {
  if !STUB_ROUTE_STATE_PRESENT.get() {
    return false;
  }
  unsafe {
    *status_code = 302;
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_input_route_redirect_location(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  unsafe { stub_route_result(STUB_ROUTE_VALUE, result) }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_input_route_metadata(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  _ns: abi::envoy_dynamic_module_type_module_buffer,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  unsafe { stub_route_result(STUB_ROUTE_VALUE, result) }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_input_route_metadata_number(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  _ns: abi::envoy_dynamic_module_type_module_buffer,
  _key: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut f64,
) -> bool {
  if !STUB_ROUTE_STATE_PRESENT.get() {
    return false;
  }
  unsafe {
    *result = 1.5;
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_get_selected_template_id(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  unsafe { stub_route_result(STUB_ROUTE_TEMPLATE_ID, result) }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_route_template(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  template_id: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  let template_id = unsafe { stub_specifier_string(template_id) };
  if template_id != STUB_ROUTE_TEMPLATE_ID {
    return false;
  }
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| recorded.template_id = Some(template_id));
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_unset_route_template(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  template_id: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  let template_id = unsafe { stub_specifier_string(template_id) };
  STUB_ROUTE_DECISION.with_borrow_mut(|decision| {
    if decision.template_id.as_deref() != Some(template_id.as_str()) {
      return false;
    }
    decision.template_id = None;
    true
  })
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_decision(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  decision: abi::envoy_dynamic_module_type_route_specifier_decision,
) {
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| recorded.decision = Some(decision));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_cluster_name(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  cluster_name: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| {
    recorded.cluster_name = Some(unsafe { stub_specifier_string(cluster_name) })
  });
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_timeout(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  timeout_ms: u64,
) {
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| recorded.timeout_ms = Some(timeout_ms));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_idle_timeout(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  idle_timeout_ms: u64,
) {
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| recorded.idle_timeout_ms = Some(idle_timeout_ms));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_max_stream_duration(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  max_stream_duration_ms: u64,
) {
  STUB_ROUTE_DECISION
    .with_borrow_mut(|recorded| recorded.max_stream_duration_ms = Some(max_stream_duration_ms));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_request_body_buffer_limit(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  limit_bytes: u64,
) {
  STUB_ROUTE_DECISION
    .with_borrow_mut(|recorded| recorded.request_body_buffer_limit = Some(limit_bytes));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_priority(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  priority: abi::envoy_dynamic_module_type_resource_priority,
) {
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| recorded.priority = Some(priority));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_cluster_not_found_response_code(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  status_code: u32,
) -> bool {
  if !(200 .. 600).contains(&status_code) {
    return false;
  }
  STUB_ROUTE_DECISION
    .with_borrow_mut(|recorded| recorded.cluster_not_found_response_code = Some(status_code));
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_route_override(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  let name = unsafe { stub_specifier_string(name) };
  if name != STUB_SPECIFIER_OVERRIDE_NAME {
    return false;
  }
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| recorded.route_override = Some(name));
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_unset_route_override(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  let name = unsafe { stub_specifier_string(name) };
  STUB_ROUTE_DECISION.with_borrow_mut(|decision| {
    if decision.route_override.as_deref() != Some(name.as_str()) {
      return false;
    }
    decision.route_override = None;
    true
  })
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_route_metadata_string(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  ns: abi::envoy_dynamic_module_type_module_buffer,
  key: abi::envoy_dynamic_module_type_module_buffer,
  value: abi::envoy_dynamic_module_type_module_buffer,
) {
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| {
    recorded.route_metadata_string = Some(unsafe {
      (
        stub_specifier_string(ns),
        stub_specifier_string(key),
        stub_specifier_string(value),
      )
    })
  });
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_route_metadata_number(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  ns: abi::envoy_dynamic_module_type_module_buffer,
  key: abi::envoy_dynamic_module_type_module_buffer,
  value: f64,
) {
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| {
    recorded.route_metadata_number =
      Some(unsafe { (stub_specifier_string(ns), stub_specifier_string(key), value) })
  });
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_route_metadata_bool(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  ns: abi::envoy_dynamic_module_type_module_buffer,
  key: abi::envoy_dynamic_module_type_module_buffer,
  value: bool,
) {
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| {
    recorded.route_metadata_bool =
      Some(unsafe { (stub_specifier_string(ns), stub_specifier_string(key), value) })
  });
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_route_typed_metadata(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  ns: abi::envoy_dynamic_module_type_module_buffer,
  serialized_any: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| {
    recorded.route_typed_metadata = Some(unsafe {
      (
        stub_specifier_string(ns),
        stub_specifier_bytes(serialized_any),
      )
    })
  });
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_filter_disabled(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  filter_name: abi::envoy_dynamic_module_type_module_buffer,
  disabled: bool,
) -> bool {
  let filter_name = unsafe { stub_specifier_string(filter_name) };
  if filter_name.is_empty() {
    return false;
  }
  STUB_ROUTE_DECISION
    .with_borrow_mut(|recorded| recorded.filter_disabled = Some((filter_name, disabled)));
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_path(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  path: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  let path = unsafe { stub_specifier_string(path) };
  if !path.starts_with('/') {
    return false;
  }
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| recorded.path = Some(path));
  true
}

// Maps each key onto a result, so a test can observe every arm of the SDK conversion.
#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_lookup_built_route(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  key: u64,
) -> abi::envoy_dynamic_module_type_route_specifier_built_route_lookup_result {
  match key {
    1 => abi::envoy_dynamic_module_type_route_specifier_built_route_lookup_result::Miss,
    2 => abi::envoy_dynamic_module_type_route_specifier_built_route_lookup_result::Hit,
    3 => abi::envoy_dynamic_module_type_route_specifier_built_route_lookup_result::HitVerify,
    _ => abi::envoy_dynamic_module_type_route_specifier_built_route_lookup_result::Disabled,
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_prefix_rewrite_rule(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  span: abi::envoy_dynamic_module_type_route_specifier_rewrite_span,
  matched: abi::envoy_dynamic_module_type_module_buffer,
  replacement: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  let replacement = unsafe { stub_specifier_string(replacement) };
  if replacement.is_empty() {
    return false;
  }
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| {
    recorded.prefix_rewrite_rule =
      Some((span, unsafe { stub_specifier_string(matched) }, replacement))
  });
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_host(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  host: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  let host = unsafe { stub_specifier_string(host) };
  if host.is_empty() {
    return false;
  }
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| recorded.host = Some(host));
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_route_name(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  route_name: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  let route_name = unsafe { stub_specifier_string(route_name) };
  if route_name.is_empty() {
    return false;
  }
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| recorded.route_name = Some(route_name));
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_set_virtual_cluster(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  virtual_cluster_name: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  let virtual_cluster = unsafe { stub_specifier_string(virtual_cluster_name) };
  if !virtual_cluster.is_empty() && virtual_cluster != STUB_ROUTE_VIRTUAL_CLUSTER {
    return false;
  }
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| recorded.virtual_cluster = Some(virtual_cluster));
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_add_request_header(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  key: abi::envoy_dynamic_module_type_module_buffer,
  value: abi::envoy_dynamic_module_type_module_buffer,
  action: abi::envoy_dynamic_module_type_route_specifier_header_append_action,
) -> bool {
  let key = unsafe { stub_specifier_string(key) };
  if key.starts_with(':') {
    return false;
  }
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| {
    recorded
      .request_headers
      .push((key, unsafe { stub_specifier_string(value) }, action))
  });
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_remove_request_header(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  key: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  let key = unsafe { stub_specifier_string(key) };
  if key.starts_with(':') {
    return false;
  }
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| recorded.removed_request_headers.push(key));
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_add_response_header(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  key: abi::envoy_dynamic_module_type_module_buffer,
  value: abi::envoy_dynamic_module_type_module_buffer,
  action: abi::envoy_dynamic_module_type_route_specifier_header_append_action,
) -> bool {
  let key = unsafe { stub_specifier_string(key) };
  if key.starts_with(':') {
    return false;
  }
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| {
    recorded
      .response_headers
      .push((key, unsafe { stub_specifier_string(value) }, action))
  });
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_route_specifier_remove_response_header(
  _context_envoy_ptr: abi::envoy_dynamic_module_type_route_specifier_context_envoy_ptr,
  key: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  let key = unsafe { stub_specifier_string(key) };
  if key.starts_with(':') {
    return false;
  }
  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| recorded.removed_response_headers.push(key));
  true
}

#[test]
fn test_envoy_dynamic_module_on_route_specifier_config_new_impl() {
  struct TestRouteSpecifierConfig;
  impl route_specifier::RouteSpecifierConfig for TestRouteSpecifierConfig {
    fn on_route(
      &self,
      _ctx: &mut route_specifier::RouteSpecifierContext,
    ) -> route_specifier::OnRouteStatus {
      route_specifier::OnRouteStatus::Continue
    }
  }

  let mut new_fn: NewRouteSpecifierConfigFunction =
    |_, _, _| Some(Box::new(TestRouteSpecifierConfig));
  let result = route_specifier::envoy_dynamic_module_on_route_specifier_config_new_impl(
    std::ptr::null_mut(),
    "test_route_specifier",
    b"config",
    &new_fn,
  );
  assert!(!result.is_null());
  unsafe {
    route_specifier::envoy_dynamic_module_on_route_specifier_config_destroy(result);
  }

  // None should result in a null pointer (e.g. unknown specifier name).
  new_fn = |_, _, _| None;
  let result = route_specifier::envoy_dynamic_module_on_route_specifier_config_new_impl(
    std::ptr::null_mut(),
    "test_route_specifier",
    b"config",
    &new_fn,
  );
  assert!(result.is_null());
}

#[test]
fn test_envoy_dynamic_module_on_route_specifier_config_destroy() {
  // This test ensures the wrapped trait object is dropped exactly once on `_destroy`.
  static DROP_COUNT: AtomicU32 = AtomicU32::new(0);
  struct TestRouteSpecifierConfig;
  impl route_specifier::RouteSpecifierConfig for TestRouteSpecifierConfig {
    fn on_route(
      &self,
      _ctx: &mut route_specifier::RouteSpecifierContext,
    ) -> route_specifier::OnRouteStatus {
      route_specifier::OnRouteStatus::Continue
    }
  }
  impl Drop for TestRouteSpecifierConfig {
    fn drop(&mut self) {
      DROP_COUNT.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
    }
  }

  let new_fn: NewRouteSpecifierConfigFunction = |_, _, _| Some(Box::new(TestRouteSpecifierConfig));
  let config_ptr = route_specifier::envoy_dynamic_module_on_route_specifier_config_new_impl(
    std::ptr::null_mut(),
    "test_route_specifier",
    b"",
    &new_fn,
  );
  assert!(!config_ptr.is_null());
  unsafe {
    route_specifier::envoy_dynamic_module_on_route_specifier_config_destroy(config_ptr);
  }
  assert_eq!(1, DROP_COUNT.load(std::sync::atomic::Ordering::SeqCst));
}

#[test]
fn test_envoy_dynamic_module_on_route_specifier_on_route() {
  // Drives the route hook through the FFI entry point so the boxed trait object, the context
  // wrapper, and the returned status are all exercised.
  static CONFIG_BYTES_SEEN: std::sync::Mutex<Vec<u8>> = std::sync::Mutex::new(Vec::new());
  static RANDOM_VALUE_SEEN: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);

  struct TestRouteSpecifierConfig {
    status: route_specifier::OnRouteStatus,
  }
  impl route_specifier::RouteSpecifierConfig for TestRouteSpecifierConfig {
    fn on_route(
      &self,
      ctx: &mut route_specifier::RouteSpecifierContext,
    ) -> route_specifier::OnRouteStatus {
      RANDOM_VALUE_SEEN.store(ctx.get_random_value(), std::sync::atomic::Ordering::SeqCst);
      self.status
    }
  }

  let new_fn: NewRouteSpecifierConfigFunction = |_, config, _| {
    CONFIG_BYTES_SEEN.lock().unwrap().extend_from_slice(config);
    Some(Box::new(TestRouteSpecifierConfig {
      status: route_specifier::OnRouteStatus::StopIteration,
    }))
  };
  let config_ptr = route_specifier::envoy_dynamic_module_on_route_specifier_config_new_impl(
    std::ptr::null_mut(),
    "test_route_specifier",
    b"prefix",
    &new_fn,
  );
  assert!(!config_ptr.is_null());
  assert_eq!(
    b"prefix".as_slice(),
    CONFIG_BYTES_SEEN.lock().unwrap().as_slice()
  );

  let status = unsafe {
    route_specifier::envoy_dynamic_module_on_route_specifier_on_route(
      config_ptr,
      std::ptr::null_mut(),
    )
  };
  assert_eq!(
    abi::envoy_dynamic_module_type_route_specifier_on_route_status::StopIteration,
    status
  );
  assert_eq!(
    STUB_ROUTE_RANDOM_VALUE,
    RANDOM_VALUE_SEEN.load(std::sync::atomic::Ordering::SeqCst)
  );
  unsafe {
    route_specifier::envoy_dynamic_module_on_route_specifier_config_destroy(config_ptr);
  }

  // A config that lets the chain carry on maps to the Continue status across the ABI.
  let new_fn: NewRouteSpecifierConfigFunction = |_, _, _| {
    Some(Box::new(TestRouteSpecifierConfig {
      status: route_specifier::OnRouteStatus::Continue,
    }))
  };
  let config_ptr = route_specifier::envoy_dynamic_module_on_route_specifier_config_new_impl(
    std::ptr::null_mut(),
    "test_route_specifier",
    b"",
    &new_fn,
  );
  let status = unsafe {
    route_specifier::envoy_dynamic_module_on_route_specifier_on_route(
      config_ptr,
      std::ptr::null_mut(),
    )
  };
  assert_eq!(
    abi::envoy_dynamic_module_type_route_specifier_on_route_status::Continue,
    status
  );
  unsafe {
    route_specifier::envoy_dynamic_module_on_route_specifier_config_destroy(config_ptr);
  }

  // A config that asks matching to carry on maps to the StopIterationAndSkipRoute status across
  // the ABI.
  let new_fn: NewRouteSpecifierConfigFunction = |_, _, _| {
    Some(Box::new(TestRouteSpecifierConfig {
      status: route_specifier::OnRouteStatus::StopIterationAndSkipRoute,
    }))
  };
  let config_ptr = route_specifier::envoy_dynamic_module_on_route_specifier_config_new_impl(
    std::ptr::null_mut(),
    "test_route_specifier",
    b"",
    &new_fn,
  );
  let status = unsafe {
    route_specifier::envoy_dynamic_module_on_route_specifier_on_route(
      config_ptr,
      std::ptr::null_mut(),
    )
  };
  assert_eq!(
    abi::envoy_dynamic_module_type_route_specifier_on_route_status::StopIterationAndSkipRoute,
    status
  );
  unsafe {
    route_specifier::envoy_dynamic_module_on_route_specifier_config_destroy(config_ptr);
  }
}

#[test]
fn test_envoy_dynamic_module_on_route_specifier_user_data_discard() {
  // Drives the user data discard hook through the FFI entry point, so the boxed trait object gets
  // the value Envoy hands back.
  static DISCARDED: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);
  struct DiscardingConfig;
  impl route_specifier::RouteSpecifierConfig for DiscardingConfig {
    fn on_route(
      &self,
      _ctx: &mut route_specifier::RouteSpecifierContext,
    ) -> route_specifier::OnRouteStatus {
      route_specifier::OnRouteStatus::Continue
    }
    fn on_user_data_discard(&self, user_data: u64) {
      DISCARDED.store(user_data, std::sync::atomic::Ordering::SeqCst);
    }
  }
  struct DefaultConfig;
  impl route_specifier::RouteSpecifierConfig for DefaultConfig {
    fn on_route(
      &self,
      _ctx: &mut route_specifier::RouteSpecifierContext,
    ) -> route_specifier::OnRouteStatus {
      route_specifier::OnRouteStatus::Continue
    }
  }

  let new_fn: NewRouteSpecifierConfigFunction = |_, _, _| Some(Box::new(DiscardingConfig));
  let config_ptr = route_specifier::envoy_dynamic_module_on_route_specifier_config_new_impl(
    std::ptr::null_mut(),
    "test_route_specifier",
    b"",
    &new_fn,
  );
  assert!(!config_ptr.is_null());
  unsafe {
    route_specifier::envoy_dynamic_module_on_route_specifier_user_data_discard(config_ptr, 42);
  }
  assert_eq!(42, DISCARDED.load(std::sync::atomic::Ordering::SeqCst));
  unsafe {
    route_specifier::envoy_dynamic_module_on_route_specifier_config_destroy(config_ptr);
  }

  // The default hook takes the value without panicking.
  route_specifier::RouteSpecifierConfig::on_user_data_discard(&DefaultConfig, 7);
}

#[test]
fn test_envoy_dynamic_module_on_route_specifier_on_route_recovers_from_panic() {
  // Resolution runs on worker threads, so a panic must be caught at the FFI boundary and reported
  // as an error rather than unwinding across the ABI.
  struct PanicConfig;
  impl route_specifier::RouteSpecifierConfig for PanicConfig {
    fn on_route(
      &self,
      _ctx: &mut route_specifier::RouteSpecifierContext,
    ) -> route_specifier::OnRouteStatus {
      panic!("intentional panic in on_route");
    }
  }

  STUB_ROUTE_DECISION.with_borrow_mut(|recorded| recorded.decision = None);
  let config: Box<dyn route_specifier::RouteSpecifierConfig> = Box::new(PanicConfig);
  let config_ptr = Box::into_raw(Box::new(config)) as *const std::ffi::c_void;
  let status = unsafe {
    route_specifier::envoy_dynamic_module_on_route_specifier_on_route(
      config_ptr,
      std::ptr::null_mut(),
    )
  };
  // The panic records the Error decision, which Envoy resolves through the failure policy, so
  // the returned status is not acted on.
  assert_eq!(
    Some(abi::envoy_dynamic_module_type_route_specifier_decision::Error),
    STUB_ROUTE_DECISION.with_borrow(|recorded| recorded.decision)
  );
  assert_eq!(
    abi::envoy_dynamic_module_type_route_specifier_on_route_status::Continue,
    status
  );
  unsafe {
    route_specifier::envoy_dynamic_module_on_route_specifier_config_destroy(config_ptr);
  }
}

#[test]
fn test_route_specifier_context_reads_request_state() {
  let ctx = unsafe { route_specifier::RouteSpecifierContext::new(std::ptr::null_mut()) };

  STUB_ROUTE_HEADERS_EMPTY.store(false, std::sync::atomic::Ordering::SeqCst);
  STUB_ROUTE_FILL_SUCCEEDS.store(true, std::sync::atomic::Ordering::SeqCst);
  STUB_ROUTE_STATE_PRESENT.set(true);

  assert_eq!(2, ctx.get_request_headers_count());
  let headers = ctx
    .get_all_request_headers()
    .expect("request headers present");
  assert_eq!(2, headers.len());
  assert_eq!(headers[0].0, b":path");
  assert_eq!(headers[0].1, b"/index");
  assert_eq!(ctx.get_request_header(":path").unwrap(), b"/index");
  let (value, total_count) = ctx.get_request_header_value("env", 0).unwrap();
  assert_eq!(value, b"prod");
  assert_eq!(1, total_count);
  assert!(ctx.get_request_header_value("env", 1).is_none());
  assert!(ctx.get_request_header("missing").is_none());

  assert_eq!(STUB_ROUTE_RANDOM_VALUE, ctx.get_random_value());
  assert_eq!(
    ctx
      .get_attribute_string(abi::envoy_dynamic_module_type_attribute_id::RequestPath)
      .unwrap(),
    STUB_ROUTE_VALUE.as_bytes()
  );
  assert_eq!(
    Some(42),
    ctx.get_attribute_int(abi::envoy_dynamic_module_type_attribute_id::RequestPath)
  );
  assert_eq!(
    Some(true),
    ctx.get_attribute_bool(abi::envoy_dynamic_module_type_attribute_id::RequestPath)
  );
  assert_eq!(
    ctx.get_dynamic_metadata_string("filter", "key").unwrap(),
    STUB_ROUTE_VALUE.as_bytes()
  );
  assert_eq!(Some(2.5), ctx.get_dynamic_metadata_number("filter", "key"));
  assert_eq!(Some(true), ctx.get_dynamic_metadata_bool("filter", "key"));
  assert_eq!(
    ctx.get_filter_state_bytes("key").unwrap(),
    STUB_ROUTE_VALUE.as_bytes()
  );
  let host_count = ctx.get_cluster_host_count("cluster", 0).unwrap();
  assert_eq!(5, host_count.total);
  assert_eq!(4, host_count.healthy);
  assert_eq!(1, host_count.degraded);

  // An empty header map yields an empty vector, while an absent map yields an error, so a caller
  // cannot confuse the two.
  STUB_ROUTE_HEADERS_EMPTY.store(true, std::sync::atomic::Ordering::SeqCst);
  assert!(ctx
    .get_all_request_headers()
    .expect("empty header map")
    .is_empty());
  STUB_ROUTE_HEADERS_EMPTY.store(false, std::sync::atomic::Ordering::SeqCst);
  STUB_ROUTE_FILL_SUCCEEDS.store(false, std::sync::atomic::Ordering::SeqCst);
  assert!(ctx.get_all_request_headers().is_err());
  STUB_ROUTE_FILL_SUCCEEDS.store(true, std::sync::atomic::Ordering::SeqCst);

  // The view over a caller owned buffer reads the same headers, and the buffer is reused across
  // calls whatever the previous call left in it.
  let mut buf = Vec::new();
  {
    let view = ctx
      .get_request_headers_into(&mut buf)
      .expect("request headers present");
    assert_eq!(2, view.len());
    assert!(!view.is_empty());
    let (key, value) = view.get(0).unwrap();
    assert_eq!(key, b":path");
    assert_eq!(value, b"/index");
    assert!(view.get(2).is_none());
    assert_eq!(2, view.iter().count());
  }
  STUB_ROUTE_HEADERS_EMPTY.store(true, std::sync::atomic::Ordering::SeqCst);
  assert!(ctx
    .get_request_headers_into(&mut buf)
    .expect("empty header map")
    .is_empty());
  STUB_ROUTE_HEADERS_EMPTY.store(false, std::sync::atomic::Ordering::SeqCst);
  STUB_ROUTE_FILL_SUCCEEDS.store(false, std::sync::atomic::Ordering::SeqCst);
  assert_eq!(
    Some(route_specifier::FillError::Unavailable),
    ctx.get_request_headers_into(&mut buf).err()
  );
  STUB_ROUTE_FILL_SUCCEEDS.store(true, std::sync::atomic::Ordering::SeqCst);
  assert_eq!(
    2,
    ctx
      .get_request_headers_into(&mut buf)
      .expect("request headers present")
      .len()
  );

  // Absent state is reported as such rather than as a default value.
  STUB_ROUTE_STATE_PRESENT.set(false);
  assert!(ctx
    .get_attribute_string(abi::envoy_dynamic_module_type_attribute_id::RequestPath)
    .is_none());
  assert!(ctx
    .get_attribute_int(abi::envoy_dynamic_module_type_attribute_id::RequestPath)
    .is_none());
  assert!(ctx
    .get_attribute_bool(abi::envoy_dynamic_module_type_attribute_id::RequestPath)
    .is_none());
  assert!(ctx.get_dynamic_metadata_string("filter", "key").is_none());
  assert!(ctx.get_dynamic_metadata_number("filter", "key").is_none());
  assert!(ctx.get_dynamic_metadata_bool("filter", "key").is_none());
  assert!(ctx.get_filter_state_bytes("key").is_none());
  assert!(ctx.get_cluster_host_count("cluster", 0).is_none());
  STUB_ROUTE_STATE_PRESENT.set(true);
}

#[test]
fn test_route_specifier_context_reads_input_route_in_one_call() {
  let ctx = unsafe { route_specifier::RouteSpecifierContext::new(std::ptr::null_mut()) };
  STUB_ROUTE_STATE_PRESENT.set(true);

  let input = ctx.input_route().unwrap();
  assert_eq!(route_specifier::RouteKind::RouteEntry, input.kind);
  assert_eq!(input.name, STUB_SPECIFIER_ROUTE_NAME.as_bytes());
  assert_eq!(input.virtual_host_name, STUB_ROUTE_VALUE.as_bytes());
  assert!(input.has_metadata);
  assert_eq!(input.cluster_name.unwrap(), STUB_ROUTE_VALUE.as_bytes());
  assert_eq!(Some(std::time::Duration::from_millis(1500)), input.timeout);
  assert_eq!(
    Some(std::time::Duration::from_millis(2000)),
    input.idle_timeout
  );
  assert_eq!(
    Some(std::time::Duration::from_millis(3000)),
    input.max_stream_duration
  );
  assert_eq!(
    Some(route_specifier::ResourcePriority::High),
    input.priority
  );
  assert_eq!(Some(4096), input.request_body_buffer_limit);
  assert_eq!(Some(503), input.cluster_not_found_response_code);
  assert!(input.has_metadata_match);
  assert!(input.has_hash_policy);
  assert!(input.has_rate_limits);
  assert_eq!(2, input.request_mirror_policies_count);
  // A route entry carries no status code of its own.
  assert_eq!(None, input.response_code);

  // A direct response carries a status code and no route entry properties.
  STUB_ROUTE_DIRECT.store(true, std::sync::atomic::Ordering::SeqCst);
  let direct = ctx.input_route().unwrap();
  assert_eq!(route_specifier::RouteKind::DirectResponse, direct.kind);
  assert_eq!(Some(204), direct.response_code);
  assert!(direct.cluster_name.is_none());
  assert!(direct.timeout.is_none());
  assert!(direct.idle_timeout.is_none());
  assert!(direct.max_stream_duration.is_none());
  assert!(direct.priority.is_none());
  assert!(direct.request_body_buffer_limit.is_none());
  assert!(direct.cluster_not_found_response_code.is_none());
  STUB_ROUTE_DIRECT.store(false, std::sync::atomic::Ordering::SeqCst);

  STUB_ROUTE_STATE_PRESENT.set(false);
  assert!(ctx.input_route().is_none());
  STUB_ROUTE_STATE_PRESENT.set(true);
}

#[test]
fn test_route_specifier_context_reads_input_route() {
  let ctx = unsafe { route_specifier::RouteSpecifierContext::new(std::ptr::null_mut()) };
  STUB_ROUTE_STATE_PRESENT.set(true);

  assert_eq!(
    route_specifier::RouteKind::RouteEntry,
    ctx.input_route_kind()
  );
  assert_eq!(
    ctx.input_route_name().unwrap(),
    STUB_SPECIFIER_ROUTE_NAME.as_bytes()
  );
  assert_eq!(
    ctx.input_route_virtual_host_name().unwrap(),
    STUB_ROUTE_VALUE.as_bytes()
  );
  assert_eq!(
    ctx.input_route_cluster_name().unwrap(),
    STUB_ROUTE_VALUE.as_bytes()
  );
  assert_eq!(
    ctx.input_route_redirect_location().unwrap(),
    STUB_ROUTE_VALUE.as_bytes()
  );
  assert_eq!(
    ctx.selected_template_id().unwrap(),
    STUB_ROUTE_TEMPLATE_ID.as_bytes()
  );
  assert_eq!(
    Some(std::time::Duration::from_millis(1500)),
    ctx.input_route_timeout()
  );
  assert_eq!(Some(302), ctx.input_route_response_code());
  assert_eq!(
    ctx.input_route_metadata_string("ns", "key").unwrap(),
    STUB_ROUTE_VALUE.as_bytes()
  );
  assert_eq!(Some(1.5), ctx.input_route_metadata_number("ns", "key"));

  STUB_ROUTE_STATE_PRESENT.set(false);
  assert!(ctx.input_route_name().is_none());
  assert!(ctx.input_route_virtual_host_name().is_none());
  assert!(ctx.input_route_cluster_name().is_none());
  assert!(ctx.input_route_redirect_location().is_none());
  assert!(ctx.selected_template_id().is_none());
  assert!(ctx.input_route_timeout().is_none());
  assert!(ctx.input_route_response_code().is_none());
  assert!(ctx.input_route_metadata_string("ns", "key").is_none());
  assert!(ctx.input_route_metadata_number("ns", "key").is_none());
  STUB_ROUTE_STATE_PRESENT.set(true);
}

#[test]
fn test_route_specifier_context_records_decision() {
  let mut ctx = unsafe { route_specifier::RouteSpecifierContext::new(std::ptr::null_mut()) };

  assert!(ctx.select_template(STUB_ROUTE_TEMPLATE_ID));
  assert!(!ctx.select_template("unknown"));
  // Unselecting the selected template reverts it; a second unselect has nothing to match. The
  // final selection is what the assertions below observe.
  assert!(ctx.unselect_template(STUB_ROUTE_TEMPLATE_ID));
  assert!(!ctx.unselect_template(STUB_ROUTE_TEMPLATE_ID));
  assert!(ctx.select_template(STUB_ROUTE_TEMPLATE_ID));
  ctx.set_decision(route_specifier::RouteDecision::NoRoute);
  assert!(ctx.set_cluster_name("cluster_a"));
  ctx.set_timeout(std::time::Duration::from_millis(250));
  ctx.set_idle_timeout(std::time::Duration::from_millis(500));
  ctx.set_max_stream_duration(std::time::Duration::from_millis(750));
  ctx.set_request_body_buffer_limit(1024);
  ctx.set_priority(route_specifier::ResourcePriority::High);
  assert!(ctx.set_cluster_not_found_response_code(404));
  assert!(!ctx.set_cluster_not_found_response_code(99));
  assert!(ctx.set_route_override(STUB_SPECIFIER_OVERRIDE_NAME));
  assert!(!ctx.set_route_override("unknown"));
  // Unsetting the selected override reverts it; a second unset has nothing to match. The final
  // selection is what the assertions below observe.
  assert!(ctx.unset_route_override(STUB_SPECIFIER_OVERRIDE_NAME));
  assert!(!ctx.unset_route_override(STUB_SPECIFIER_OVERRIDE_NAME));
  assert!(ctx.set_route_override(STUB_SPECIFIER_OVERRIDE_NAME));
  ctx.set_route_metadata_string("ns", "key", "value");
  ctx.set_route_metadata_number("ns", "num", 1.5);
  ctx.set_route_metadata_bool("ns", "flag", true);
  assert!(ctx.set_route_typed_metadata("ns", b"serialized"));
  assert!(ctx.set_filter_disabled("filter", true));
  assert!(!ctx.set_filter_disabled("", true));
  assert!(ctx.set_path("/rewritten"));
  assert!(!ctx.set_path("rewritten"));
  for (key, result) in [
    (0, route_specifier::BuiltRouteLookupResult::Disabled),
    (1, route_specifier::BuiltRouteLookupResult::Miss),
    (2, route_specifier::BuiltRouteLookupResult::Hit),
    (3, route_specifier::BuiltRouteLookupResult::HitVerify),
  ] {
    assert_eq!(result, ctx.lookup_built_route(key));
  }
  assert!(ctx.set_prefix_rewrite_rule(route_specifier::RewriteSpan::WholePath, "", "/fixed"));
  assert_eq!(
    Some((
      abi::envoy_dynamic_module_type_route_specifier_rewrite_span::WholePath,
      String::new(),
      "/fixed".to_string()
    )),
    STUB_ROUTE_DECISION.with_borrow(|recorded| recorded.prefix_rewrite_rule.clone())
  );
  assert!(!ctx.set_prefix_rewrite_rule(route_specifier::RewriteSpan::Literal, "/api", ""));
  assert!(ctx.set_prefix_rewrite_rule(route_specifier::RewriteSpan::Literal, "/api", "/internal"));
  assert!(ctx.set_host("example.com"));
  assert!(!ctx.set_host(""));
  assert!(ctx.set_route_name("module_route"));
  assert!(!ctx.set_route_name(""));
  assert!(!ctx.set_virtual_cluster("unknown"));
  assert!(ctx.set_virtual_cluster(""));
  assert_eq!(
    Some(String::new()),
    STUB_ROUTE_DECISION.with_borrow(|recorded| recorded.virtual_cluster.clone())
  );
  assert!(ctx.set_virtual_cluster(STUB_ROUTE_VIRTUAL_CLUSTER));
  assert!(ctx.add_request_header(
    "x-add",
    "value",
    route_specifier::HeaderAppendAction::AddIfAbsent
  ));
  assert!(!ctx.add_request_header(
    ":path",
    "value",
    route_specifier::HeaderAppendAction::AddIfAbsent
  ));
  assert!(ctx.remove_request_header("x-remove"));
  assert!(!ctx.remove_request_header(":path"));
  assert!(ctx.add_response_header(
    "x-resp",
    "value",
    route_specifier::HeaderAppendAction::OverwriteIfExistsOrAdd
  ));
  assert!(!ctx.add_response_header(
    ":status",
    "value",
    route_specifier::HeaderAppendAction::OverwriteIfExistsOrAdd
  ));
  assert!(ctx.remove_response_header("x-resp-remove"));
  assert!(!ctx.remove_response_header(":status"));

  let decision = STUB_ROUTE_DECISION.take();
  assert_eq!(
    Some(STUB_ROUTE_TEMPLATE_ID.to_string()),
    decision.template_id
  );
  assert_eq!(
    Some(abi::envoy_dynamic_module_type_route_specifier_decision::NoRoute),
    decision.decision
  );
  assert_eq!(Some("cluster_a".to_string()), decision.cluster_name);
  assert_eq!(Some(250), decision.timeout_ms);
  assert_eq!(Some(500), decision.idle_timeout_ms);
  assert_eq!(Some(750), decision.max_stream_duration_ms);
  assert_eq!(Some(1024), decision.request_body_buffer_limit);
  assert_eq!(
    Some(abi::envoy_dynamic_module_type_resource_priority::High),
    decision.priority
  );
  assert_eq!(Some(404), decision.cluster_not_found_response_code);
  assert_eq!(
    Some(STUB_SPECIFIER_OVERRIDE_NAME.to_string()),
    decision.route_override
  );
  assert_eq!(
    Some(("ns".to_string(), "key".to_string(), "value".to_string())),
    decision.route_metadata_string
  );
  assert_eq!(
    Some(("ns".to_string(), "num".to_string(), 1.5)),
    decision.route_metadata_number
  );
  assert_eq!(
    Some(("ns".to_string(), "flag".to_string(), true)),
    decision.route_metadata_bool
  );
  assert_eq!(
    Some(("ns".to_string(), b"serialized".to_vec())),
    decision.route_typed_metadata
  );
  assert_eq!(Some(("filter".to_string(), true)), decision.filter_disabled);
  assert_eq!(Some("/rewritten".to_string()), decision.path);
  assert_eq!(
    Some((
      abi::envoy_dynamic_module_type_route_specifier_rewrite_span::Literal,
      "/api".to_string(),
      "/internal".to_string()
    )),
    decision.prefix_rewrite_rule
  );
  assert_eq!(Some("example.com".to_string()), decision.host);
  assert_eq!(Some("module_route".to_string()), decision.route_name);
  assert_eq!(
    Some(STUB_ROUTE_VIRTUAL_CLUSTER.to_string()),
    decision.virtual_cluster
  );
  assert_eq!(
    vec![(
      "x-add".to_string(),
      "value".to_string(),
      abi::envoy_dynamic_module_type_route_specifier_header_append_action::AddIfAbsent
    )],
    decision.request_headers
  );
  assert_eq!(
    vec!["x-remove".to_string()],
    decision.removed_request_headers
  );
  assert_eq!(
    vec![(
      "x-resp".to_string(),
      "value".to_string(),
      abi::envoy_dynamic_module_type_route_specifier_header_append_action::OverwriteIfExistsOrAdd
    )],
    decision.response_headers
  );
  assert_eq!(
    vec!["x-resp-remove".to_string()],
    decision.removed_response_headers
  );
}

#[test]
fn test_envoy_route_specifier_config_impl() {
  // The declaration getters and the metrics definitions run against the stubbed callbacks, which
  // is the same path a module takes while its configuration is being created.
  static CONFIG_SEEN: std::sync::Mutex<
    Option<std::sync::Arc<dyn route_specifier::EnvoyRouteSpecifierConfig>>,
  > = std::sync::Mutex::new(None);

  struct TestRouteSpecifierConfig;
  impl route_specifier::RouteSpecifierConfig for TestRouteSpecifierConfig {
    fn on_route(
      &self,
      _ctx: &mut route_specifier::RouteSpecifierContext,
    ) -> route_specifier::OnRouteStatus {
      route_specifier::OnRouteStatus::Continue
    }
  }

  let new_fn: NewRouteSpecifierConfigFunction = |_, _, envoy_config| {
    *CONFIG_SEEN.lock().unwrap() = Some(envoy_config);
    Some(Box::new(TestRouteSpecifierConfig))
  };
  let config_ptr = route_specifier::envoy_dynamic_module_on_route_specifier_config_new_impl(
    std::ptr::null_mut(),
    "test_route_specifier",
    b"",
    &new_fn,
  );
  assert!(!config_ptr.is_null());
  let config = CONFIG_SEEN.lock().unwrap().clone().unwrap();

  assert_eq!(
    vec![STUB_ROUTE_TEMPLATE_ID.to_string()],
    config.template_ids()
  );
  assert_eq!(
    route_specifier::RouteKind::RouteEntry,
    config.template_kind(STUB_ROUTE_TEMPLATE_ID)
  );
  assert_eq!(
    route_specifier::RouteKind::None,
    config.template_kind("unknown")
  );
  assert!(config.has_route_override(STUB_SPECIFIER_OVERRIDE_NAME));
  assert!(!config.has_route_override("unknown"));
  assert!(config.has_built_route_cache());
  STUB_ROUTE_HAS_BUILT_ROUTE_CACHE.store(false, std::sync::atomic::Ordering::SeqCst);
  assert!(!config.has_built_route_cache());
  STUB_ROUTE_HAS_BUILT_ROUTE_CACHE.store(true, std::sync::atomic::Ordering::SeqCst);
  assert!(config.register_route_template("built", &[1, 2, 3]));
  assert!(!config.register_route_template("", &[1, 2, 3]));
  assert!(!config.register_route_template("built", &[]));

  let counter = config.define_counter("counter").unwrap();
  let counter_vec = config
    .define_counter_vec("counter_vec", &["label"])
    .unwrap();
  let gauge = config.define_gauge("gauge").unwrap();
  let gauge_vec = config.define_gauge_vec("gauge_vec", &["label"]).unwrap();
  let histogram = config.define_histogram("histogram").unwrap();
  let histogram_vec = config
    .define_histogram_vec("histogram_vec", &["label"])
    .unwrap();

  assert!(config.increment_counter(counter, 1).is_ok());
  assert!(config.increment_counter_vec(counter_vec, &["a"], 1).is_ok());
  assert!(config.set_gauge(gauge, 1).is_ok());
  assert!(config.set_gauge_vec(gauge_vec, &["a"], 1).is_ok());
  assert!(config.increase_gauge(gauge, 1).is_ok());
  assert!(config.increase_gauge_vec(gauge_vec, &["a"], 1).is_ok());
  assert!(config.decrease_gauge(gauge, 1).is_ok());
  assert!(config.decrease_gauge_vec(gauge_vec, &["a"], 1).is_ok());
  assert!(config.record_histogram_value(histogram, 1).is_ok());
  assert!(config
    .record_histogram_value_vec(histogram_vec, &["a"], 1)
    .is_ok());

  unsafe {
    route_specifier::envoy_dynamic_module_on_route_specifier_config_destroy(config_ptr);
  }
}

// =============================================================================
// Resource Monitor
// =============================================================================

thread_local! {
  // The id of the last scheduler created on this thread.
  static LAST_RESOURCE_MONITOR_SCHEDULER_ID: std::cell::Cell<u64> =
    const { std::cell::Cell::new(0) };
}

// A scheduler can be used and dropped on any thread, so its events are kept per scheduler id.
static NEXT_RESOURCE_MONITOR_SCHEDULER_ID: std::sync::atomic::AtomicU64 =
  std::sync::atomic::AtomicU64::new(1);
static RESOURCE_MONITOR_SCHEDULER_EVENTS: std::sync::Mutex<Vec<(u64, String)>> =
  std::sync::Mutex::new(Vec::new());

// Stands for the Envoy side configuration, so the stubs can check that the SDK passes it on.
fn resource_monitor_envoy_config(
) -> abi::envoy_dynamic_module_type_resource_monitor_config_envoy_ptr {
  static ENVOY_CONFIG: u8 = 0;
  &ENVOY_CONFIG as *const u8 as *mut _
}

fn record_resource_monitor_scheduler_event(
  scheduler: abi::envoy_dynamic_module_type_resource_monitor_config_scheduler_module_ptr,
  event: String,
) {
  let id = unsafe { *(scheduler as *const u64) };
  RESOURCE_MONITOR_SCHEDULER_EVENTS
    .lock()
    .unwrap_or_else(std::sync::PoisonError::into_inner)
    .push((id, event));
}

fn resource_monitor_scheduler_events(id: u64) -> Vec<String> {
  RESOURCE_MONITOR_SCHEDULER_EVENTS
    .lock()
    .unwrap_or_else(std::sync::PoisonError::into_inner)
    .iter()
    .filter(|(event_id, _)| *event_id == id)
    .map(|(_, event)| event.clone())
    .collect()
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_resource_monitor_config_scheduler_new(
  config_envoy_ptr: abi::envoy_dynamic_module_type_resource_monitor_config_envoy_ptr,
) -> abi::envoy_dynamic_module_type_resource_monitor_config_scheduler_module_ptr {
  assert_eq!(config_envoy_ptr, resource_monitor_envoy_config());
  let id = NEXT_RESOURCE_MONITOR_SCHEDULER_ID.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
  LAST_RESOURCE_MONITOR_SCHEDULER_ID.set(id);
  Box::into_raw(Box::new(id)) as *mut std::ffi::c_void
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_resource_monitor_config_scheduler_report_resource_usage(
  scheduler: abi::envoy_dynamic_module_type_resource_monitor_config_scheduler_module_ptr,
  resource_pressure: f64,
) {
  record_resource_monitor_scheduler_event(scheduler, format!("usage {resource_pressure}"));
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_resource_monitor_config_scheduler_report_failure(
  scheduler: abi::envoy_dynamic_module_type_resource_monitor_config_scheduler_module_ptr,
) {
  record_resource_monitor_scheduler_event(scheduler, "failure".to_string());
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_resource_monitor_config_scheduler_delete(
  scheduler: abi::envoy_dynamic_module_type_resource_monitor_config_scheduler_module_ptr,
) {
  record_resource_monitor_scheduler_event(scheduler, "delete".to_string());
  unsafe { drop(Box::from_raw(scheduler as *mut u64)) };
}

fn resource_monitor_envoy_config_handle() -> resource_monitor::EnvoyResourceMonitorConfig {
  unsafe { resource_monitor::EnvoyResourceMonitorConfig::new(resource_monitor_envoy_config()) }
}

struct TestResourceMonitor(resource_monitor::ResourceMonitorUpdate);

impl resource_monitor::ResourceMonitor for TestResourceMonitor {
  fn update_resource_usage(&self) -> resource_monitor::ResourceMonitorUpdate {
    self.0
  }
}

fn update_resource_monitor(
  monitor: Box<dyn resource_monitor::ResourceMonitor>,
) -> (
  abi::envoy_dynamic_module_type_resource_monitor_update_status,
  f64,
) {
  let config_ptr = wrap_into_c_void_ptr!(resource_monitor::ModuleResourceMonitor::Refresh(monitor));
  // Envoy reads the pressure only on Success, so a marker value shows whether the hook wrote it.
  let mut resource_pressure = -7.0;
  let status = unsafe {
    resource_monitor::envoy_dynamic_module_on_resource_monitor_update_resource_usage(
      resource_monitor_envoy_config(),
      config_ptr,
      &mut resource_pressure,
    )
  };
  unsafe {
    resource_monitor::envoy_dynamic_module_on_resource_monitor_config_destroy(config_ptr);
  }
  (status, resource_pressure)
}

#[test]
fn test_resource_monitor_config_new_and_destroy() {
  static DROPPED: AtomicUsize = AtomicUsize::new(0);

  struct DroppedMonitor;
  impl Drop for DroppedMonitor {
    fn drop(&mut self) {
      DROPPED.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
    }
  }
  impl resource_monitor::ResourceMonitor for DroppedMonitor {
    fn update_resource_usage(&self) -> resource_monitor::ResourceMonitorUpdate {
      resource_monitor::ResourceMonitorUpdate::Failure
    }
  }

  let new_fn: NewResourceMonitorConfigFunction = |name, config, _envoy_config| {
    assert_eq!(config, b"config");
    (name == "monitor")
      .then(|| Box::new(DroppedMonitor) as Box<dyn resource_monitor::ResourceMonitor>)
  };
  let mut envoy_config = resource_monitor_envoy_config_handle();

  let config_ptr = resource_monitor::envoy_dynamic_module_on_resource_monitor_config_new_impl(
    "unknown",
    b"config",
    &mut envoy_config,
    Some(&new_fn),
    None,
  );
  assert!(config_ptr.is_null());

  let config_ptr = resource_monitor::envoy_dynamic_module_on_resource_monitor_config_new_impl(
    "monitor",
    b"config",
    &mut envoy_config,
    Some(&new_fn),
    None,
  );
  assert!(!config_ptr.is_null());
  unsafe {
    resource_monitor::envoy_dynamic_module_on_resource_monitor_config_destroy(config_ptr);
  }
  assert_eq!(DROPPED.load(std::sync::atomic::Ordering::SeqCst), 1);
}

#[test]
fn test_resource_monitor_update_outcomes() {
  use abi::envoy_dynamic_module_type_resource_monitor_update_status as Status;
  use resource_monitor::ResourceMonitorUpdate;

  assert_eq!(
    update_resource_monitor(Box::new(TestResourceMonitor(
      ResourceMonitorUpdate::Pressure(0.25)
    ))),
    (Status::Success, 0.25)
  );
  assert_eq!(
    update_resource_monitor(Box::new(TestResourceMonitor(
      ResourceMonitorUpdate::Failure
    ))),
    (Status::Failure, -7.0)
  );
  assert_eq!(
    update_resource_monitor(Box::new(TestResourceMonitor(
      ResourceMonitorUpdate::Pending
    ))),
    (Status::Pending, -7.0)
  );
}

#[test]
fn test_resource_monitor_update_recovers_from_panic() {
  struct PanicMonitor;
  impl resource_monitor::ResourceMonitor for PanicMonitor {
    fn update_resource_usage(&self) -> resource_monitor::ResourceMonitorUpdate {
      panic!("intentional panic in update_resource_usage");
    }
  }

  assert_eq!(
    update_resource_monitor(Box::new(PanicMonitor)),
    (
      abi::envoy_dynamic_module_type_resource_monitor_update_status::Failure,
      -7.0
    )
  );
}

#[test]
fn test_resource_monitor_scheduler_reports_and_delete() {
  use resource_monitor::EnvoyResourceMonitorConfigScheduler;

  let scheduler = resource_monitor_envoy_config_handle().new_config_scheduler();
  let id = LAST_RESOURCE_MONITOR_SCHEDULER_ID.get();
  scheduler.report_resource_usage(0.5);

  // The scheduler is Send, so a module thread can report and drop it.
  std::thread::spawn(move || scheduler.report_failure())
    .join()
    .unwrap();

  assert_eq!(
    resource_monitor_scheduler_events(id),
    ["usage 0.5", "failure", "delete"]
  );
}

#[test]
fn test_resource_monitor_boxed_scheduler_reports() {
  use resource_monitor::EnvoyResourceMonitorConfigScheduler;

  fn report(scheduler: &impl EnvoyResourceMonitorConfigScheduler) {
    scheduler.report_resource_usage(0.75);
    scheduler.report_failure();
  }

  let scheduler: Box<dyn EnvoyResourceMonitorConfigScheduler> =
    Box::new(resource_monitor_envoy_config_handle().new_config_scheduler());
  let id = LAST_RESOURCE_MONITOR_SCHEDULER_ID.get();
  report(&scheduler);
  drop(scheduler);

  assert_eq!(
    resource_monitor_scheduler_events(id),
    ["usage 0.75", "failure", "delete"]
  );
}

#[test]
fn test_resource_monitor_scheduler_mock() {
  use resource_monitor::EnvoyResourceMonitorConfigScheduler;

  // The scheduler is a trait so module authors can unit test their off-thread logic with a mock.
  let mut mock_scheduler = resource_monitor::MockEnvoyResourceMonitorConfigScheduler::new();
  mock_scheduler
    .expect_report_resource_usage()
    .with(mockall::predicate::eq(0.42))
    .times(1)
    .return_const(());
  mock_scheduler.report_resource_usage(0.42);
}

thread_local! {
  // What the enable stub returns, how often it was called on this thread, and how often the refresh
  // factory was asked for a monitor.
  static RESOURCE_MONITOR_ENABLE_SYNCHRONOUS_FEEDBACK_RESULT: std::cell::Cell<bool> =
    const { std::cell::Cell::new(true) };
  static RESOURCE_MONITOR_ENABLE_SYNCHRONOUS_FEEDBACK_CALLS: std::cell::Cell<usize> =
    const { std::cell::Cell::new(0) };
  static RESOURCE_MONITOR_REFRESH_FACTORY_CALLS: std::cell::Cell<usize> =
    const { std::cell::Cell::new(0) };
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_resource_monitor_config_enable_synchronous_feedback(
  config_envoy_ptr: abi::envoy_dynamic_module_type_resource_monitor_config_envoy_ptr,
) -> bool {
  assert_eq!(config_envoy_ptr, resource_monitor_envoy_config());
  RESOURCE_MONITOR_ENABLE_SYNCHRONOUS_FEEDBACK_CALLS
    .set(RESOURCE_MONITOR_ENABLE_SYNCHRONOUS_FEEDBACK_CALLS.get() + 1);
  RESOURCE_MONITOR_ENABLE_SYNCHRONOUS_FEEDBACK_RESULT.get()
}

struct TestSynchronousFeedbackResourceMonitor(f64);

impl resource_monitor::SynchronousFeedbackResourceMonitor
  for TestSynchronousFeedbackResourceMonitor
{
  fn resource_usage(&self) -> f64 {
    self.0
  }
}

fn new_synchronous_feedback_resource_monitor(
  name: &str,
  _config: &[u8],
) -> Option<Box<dyn resource_monitor::SynchronousFeedbackResourceMonitor>> {
  matches!(name, "synchronous" | "both").then(|| {
    Box::new(TestSynchronousFeedbackResourceMonitor(0.7))
      as Box<dyn resource_monitor::SynchronousFeedbackResourceMonitor>
  })
}

fn new_refresh_resource_monitor(
  name: &str,
  _config: &[u8],
  _envoy_config: &mut resource_monitor::EnvoyResourceMonitorConfig,
) -> Option<Box<dyn resource_monitor::ResourceMonitor>> {
  RESOURCE_MONITOR_REFRESH_FACTORY_CALLS.set(RESOURCE_MONITOR_REFRESH_FACTORY_CALLS.get() + 1);
  matches!(name, "refresh" | "both").then(|| {
    Box::new(TestResourceMonitor(
      resource_monitor::ResourceMonitorUpdate::Pressure(0.2),
    )) as Box<dyn resource_monitor::ResourceMonitor>
  })
}

// Creates a configuration with both factories registered. Returns the outcome and the pressure of
// the update hook, the pressure from the synchronous feedback hook, and the number of times the
// configuration enabled synchronous feedback.
fn new_resource_monitor_config(
  name: &str,
) -> Option<(
  abi::envoy_dynamic_module_type_resource_monitor_update_status,
  f64,
  f64,
  usize,
)> {
  let new_fn: NewResourceMonitorConfigFunction = new_refresh_resource_monitor;
  let new_synchronous_feedback_fn: NewSynchronousFeedbackResourceMonitorConfigFunction =
    new_synchronous_feedback_resource_monitor;
  RESOURCE_MONITOR_ENABLE_SYNCHRONOUS_FEEDBACK_CALLS.set(0);
  RESOURCE_MONITOR_REFRESH_FACTORY_CALLS.set(0);
  let config_ptr = resource_monitor::envoy_dynamic_module_on_resource_monitor_config_new_impl(
    name,
    b"",
    &mut resource_monitor_envoy_config_handle(),
    Some(&new_fn),
    Some(&new_synchronous_feedback_fn),
  );
  if config_ptr.is_null() {
    return None;
  }
  let mut refresh_pressure = -7.0;
  let (update_status, synchronous_pressure) = unsafe {
    (
      resource_monitor::envoy_dynamic_module_on_resource_monitor_update_resource_usage(
        resource_monitor_envoy_config(),
        config_ptr,
        &mut refresh_pressure,
      ),
      resource_monitor::envoy_dynamic_module_on_resource_monitor_get_resource_usage(config_ptr),
    )
  };
  unsafe {
    resource_monitor::envoy_dynamic_module_on_resource_monitor_config_destroy(config_ptr);
  }
  Some((
    update_status,
    refresh_pressure,
    synchronous_pressure,
    RESOURCE_MONITOR_ENABLE_SYNCHRONOUS_FEEDBACK_CALLS.get(),
  ))
}

#[test]
fn test_resource_monitor_synchronous_feedback_factory_comes_first() {
  use abi::envoy_dynamic_module_type_resource_monitor_update_status as Status;

  // The synchronous feedback monitor answers only the synchronous path, after enabling it, and the
  // refresh factory is not asked even when it has a monitor for the name too.
  for name in ["synchronous", "both"] {
    assert_eq!(
      new_resource_monitor_config(name),
      Some((Status::Failure, -7.0, 0.7, 1)),
      "{name}"
    );
    assert_eq!(RESOURCE_MONITOR_REFRESH_FACTORY_CALLS.get(), 0, "{name}");
  }
  // The other names fall back to the refresh factory, which answers only the refresh path.
  assert_eq!(
    new_resource_monitor_config("refresh"),
    Some((Status::Success, 0.2, 0.0, 0))
  );
  assert_eq!(new_resource_monitor_config("unknown"), None);
  assert_eq!(RESOURCE_MONITOR_REFRESH_FACTORY_CALLS.get(), 1);
}

#[test]
fn test_resource_monitor_synchronous_feedback_fails_when_enable_is_rejected() {
  RESOURCE_MONITOR_ENABLE_SYNCHRONOUS_FEEDBACK_RESULT.set(false);
  // The refresh factory is not asked either, even when it has a monitor for the name.
  assert_eq!(new_resource_monitor_config("both"), None);
  assert_eq!(RESOURCE_MONITOR_REFRESH_FACTORY_CALLS.get(), 0);
  RESOURCE_MONITOR_ENABLE_SYNCHRONOUS_FEEDBACK_RESULT.set(true);
}

#[test]
fn test_resource_monitor_refresh_factory_is_optional() {
  let new_synchronous_feedback_fn: NewSynchronousFeedbackResourceMonitorConfigFunction =
    new_synchronous_feedback_resource_monitor;
  let new_config_ptr = |name: &str| {
    resource_monitor::envoy_dynamic_module_on_resource_monitor_config_new_impl(
      name,
      b"",
      &mut resource_monitor_envoy_config_handle(),
      None,
      Some(&new_synchronous_feedback_fn),
    )
  };
  // A module with only a synchronous feedback factory creates those monitors and rejects the other
  // names.
  let config_ptr = new_config_ptr("synchronous");
  assert!(!config_ptr.is_null());
  unsafe {
    resource_monitor::envoy_dynamic_module_on_resource_monitor_config_destroy(config_ptr);
  }
  assert!(new_config_ptr("refresh").is_null());
}

fn new_synchronous_feedback_config_ptr(
  monitor: Box<dyn resource_monitor::SynchronousFeedbackResourceMonitor>,
) -> *const std::ffi::c_void {
  wrap_into_c_void_ptr!(resource_monitor::ModuleResourceMonitor::new_synchronous_feedback(monitor))
}

#[test]
fn test_resource_monitor_get_resource_usage_keeps_last_pressure_on_panic() {
  // Each call takes the next outcome, where `None` panics.
  struct ScriptedMonitor(std::sync::Mutex<std::collections::VecDeque<Option<f64>>>);
  impl resource_monitor::SynchronousFeedbackResourceMonitor for ScriptedMonitor {
    fn resource_usage(&self) -> f64 {
      let outcome = self.0.lock().unwrap().pop_front().unwrap();
      outcome.expect("intentional panic in resource_usage")
    }
  }

  // A panic before any call returned reports 0, a later panic reports the last returned pressure,
  // and every returned pressure replaces the one a panic reports.
  let steps = [
    (None, 0.0),
    (Some(0.6), 0.6),
    (None, 0.6),
    (None, 0.6),
    (Some(0.3), 0.3),
    (None, 0.3),
  ];
  let config_ptr = new_synchronous_feedback_config_ptr(Box::new(ScriptedMonitor(
    std::sync::Mutex::new(steps.iter().map(|(outcome, _)| *outcome).collect()),
  )));
  for (index, (outcome, expected_pressure)) in steps.iter().enumerate() {
    let pressure = unsafe {
      resource_monitor::envoy_dynamic_module_on_resource_monitor_get_resource_usage(config_ptr)
    };
    assert_eq!(pressure, *expected_pressure, "step {index}: {outcome:?}");
  }
  unsafe {
    resource_monitor::envoy_dynamic_module_on_resource_monitor_config_destroy(config_ptr);
  }
}

#[test]
fn test_resource_monitor_get_resource_usage_keeps_main_thread_pressure_on_panic() {
  // Each call takes the next outcome, where `None` panics.
  struct ScriptedMonitor(std::sync::Mutex<std::collections::VecDeque<Option<f64>>>);
  impl resource_monitor::SynchronousFeedbackResourceMonitor for ScriptedMonitor {
    fn resource_usage(&self) -> f64 {
      let outcome = self.0.lock().unwrap().pop_front().unwrap();
      outcome.expect("intentional panic in resource_usage")
    }
  }

  // The test thread creates the monitor, so it stands for Envoy's main thread.
  let config_ptr = new_synchronous_feedback_config_ptr(Box::new(ScriptedMonitor(
    std::sync::Mutex::new([Some(0.6), Some(0.9), None].into_iter().collect()),
  )));
  let get_resource_usage = |config_ptr: usize| unsafe {
    resource_monitor::envoy_dynamic_module_on_resource_monitor_get_resource_usage(
      config_ptr as *const std::ffi::c_void,
    )
  };
  assert_eq!(get_resource_usage(config_ptr as usize), 0.6);
  let worker_config_ptr = config_ptr as usize;
  let worker_pressure = std::thread::spawn(move || get_resource_usage(worker_config_ptr))
    .join()
    .unwrap();
  assert_eq!(worker_pressure, 0.9);
  // A pressure returned on another thread does not replace the one a panic reports.
  assert_eq!(get_resource_usage(config_ptr as usize), 0.6);
  unsafe {
    resource_monitor::envoy_dynamic_module_on_resource_monitor_config_destroy(config_ptr);
  }
}

#[test]
fn test_resource_monitor_load_accepted_passes_name() {
  thread_local! {
    static ACCEPTED: std::cell::RefCell<Vec<String>> =
      const { std::cell::RefCell::new(Vec::new()) };
  }

  struct AcceptingMonitor;
  impl resource_monitor::SynchronousFeedbackResourceMonitor for AcceptingMonitor {
    fn resource_usage(&self) -> f64 {
      0.0
    }

    fn on_load_accepted(&self, load_shed_point_name: EnvoyBuffer<'_>) {
      ACCEPTED.with(|accepted| {
        accepted
          .borrow_mut()
          .push(String::from_utf8(load_shed_point_name.as_slice().to_vec()).unwrap())
      });
    }
  }

  let name = "point";
  let name_buffer = abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: name.as_ptr() as *const _,
    length: name.len(),
  };
  for config_ptr in [
    new_synchronous_feedback_config_ptr(Box::new(AcceptingMonitor)),
    // The default implementation and a refresh monitor ignore accepted load.
    new_synchronous_feedback_config_ptr(Box::new(TestSynchronousFeedbackResourceMonitor(0.0))),
    wrap_into_c_void_ptr!(resource_monitor::ModuleResourceMonitor::Refresh(Box::new(
      TestResourceMonitor(resource_monitor::ResourceMonitorUpdate::Failure)
    ))),
  ] {
    unsafe {
      resource_monitor::envoy_dynamic_module_on_resource_monitor_load_accepted(
        config_ptr,
        name_buffer,
      );
      resource_monitor::envoy_dynamic_module_on_resource_monitor_config_destroy(config_ptr);
    }
  }
  assert_eq!(ACCEPTED.with(|accepted| accepted.take()), ["point"]);
}

#[test]
fn test_resource_monitor_load_accepted_recovers_from_panic() {
  struct PanicMonitor;
  impl resource_monitor::SynchronousFeedbackResourceMonitor for PanicMonitor {
    fn resource_usage(&self) -> f64 {
      0.0
    }

    fn on_load_accepted(&self, _load_shed_point_name: EnvoyBuffer<'_>) {
      panic!("intentional panic in on_load_accepted");
    }
  }

  let config_ptr = new_synchronous_feedback_config_ptr(Box::new(PanicMonitor));
  unsafe {
    resource_monitor::envoy_dynamic_module_on_resource_monitor_load_accepted(
      config_ptr,
      abi::envoy_dynamic_module_type_envoy_buffer {
        ptr: std::ptr::null(),
        length: 0,
      },
    );
    resource_monitor::envoy_dynamic_module_on_resource_monitor_config_destroy(config_ptr);
  }
}

// =============================================================================
// Load Shed Point FFI stubs and tests.
// =============================================================================

// The filter types that can get a load shed point. Each one has its own Envoy side configuration,
// so that a stub can check that the SDK calls the callback of the filter type it wraps.
#[derive(Clone, Copy)]
enum LoadShedPointFilter {
  Http,
  Network,
  Listener,
  UdpListener,
}

static LOAD_SHED_POINT_FILTER_CONFIGS: [u8; 4] = [0; 4];
static SHEDDING_LOAD_SHED_POINT: bool = true;
static ACCEPTING_LOAD_SHED_POINT: bool = false;

fn load_shed_point_filter_config(filter: LoadShedPointFilter) -> *mut std::ffi::c_void {
  &LOAD_SHED_POINT_FILTER_CONFIGS[filter as usize] as *const u8 as *mut std::ffi::c_void
}

fn lookup_test_load_shed_point(
  filter: LoadShedPointFilter,
  filter_config_envoy_ptr: *mut std::ffi::c_void,
  name: abi::envoy_dynamic_module_type_module_buffer,
) -> abi::envoy_dynamic_module_type_load_shed_point_envoy_ptr {
  assert_eq!(
    filter_config_envoy_ptr,
    load_shed_point_filter_config(filter)
  );
  let name = unsafe { std::slice::from_raw_parts(name.ptr as *const u8, name.length) };
  match name {
    b"shedding" => &SHEDDING_LOAD_SHED_POINT as *const bool as *mut std::ffi::c_void,
    b"accepting" => &ACCEPTING_LOAD_SHED_POINT as *const bool as *mut std::ffi::c_void,
    _ => std::ptr::null_mut(),
  }
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_load_shed_point_should_shed_load(
  load_shed_point_envoy_ptr: abi::envoy_dynamic_module_type_load_shed_point_envoy_ptr,
) -> bool {
  unsafe { *(load_shed_point_envoy_ptr as *const bool) }
}

// The calls the HTTP filter config disable hooks stub received.
static HTTP_FILTER_CONFIG_DISABLE_HOOKS_CALLS: std::sync::Mutex<Vec<(usize, u64)>> =
  std::sync::Mutex::new(Vec::new());

// Accepts any set but one, so the test sees both results pass through.
#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_filter_config_disable_hooks(
  filter_config_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_config_envoy_ptr,
  hooks: u64,
) -> bool {
  HTTP_FILTER_CONFIG_DISABLE_HOOKS_CALLS
    .lock()
    .unwrap()
    .push((filter_config_envoy_ptr as usize, hooks));
  hooks != u64::MAX
}

// The calls the HTTP filter config set rejection message stub received on this test's thread.
thread_local! {
  static HTTP_FILTER_CONFIG_SET_REJECTION_MESSAGE_CALLS: std::cell::RefCell<Vec<(usize, String)>> =
    const { std::cell::RefCell::new(Vec::new()) };
}

// Accepts any message but one, so the test sees both results pass through.
#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_filter_config_set_rejection_message(
  filter_config_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_config_envoy_ptr,
  rejection_message: abi::envoy_dynamic_module_type_module_buffer,
) -> bool {
  let message = module_buffer_to_string(rejection_message);
  let recorded = message != "late";
  HTTP_FILTER_CONFIG_SET_REJECTION_MESSAGE_CALLS.with(|calls| {
    calls
      .borrow_mut()
      .push((filter_config_envoy_ptr as usize, message));
  });
  recorded
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_http_filter_config_get_load_shed_point(
  filter_config_envoy_ptr: abi::envoy_dynamic_module_type_http_filter_config_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
) -> abi::envoy_dynamic_module_type_load_shed_point_envoy_ptr {
  lookup_test_load_shed_point(LoadShedPointFilter::Http, filter_config_envoy_ptr, name)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_network_filter_config_get_load_shed_point(
  filter_config_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_config_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
) -> abi::envoy_dynamic_module_type_load_shed_point_envoy_ptr {
  lookup_test_load_shed_point(LoadShedPointFilter::Network, filter_config_envoy_ptr, name)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_listener_filter_config_get_load_shed_point(
  filter_config_envoy_ptr: abi::envoy_dynamic_module_type_listener_filter_config_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
) -> abi::envoy_dynamic_module_type_load_shed_point_envoy_ptr {
  lookup_test_load_shed_point(LoadShedPointFilter::Listener, filter_config_envoy_ptr, name)
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_udp_listener_filter_config_get_load_shed_point(
  filter_config_envoy_ptr: abi::envoy_dynamic_module_type_udp_listener_filter_config_envoy_ptr,
  name: abi::envoy_dynamic_module_type_module_buffer,
) -> abi::envoy_dynamic_module_type_load_shed_point_envoy_ptr {
  lookup_test_load_shed_point(
    LoadShedPointFilter::UdpListener,
    filter_config_envoy_ptr,
    name,
  )
}

fn check_load_shed_points(
  get_load_shed_point: impl Fn(&str) -> Option<Box<dyn EnvoyLoadShedPoint>>,
) {
  assert!(get_load_shed_point("shedding").unwrap().should_shed_load());
  assert!(!get_load_shed_point("accepting").unwrap().should_shed_load());
  assert!(get_load_shed_point("unknown").is_none());
}

#[test]
fn test_http_filter_config_get_load_shed_point() {
  let config = EnvoyHttpFilterConfigImpl {
    raw_ptr: load_shed_point_filter_config(LoadShedPointFilter::Http),
  };
  check_load_shed_points(|name| config.get_load_shed_point(name));
}

// The SDK passes the set and the result through as they are, so a set with a bit this SDK does not
// define reaches Envoy, which refuses it.
#[test]
fn test_http_filter_config_disable_hooks() {
  let raw_ptr = 0x5eed as abi::envoy_dynamic_module_type_http_filter_config_envoy_ptr;
  let mut config = EnvoyHttpFilterConfigImpl { raw_ptr };
  assert!(config.disable_hooks(0x3f));
  assert!(!config.disable_hooks(u64::MAX));
  assert_eq!(
    *HTTP_FILTER_CONFIG_DISABLE_HOOKS_CALLS.lock().unwrap(),
    vec![(0x5eed, 0x3f), (0x5eed, u64::MAX)]
  );
}

// The SDK passes the message and the result through as they are.
#[test]
fn test_http_filter_config_set_rejection_message() {
  let raw_ptr = 0x5eed as abi::envoy_dynamic_module_type_http_filter_config_envoy_ptr;
  let mut config = EnvoyHttpFilterConfigImpl { raw_ptr };
  assert!(config.set_rejection_message("invalid directive at line 3"));
  assert!(!config.set_rejection_message("late"));
  HTTP_FILTER_CONFIG_SET_REJECTION_MESSAGE_CALLS.with(|calls| {
    assert_eq!(
      *calls.borrow(),
      vec![
        (0x5eed, "invalid directive at line 3".to_string()),
        (0x5eed, "late".to_string()),
      ]
    );
  });
}

#[test]
fn test_network_filter_config_get_load_shed_point() {
  let config =
    EnvoyNetworkFilterConfigImpl::new(load_shed_point_filter_config(LoadShedPointFilter::Network));
  check_load_shed_points(|name| config.get_load_shed_point(name));
}

#[test]
fn test_listener_filter_config_get_load_shed_point() {
  let config = EnvoyListenerFilterConfigImpl::new(load_shed_point_filter_config(
    LoadShedPointFilter::Listener,
  ));
  check_load_shed_points(|name| config.get_load_shed_point(name));
}

#[test]
fn test_udp_listener_filter_config_get_load_shed_point() {
  let config = EnvoyUdpListenerFilterConfigImpl::new(load_shed_point_filter_config(
    LoadShedPointFilter::UdpListener,
  ));
  check_load_shed_points(|name| config.get_load_shed_point(name));
}

#[test]
fn test_load_shed_point_mock() {
  let mut config = network::MockEnvoyNetworkFilterConfig::new();
  config.expect_get_load_shed_point().returning(|_| {
    let mut load_shed_point = MockEnvoyLoadShedPoint::new();
    load_shed_point.expect_should_shed_load().return_const(true);
    Some(Box::new(load_shed_point))
  });
  assert!(config
    .get_load_shed_point("shedding")
    .unwrap()
    .should_shed_load());
}

#[test]
fn noop_scheduler_as_boxed_trait_object() {
  use crate::http::EnvoyHttpFilterConfigScheduler;
  use crate::NoopScheduler;

  fn use_scheduler(s: &dyn EnvoyHttpFilterConfigScheduler) {
    s.commit(42);
  }

  let scheduler: Box<dyn EnvoyHttpFilterConfigScheduler> = Box::new(NoopScheduler);
  use_scheduler(&*scheduler);

  bootstrap::EnvoyBootstrapExtensionConfigScheduler::commit(&NoopScheduler, 1);
  cluster::EnvoyClusterScheduler::commit(&NoopScheduler, 2);
  stats_sink::EnvoyStatSinkConfigScheduler::commit(&NoopScheduler, 3);
}

#[cfg(test)]
mod ecds_tests {
  use crate::abi;
  use crate::bootstrap::*;

  #[derive(Default)]
  struct TestHost {
    subscription: Option<(String, String)>,
  }

  #[no_mangle]
  extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_subscribe_ecds(
    host: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    name: abi::envoy_dynamic_module_type_module_buffer,
    source: abi::envoy_dynamic_module_type_module_buffer,
  ) -> bool {
    let host = unsafe { &mut *host.cast::<TestHost>() };
    let read = |buffer: abi::envoy_dynamic_module_type_module_buffer| {
      let bytes = unsafe {
        crate::ffi_helpers::slice_from_raw_or_empty(buffer.ptr.cast::<u8>(), buffer.length)
      };
      std::str::from_utf8(bytes).unwrap().to_owned()
    };
    host.subscription = Some((read(name), read(source)));
    true
  }

  #[test]
  fn subscribes_with_borrowed_config_source() {
    let mut host = TestHost::default();
    let envoy = EnvoyBootstrapExtensionConfigImpl::new(std::ptr::from_mut(&mut host).cast());
    let source = r#"{"config_source":{"ads":{},"resource_api_version":"V3"},"type_urls":["type.googleapis.com/test.Config"]}"#;
    assert!(envoy.subscribe_ecds(EcdsSubscription {
      name: "test-config",
      source_json: source,
    }));
    assert_eq!(
      host.subscription,
      Some(("test-config".to_owned(), source.to_owned()))
    );
  }
}

mod xds_tests {
  use crate::abi;
  use crate::abi::envoy_dynamic_module_type_bootstrap_xds_update_status as Status;
  use crate::bootstrap::*;
  use std::sync::atomic::{AtomicBool, Ordering};
  use std::sync::Arc;

  #[derive(Default)]
  struct TestHost {
    enabled: bool,
  }

  #[no_mangle]
  extern "C" fn envoy_dynamic_module_callback_bootstrap_extension_set_xds_notifications(
    host: abi::envoy_dynamic_module_type_bootstrap_extension_config_envoy_ptr,
    enabled: bool,
  ) -> bool {
    let host = unsafe { &mut *host.cast::<TestHost>() };
    host.enabled = enabled;
    true
  }

  #[test]
  fn notification_opt_in_crosses_abi() {
    let mut host = TestHost::default();
    let envoy = EnvoyBootstrapExtensionConfigImpl::new(std::ptr::from_mut(&mut host).cast());
    assert!(envoy.set_xds_notifications(true));
    assert!(host.enabled);
    assert!(envoy.set_xds_notifications(false));
    assert!(!host.enabled);
  }

  #[derive(Clone, Copy, Default)]
  struct XdsInput<'a> {
    type_url: &'a [u8],
    error_details: &'a [u8],
    version: &'a [u8],
    nonce: &'a [u8],
    resource_name: &'a [u8],
  }

  fn check_xds_update(status: Status, input: XdsInput<'_>, expected: Option<XdsUpdate<'static>>) {
    struct Observer {
      expected: Option<XdsUpdate<'static>>,
      called: Arc<AtomicBool>,
    }
    impl BootstrapExtensionConfig for Observer {
      fn new_bootstrap_extension(
        &self,
        _: &mut dyn EnvoyBootstrapExtension,
      ) -> Box<dyn BootstrapExtension> {
        panic!("not used by the xDS hook test")
      }
      fn on_xds_update(
        &self,
        envoy: &mut dyn EnvoyBootstrapExtensionConfig,
        type_url: &str,
        update: XdsUpdate<'_>,
      ) {
        assert_eq!(type_url, "type");
        assert_eq!(Some(update), self.expected);
        assert!(envoy.set_xds_notifications(false));
        assert!(!self.called.swap(true, Ordering::Relaxed));
      }
    }
    let called = Arc::new(AtomicBool::new(false));
    let config: Box<dyn BootstrapExtensionConfig> = Box::new(Observer {
      expected,
      called: Arc::clone(&called),
    });
    let config_ptr = std::ptr::from_ref(&config).cast();
    let mut host = TestHost { enabled: true };
    let envoy_ptr = std::ptr::from_mut(&mut host).cast();
    let buffer = |bytes: &[u8]| abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: if bytes.is_empty() {
        std::ptr::null()
      } else {
        bytes.as_ptr().cast()
      },
      length: bytes.len(),
    };
    let XdsInput {
      type_url,
      error_details,
      version,
      nonce,
      resource_name,
    } = input;
    // the boxed config and input buffers remain live for the synchronous hook
    unsafe {
      envoy_dynamic_module_on_bootstrap_extension_xds_update(
        envoy_ptr,
        config_ptr,
        buffer(type_url),
        status,
        buffer(error_details),
        buffer(version),
        buffer(nonce),
        buffer(resource_name),
      );
    }
    assert_eq!(called.load(Ordering::Relaxed), expected.is_some());
    assert_eq!(host.enabled, expected.is_none());
  }

  #[test]
  fn xds_hook_forwards_response_metadata_and_unsubscribe_names() {
    let response = XdsInput {
      type_url: b"type",
      version: b"version",
      nonce: b"nonce",
      ..XdsInput::default()
    };
    check_xds_update(
      Status::Accepted,
      response,
      Some(XdsUpdate::Accepted {
        version: "version",
        nonce: "nonce",
      }),
    );
    for (error_details, expected) in [
      (b"rejected".as_slice(), "rejected"),
      (b"".as_slice(), ""),
      (b"\xff".as_slice(), "\u{fffd}"),
    ] {
      check_xds_update(
        Status::Rejected,
        XdsInput {
          error_details,
          ..response
        },
        Some(XdsUpdate::Rejected {
          version: "version",
          nonce: "nonce",
          error_details: expected,
        }),
      );
    }
    check_xds_update(
      Status::Unsubscribed,
      XdsInput {
        type_url: b"type",
        resource_name: b"resource",
        ..XdsInput::default()
      },
      Some(XdsUpdate::Unsubscribed {
        resource_name: "resource",
      }),
    );
  }

  #[test]
  fn xds_hook_preserves_empty_response_metadata() {
    check_xds_update(
      Status::Accepted,
      XdsInput {
        type_url: b"type",
        ..XdsInput::default()
      },
      Some(XdsUpdate::Accepted {
        version: "",
        nonce: "",
      }),
    );
  }

  #[test]
  fn xds_hook_rejects_invalid_utf8_identifiers() {
    let input = XdsInput {
      type_url: b"type",
      ..XdsInput::default()
    };
    for invalid in [
      XdsInput {
        type_url: b"\xff",
        ..input
      },
      XdsInput {
        version: b"\xff",
        ..input
      },
      XdsInput {
        nonce: b"\xff",
        ..input
      },
    ] {
      check_xds_update(Status::Accepted, invalid, None);
    }
    check_xds_update(
      Status::Unsubscribed,
      XdsInput {
        resource_name: b"\xff",
        ..input
      },
      None,
    );
  }
}

// =============================================================================
// Local address selector
// =============================================================================

// The name, config and cluster name a local address selector factory received.
type LocalAddressSelectorFactoryInputs = std::cell::RefCell<Option<(String, Vec<u8>, String)>>;

thread_local! {
  // The last address the module recorded with set_address on this thread.
  static LOCAL_ADDRESS_SELECTOR_SET_ADDRESS: std::cell::RefCell<Option<(String, u32)>> =
    const { std::cell::RefCell::new(None) };
  // What the set_address stub returns on this thread.
  static LOCAL_ADDRESS_SELECTOR_SET_ADDRESS_ACCEPTS: std::cell::Cell<bool> =
    const { std::cell::Cell::new(true) };
  // What the last factory call on this thread received.
  static LOCAL_ADDRESS_SELECTOR_FACTORY_INPUTS: LocalAddressSelectorFactoryInputs =
    const { std::cell::RefCell::new(None) };
  // The endpoint the last select call on this thread received.
  static LOCAL_ADDRESS_SELECTOR_ENDPOINT: std::cell::Cell<Option<std::net::SocketAddr>> =
    const { std::cell::Cell::new(None) };
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_local_address_selector_set_address(
  _selector_envoy_ptr: abi::envoy_dynamic_module_type_local_address_selector_envoy_ptr,
  address: abi::envoy_dynamic_module_type_module_buffer,
  port: u32,
) -> bool {
  let address = unsafe {
    std::str::from_utf8(std::slice::from_raw_parts(
      address.ptr as *const u8,
      address.length,
    ))
    .unwrap()
    .to_string()
  };
  LOCAL_ADDRESS_SELECTOR_SET_ADDRESS
    .with(|recorded| *recorded.borrow_mut() = Some((address, port)));
  LOCAL_ADDRESS_SELECTOR_SET_ADDRESS_ACCEPTS.with(|accepts| accepts.get())
}

struct TestLocalAddressSelectorConfig {
  selection: local_address_selector::LocalAddressSelection,
}

impl local_address_selector::LocalAddressSelectorConfig for TestLocalAddressSelectorConfig {
  fn select(
    &self,
    endpoint: std::net::SocketAddr,
  ) -> local_address_selector::LocalAddressSelection {
    LOCAL_ADDRESS_SELECTOR_ENDPOINT.with(|seen| seen.set(Some(endpoint)));
    self.selection
  }
}

fn local_address_selector_envoy_buffer(value: &str) -> abi::envoy_dynamic_module_type_envoy_buffer {
  abi::envoy_dynamic_module_type_envoy_buffer {
    ptr: value.as_ptr() as *const _,
    length: value.len(),
  }
}

fn local_address_selector_config_ptr(
  config: Box<dyn local_address_selector::LocalAddressSelectorConfig>,
) -> *const std::ffi::c_void {
  Box::into_raw(Box::new(config)) as *const std::ffi::c_void
}

// Runs the select hook against `selection` for an endpoint and reports the hook's result and the
// address the module recorded, if any.
fn run_local_address_selector_select(
  selection: local_address_selector::LocalAddressSelection,
  endpoint_ip: &str,
  endpoint_port: u32,
) -> (bool, Option<(String, u32)>) {
  LOCAL_ADDRESS_SELECTOR_SET_ADDRESS.with(|recorded| *recorded.borrow_mut() = None);
  let config_ptr =
    local_address_selector_config_ptr(Box::new(TestLocalAddressSelectorConfig { selection }));
  let result = unsafe {
    local_address_selector::envoy_dynamic_module_on_local_address_selector_select(
      config_ptr,
      std::ptr::null_mut(),
      local_address_selector_envoy_buffer(endpoint_ip),
      endpoint_port,
    )
  };
  unsafe {
    local_address_selector::envoy_dynamic_module_on_local_address_selector_config_destroy(
      config_ptr,
    );
  }
  (
    result,
    LOCAL_ADDRESS_SELECTOR_SET_ADDRESS.with(|recorded| recorded.borrow().clone()),
  )
}

#[test]
fn test_local_address_selector_config_new_impl_passes_inputs() {
  let new_fn: NewLocalAddressSelectorConfigFunction = |name, config, cluster_name| {
    LOCAL_ADDRESS_SELECTOR_FACTORY_INPUTS.with(|inputs| {
      *inputs.borrow_mut() = Some((name.to_string(), config.to_vec(), cluster_name.to_string()))
    });
    Some(Box::new(TestLocalAddressSelectorConfig {
      selection: local_address_selector::LocalAddressSelection::Default,
    }))
  };
  let config_ptr =
    local_address_selector::envoy_dynamic_module_on_local_address_selector_config_new_impl(
      "test_selector",
      b"config",
      "cluster_0",
      &new_fn,
    );
  assert!(!config_ptr.is_null());
  assert_eq!(
    Some((
      "test_selector".to_string(),
      b"config".to_vec(),
      "cluster_0".to_string()
    )),
    LOCAL_ADDRESS_SELECTOR_FACTORY_INPUTS.with(|inputs| inputs.borrow().clone())
  );
  unsafe {
    local_address_selector::envoy_dynamic_module_on_local_address_selector_config_destroy(
      config_ptr,
    );
  }

  // A factory that declines the configuration makes Envoy reject the cluster.
  let new_fn: NewLocalAddressSelectorConfigFunction = |_, _, _| None;
  let config_ptr =
    local_address_selector::envoy_dynamic_module_on_local_address_selector_config_new_impl(
      "unknown", b"", "", &new_fn,
    );
  assert!(config_ptr.is_null());
}

#[test]
fn test_local_address_selector_select_passes_the_endpoint() {
  let (result, recorded) = run_local_address_selector_select(
    local_address_selector::LocalAddressSelection::Default,
    "2001:db8::1",
    8443,
  );
  assert!(result);
  assert!(recorded.is_none());
  assert_eq!(
    Some("[2001:db8::1]:8443".parse().unwrap()),
    LOCAL_ADDRESS_SELECTOR_ENDPOINT.with(|seen| seen.get())
  );
}

#[test]
fn test_local_address_selector_select_passes_a_scoped_endpoint() {
  let (result, _) = run_local_address_selector_select(
    local_address_selector::LocalAddressSelection::Default,
    "fe80::1%2",
    443,
  );
  assert!(result);
  assert_eq!(
    Some(std::net::SocketAddr::V6(std::net::SocketAddrV6::new(
      "fe80::1".parse().unwrap(),
      443,
      0,
      2
    ))),
    LOCAL_ADDRESS_SELECTOR_ENDPOINT.with(|seen| seen.get())
  );
}

#[test]
fn test_local_address_selector_select_results() {
  use local_address_selector::LocalAddressSelection;

  // Default continues without recording an address.
  assert_eq!(
    (true, None),
    run_local_address_selector_select(LocalAddressSelection::Default, "10.0.0.1", 443)
  );

  // Fail fails the connection without recording an address.
  assert_eq!(
    (false, None),
    run_local_address_selector_select(LocalAddressSelection::Fail, "10.0.0.1", 443)
  );

  // An address is recorded with Envoy, IPv6 without brackets.
  assert_eq!(
    (true, Some(("127.0.0.2".to_string(), 0))),
    run_local_address_selector_select(
      LocalAddressSelection::Address("127.0.0.2:0".parse().unwrap()),
      "10.0.0.1",
      443
    )
  );
  assert_eq!(
    (true, Some(("2001:db8::2".to_string(), 1234))),
    run_local_address_selector_select(
      LocalAddressSelection::Address("[2001:db8::2]:1234".parse().unwrap()),
      "2001:db8::1",
      443
    )
  );
  // A scoped IPv6 address keeps its scope ID.
  assert_eq!(
    (true, Some(("fe80::2%3".to_string(), 0))),
    run_local_address_selector_select(
      LocalAddressSelection::Address(std::net::SocketAddr::V6(std::net::SocketAddrV6::new(
        "fe80::2".parse().unwrap(),
        0,
        0,
        3
      ))),
      "fe80::1%3",
      443
    )
  );

  // An address that Envoy rejects fails the connection.
  LOCAL_ADDRESS_SELECTOR_SET_ADDRESS_ACCEPTS.with(|accepts| accepts.set(false));
  let (result, recorded) = run_local_address_selector_select(
    LocalAddressSelection::Address("127.0.0.2:0".parse().unwrap()),
    "10.0.0.1",
    443,
  );
  LOCAL_ADDRESS_SELECTOR_SET_ADDRESS_ACCEPTS.with(|accepts| accepts.set(true));
  assert!(!result);
  assert!(recorded.is_some());
}

#[test]
fn test_local_address_selector_select_rejects_an_invalid_endpoint() {
  use local_address_selector::LocalAddressSelection;

  LOCAL_ADDRESS_SELECTOR_ENDPOINT.with(|seen| seen.set(None));
  assert_eq!(
    (false, None),
    run_local_address_selector_select(LocalAddressSelection::Default, "not-an-ip", 443)
  );
  assert_eq!(
    (false, None),
    run_local_address_selector_select(LocalAddressSelection::Default, "10.0.0.1", 65536)
  );
  assert_eq!(
    (false, None),
    run_local_address_selector_select(LocalAddressSelection::Default, "10.0.0.1%2", 443)
  );
  assert_eq!(
    (false, None),
    run_local_address_selector_select(LocalAddressSelection::Default, "fe80::1%eth0", 443)
  );
  // The module is not asked about an endpoint it cannot represent.
  assert!(LOCAL_ADDRESS_SELECTOR_ENDPOINT
    .with(|seen| seen.get())
    .is_none());
}

#[test]
fn test_local_address_selector_select_recovers_from_panic() {
  // Selection runs on worker threads, so a panic must be caught at the FFI boundary and fail the
  // connection rather than unwinding across the ABI.
  struct PanicConfig;
  impl local_address_selector::LocalAddressSelectorConfig for PanicConfig {
    fn select(
      &self,
      _endpoint: std::net::SocketAddr,
    ) -> local_address_selector::LocalAddressSelection {
      panic!("intentional panic in select");
    }
  }

  let config_ptr = local_address_selector_config_ptr(Box::new(PanicConfig));
  let result = unsafe {
    local_address_selector::envoy_dynamic_module_on_local_address_selector_select(
      config_ptr,
      std::ptr::null_mut(),
      local_address_selector_envoy_buffer("10.0.0.1"),
      443,
    )
  };
  assert!(!result);
  unsafe {
    local_address_selector::envoy_dynamic_module_on_local_address_selector_config_destroy(
      config_ptr,
    );
  }
}

#[test]
fn test_local_address_selector_config_destroy_recovers_from_panic() {
  struct PanicOnDrop;
  impl local_address_selector::LocalAddressSelectorConfig for PanicOnDrop {
    fn select(
      &self,
      _endpoint: std::net::SocketAddr,
    ) -> local_address_selector::LocalAddressSelection {
      local_address_selector::LocalAddressSelection::Default
    }
  }
  impl Drop for PanicOnDrop {
    fn drop(&mut self) {
      panic!("intentional panic in drop");
    }
  }

  let config_ptr = local_address_selector_config_ptr(Box::new(PanicOnDrop));
  // Returning normally shows the panic did not unwind across the ABI.
  unsafe {
    local_address_selector::envoy_dynamic_module_on_local_address_selector_config_destroy(
      config_ptr,
    );
  }
}

#[test]
fn test_local_address_selector_config_new_recovers_from_panic() {
  // This is the only test that registers the global factory.
  let new_fn: NewLocalAddressSelectorConfigFunction = |_, _, _| panic!("intentional panic");
  NEW_LOCAL_ADDRESS_SELECTOR_CONFIG_FUNCTION
    .set(new_fn)
    .unwrap();
  let config_ptr = unsafe {
    local_address_selector::envoy_dynamic_module_on_local_address_selector_config_new(
      std::ptr::null_mut(),
      local_address_selector_envoy_buffer("selector"),
      local_address_selector_envoy_buffer(""),
      local_address_selector_envoy_buffer("cluster_0"),
    )
  };
  assert!(config_ptr.is_null());
}

// =============================================================================
// Load Balancer Config HTTP Callout and Timer tests.
// =============================================================================

struct RecordingLbConfig {
  callout_done: std::sync::Arc<AtomicBool>,
  timer: std::sync::Arc<AtomicBool>,
  server_initialized: std::sync::Arc<AtomicBool>,
}

impl LoadBalancerConfig for RecordingLbConfig {
  fn new_load_balancer(&self, _envoy_lb: &dyn EnvoyLoadBalancer) -> Box<dyn LoadBalancer> {
    unimplemented!()
  }

  fn on_http_callout_done(
    &self,
    _envoy_config: &dyn EnvoyLbConfig,
    callout_id: u64,
    result: abi::envoy_dynamic_module_type_http_callout_result,
    response_headers: Option<&[(EnvoyBuffer, EnvoyBuffer)]>,
    response_body: Option<&[EnvoyBuffer]>,
  ) {
    assert_eq!(4, callout_id);
    assert_eq!(
      abi::envoy_dynamic_module_type_http_callout_result::Reset,
      result
    );
    let headers = response_headers.expect("headers should be present");
    assert_eq!(2, headers.len());
    assert_eq!(b":status", headers[0].0.as_slice());
    assert_eq!(b"200", headers[0].1.as_slice());
    assert_eq!(b"x-foo", headers[1].0.as_slice());
    assert_eq!(b"bar", headers[1].1.as_slice());
    let body = response_body.expect("body should be present");
    assert_eq!(1, body.len());
    assert_eq!(b"ok", body[0].as_slice());
    self
      .callout_done
      .store(true, std::sync::atomic::Ordering::SeqCst);
  }

  fn on_timer_fired(&self, envoy_config: &dyn EnvoyLbConfig) {
    envoy_config.disable_timer();
    self.timer.store(true, std::sync::atomic::Ordering::SeqCst);
  }

  fn on_server_initialized(&self, _envoy_config: &dyn EnvoyLbConfig) {
    self
      .server_initialized
      .store(true, std::sync::atomic::Ordering::SeqCst);
  }
}

/// Tests that FFI hooks correctly dispatch to the LoadBalancerConfig trait.
#[test]
fn test_lb_config_hooks_dispatch_to_the_trait() {
  let callout_done = std::sync::Arc::new(AtomicBool::new(false));
  let timer = std::sync::Arc::new(AtomicBool::new(false));
  let server_initialized = std::sync::Arc::new(AtomicBool::new(false));
  let inner: Box<dyn LoadBalancerConfig> = Box::new(RecordingLbConfig {
    callout_done: callout_done.clone(),
    timer: timer.clone(),
    server_initialized: server_initialized.clone(),
  });
  let module_ptr = Box::into_raw(Box::new(inner));
  let dummy_config_ptr = 0x5678 as abi::envoy_dynamic_module_type_lb_config_envoy_ptr;
  unsafe {
    let headers = [
      abi::envoy_dynamic_module_type_envoy_http_header {
        key_ptr: b":status".as_ptr() as *const _,
        key_length: 7,
        value_ptr: b"200".as_ptr() as *const _,
        value_length: 3,
      },
      abi::envoy_dynamic_module_type_envoy_http_header {
        key_ptr: b"x-foo".as_ptr() as *const _,
        key_length: 5,
        value_ptr: b"bar".as_ptr() as *const _,
        value_length: 3,
      },
    ];
    let body = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: b"ok".as_ptr() as *const _,
      length: 2,
    };
    envoy_dynamic_module_on_lb_config_http_callout_done(
      dummy_config_ptr,
      module_ptr as abi::envoy_dynamic_module_type_lb_config_module_ptr,
      4,
      abi::envoy_dynamic_module_type_http_callout_result::Reset,
      headers.as_ptr(),
      headers.len(),
      &body as *const _,
      1,
    );
    assert!(callout_done.load(std::sync::atomic::Ordering::SeqCst));
    assert!(!timer.load(std::sync::atomic::Ordering::SeqCst));
    assert!(!server_initialized.load(std::sync::atomic::Ordering::SeqCst));

    LB_LAST_CONFIG_PTR.with(|recorded| recorded.set(0));
    envoy_dynamic_module_on_lb_config_timer_fired(
      dummy_config_ptr,
      module_ptr as abi::envoy_dynamic_module_type_lb_config_module_ptr,
    );
    assert!(timer.load(std::sync::atomic::Ordering::SeqCst));
    assert!(!server_initialized.load(std::sync::atomic::Ordering::SeqCst));
    assert_eq!(
      dummy_config_ptr as usize,
      LB_LAST_CONFIG_PTR.with(|recorded| recorded.get())
    );

    envoy_dynamic_module_on_lb_config_server_initialized(
      dummy_config_ptr,
      module_ptr as abi::envoy_dynamic_module_type_lb_config_module_ptr,
    );
    assert!(server_initialized.load(std::sync::atomic::Ordering::SeqCst));

    drop(Box::from_raw(module_ptr));
  }
}

struct DefaultLbConfig;

impl LoadBalancerConfig for DefaultLbConfig {
  fn new_load_balancer(&self, _envoy_lb: &dyn EnvoyLoadBalancer) -> Box<dyn LoadBalancer> {
    unimplemented!()
  }
}

/// Tests that default implementations of the LoadBalancerConfig hooks are no-ops.
#[test]
fn test_lb_config_default_hooks_are_noops() {
  let inner: Box<dyn LoadBalancerConfig> = Box::new(DefaultLbConfig);
  let dummy_envoy_config = EnvoyLbConfigImpl::new(std::ptr::null_mut());
  inner.on_http_callout_done(
    &dummy_envoy_config,
    1,
    abi::envoy_dynamic_module_type_http_callout_result::Success,
    None,
    None,
  );
  inner.on_timer_fired(&dummy_envoy_config);
  inner.on_server_initialized(&dummy_envoy_config);

  let module_ptr = Box::into_raw(Box::new(inner));
  unsafe {
    envoy_dynamic_module_on_lb_config_http_callout_done(
      std::ptr::null_mut(),
      module_ptr as abi::envoy_dynamic_module_type_lb_config_module_ptr,
      1,
      abi::envoy_dynamic_module_type_http_callout_result::Success,
      std::ptr::null(),
      0,
      std::ptr::null(),
      0,
    );
    envoy_dynamic_module_on_lb_config_timer_fired(
      std::ptr::null_mut(),
      module_ptr as abi::envoy_dynamic_module_type_lb_config_module_ptr,
    );
    envoy_dynamic_module_on_lb_config_server_initialized(
      std::ptr::null_mut(),
      module_ptr as abi::envoy_dynamic_module_type_lb_config_module_ptr,
    );
    drop(Box::from_raw(module_ptr));
  }
}

/// Tests that send_http_callout forwards parameters to the Envoy ABI callback.
#[test]
fn test_lb_config_send_http_callout_forwards_to_the_abi() {
  let config = EnvoyLbConfigImpl::new(std::ptr::null_mut());
  let (result, callout_id) = config.send_http_callout(
    "test-cluster",
    &[
      (":method", b"GET"),
      (":path", b"/"),
      ("host", b"example.com"),
    ],
    Some(b"hi"),
    25,
  );
  assert_eq!(
    abi::envoy_dynamic_module_type_http_callout_init_result::Success,
    result
  );
  assert_eq!(7, callout_id);
  LB_CALLOUT_CLUSTER.with(|recorded| assert_eq!("test-cluster", recorded.borrow().as_str()));
  LB_CALLOUT_HEADERS.with(|recorded| {
    let headers = recorded.borrow();
    assert_eq!(3, headers.len());
    assert_eq!(":method", headers[0].0);
    assert_eq!(b"GET", headers[0].1.as_slice());
    assert_eq!(":path", headers[1].0);
    assert_eq!(b"/", headers[1].1.as_slice());
    assert_eq!("host", headers[2].0);
    assert_eq!(b"example.com", headers[2].1.as_slice());
  });
  LB_CALLOUT_BODY.with(|recorded| assert_eq!(2, recorded.get()));
  LB_CALLOUT_BODY_BYTES.with(|recorded| assert_eq!(b"hi", recorded.borrow().as_slice()));
  LB_CALLOUT_TIMEOUT.with(|recorded| assert_eq!(25, recorded.get()));

  let (result, _) = config.send_http_callout(
    "test-cluster",
    &[
      (":method", b"GET"),
      (":path", b"/"),
      ("host", b"example.com"),
    ],
    None,
    25,
  );
  assert_eq!(
    abi::envoy_dynamic_module_type_http_callout_init_result::Success,
    result
  );
  LB_CALLOUT_BODY.with(|recorded| assert_eq!(0, recorded.get()));
  LB_CALLOUT_BODY_BYTES.with(|recorded| assert_eq!(b"", recorded.borrow().as_slice()));
}

/// Tests that timer and schedule callbacks forward to the Envoy ABI.
#[test]
fn test_lb_config_timer_and_schedule_forward_to_the_abi() {
  LB_TIMER_MS.with(|recorded| recorded.set(None));
  LB_TIMER_DISABLED.with(|recorded| recorded.set(false));
  LB_SCHEDULED.with(|recorded| recorded.set(false));
  LB_SIGNAL_INIT_COMPLETE.with(|recorded| recorded.set(false));
  LB_LAST_CONFIG_PTR.with(|recorded| recorded.set(0));

  let dummy_config_ptr = 0x5678 as abi::envoy_dynamic_module_type_lb_config_envoy_ptr;
  let config = EnvoyLbConfigImpl::new(dummy_config_ptr);

  config.enable_timer(40);
  LB_TIMER_MS.with(|recorded| assert_eq!(Some(40), recorded.get()));
  LB_TIMER_DISABLED.with(|recorded| assert!(!recorded.get()));
  LB_SCHEDULED.with(|recorded| assert!(!recorded.get()));
  LB_SIGNAL_INIT_COMPLETE.with(|recorded| assert!(!recorded.get()));

  config.disable_timer();
  LB_TIMER_DISABLED.with(|recorded| assert!(recorded.get()));
  LB_SCHEDULED.with(|recorded| assert!(!recorded.get()));
  LB_SIGNAL_INIT_COMPLETE.with(|recorded| assert!(!recorded.get()));
  assert_eq!(0x5678, LB_LAST_CONFIG_PTR.with(|recorded| recorded.get()));

  LB_SCHEDULE_RESULT.with(|recorded| recorded.set(false));
  assert!(!config.schedule_on_server_initialized(InitMode::Inline));

  LB_SCHEDULE_RESULT.with(|recorded| recorded.set(true));
  assert!(config.schedule_on_server_initialized(InitMode::Inline));
  LB_SCHEDULED.with(|recorded| assert!(recorded.get()));
  LB_SCHEDULE_MODE.with(|recorded| {
    assert_eq!(
      Some(abi::envoy_dynamic_module_type_lb_config_init_mode::Inline),
      recorded.get()
    )
  });
  assert_eq!(0x5678, LB_LAST_CONFIG_PTR.with(|recorded| recorded.get()));

  // Test non-default enum variant AsyncPending.
  LB_SCHEDULED.with(|recorded| recorded.set(false));
  LB_SCHEDULE_MODE.with(|recorded| recorded.set(None));
  assert!(config.schedule_on_server_initialized(InitMode::AsyncPending));
  LB_SCHEDULED.with(|recorded| assert!(recorded.get()));
  LB_SCHEDULE_MODE.with(|recorded| {
    assert_eq!(
      Some(abi::envoy_dynamic_module_type_lb_config_init_mode::AsyncPending),
      recorded.get()
    )
  });
  LB_SIGNAL_INIT_COMPLETE.with(|recorded| assert!(!recorded.get()));

  LB_SIGNAL_INIT_COMPLETE_RESULT.with(|recorded| recorded.set(false));
  assert!(!config.signal_init_complete());

  LB_SIGNAL_INIT_COMPLETE_RESULT.with(|recorded| recorded.set(true));
  LB_LAST_CONFIG_PTR.with(|recorded| recorded.set(0));
  assert!(config.signal_init_complete());
  LB_SIGNAL_INIT_COMPLETE.with(|recorded| assert!(recorded.get()));
  assert_eq!(0x5678, LB_LAST_CONFIG_PTR.with(|recorded| recorded.get()));
}

// The mock reads only the upstream source, key "connection.state", and fields "ip" (the string
// behind the logger pointer) and "port" (8443).
fn mock_filter_state_field(
  source: abi::envoy_dynamic_module_type_filter_state_source,
  key: abi::envoy_dynamic_module_type_module_buffer,
  field: abi::envoy_dynamic_module_type_module_buffer,
) -> Option<String> {
  if source != abi::envoy_dynamic_module_type_filter_state_source::Upstream
    || module_buffer_to_string(key) != "connection.state"
  {
    return None;
  }
  Some(module_buffer_to_string(field))
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_access_logger_get_filter_state_field_string(
  logger: abi::envoy_dynamic_module_type_access_logger_envoy_ptr,
  source: abi::envoy_dynamic_module_type_filter_state_source,
  key: abi::envoy_dynamic_module_type_module_buffer,
  field: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut abi::envoy_dynamic_module_type_envoy_buffer,
) -> bool {
  assert!(!logger.is_null());
  unsafe {
    *result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
  }
  if mock_filter_state_field(source, key, field).as_deref() != Some("ip") {
    return false;
  }
  let value = unsafe { &*(logger as *const String) };
  unsafe {
    *result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: value.as_ptr() as *const _,
      length: value.len(),
    };
  }
  true
}

#[no_mangle]
pub extern "C" fn envoy_dynamic_module_callback_access_logger_get_filter_state_field_int(
  logger: abi::envoy_dynamic_module_type_access_logger_envoy_ptr,
  source: abi::envoy_dynamic_module_type_filter_state_source,
  key: abi::envoy_dynamic_module_type_module_buffer,
  field: abi::envoy_dynamic_module_type_module_buffer,
  result: *mut i64,
) -> bool {
  assert!(!logger.is_null());
  if mock_filter_state_field(source, key, field).as_deref() != Some("port") {
    return false;
  }
  unsafe {
    *result = 8443;
  }
  true
}

#[test]
fn test_access_logger_filter_state_fields() {
  use abi::envoy_dynamic_module_type_filter_state_source::{Stream, Upstream};
  let key = "connection.state";
  for ip in ["192.0.2.7", "2001:db8::7", ""] {
    let mut value = ip.to_owned();
    let ctx = access_log::LogContext::new(
      &mut value as *mut String as *mut std::ffi::c_void,
      access_log::AccessLogType::DownstreamEnd,
    );
    let result = ctx
      .get_filter_state_field_string(Upstream, key, "ip")
      .unwrap();
    assert_eq!(ip.as_bytes(), result.as_slice());
    assert_eq!(value.as_ptr(), result.as_slice().as_ptr());
    assert_eq!(
      Some(8443),
      ctx.get_filter_state_field_int(Upstream, key, "port")
    );
    assert!(ctx
      .get_filter_state_field_string(Upstream, key, "port")
      .is_none());
    assert!(ctx
      .get_filter_state_field_int(Upstream, key, "ip")
      .is_none());
    assert!(ctx
      .get_filter_state_field_string(Upstream, key, "missing")
      .is_none());
    assert!(ctx
      .get_filter_state_field_string(Upstream, "missing", "ip")
      .is_none());
    assert!(ctx
      .get_filter_state_field_string(Stream, key, "ip")
      .is_none());
    assert!(ctx
      .get_filter_state_field_int(Stream, key, "port")
      .is_none());
  }
}
