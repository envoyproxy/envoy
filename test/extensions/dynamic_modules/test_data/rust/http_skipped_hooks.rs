//! An HTTP filter module whose filters answer every per-stream hook with `Continue` and count the
//! calls Envoy makes into them, as the C `http_skipped_hooks` module does. The filter config is the
//! decimal set of hooks the configuration asks Envoy to skip through
//! `HttpFilterConfig::skipped_hooks`, and a config that is not a number fails to load.

use envoy_proxy_dynamic_modules_rust_sdk::*;
use std::sync::atomic::{AtomicU64, Ordering};

declare_init_functions!(init, new_http_filter_config_fn);

// Calls into the six hooks a configuration can skip, the response headers, the request and
// response body, the request and response trailers and the stream complete hooks.
static SKIPPABLE_HOOK_CALLS: AtomicU64 = AtomicU64::new(0);
// Calls into every per-stream hook, from the filter creation to its destruction.
static STREAM_HOOK_CALLS: AtomicU64 = AtomicU64::new(0);

/// The tests read the counters through the module handle and compare them before and after a
/// stream.
#[no_mangle]
pub extern "C" fn http_skipped_hooks_skippable_calls() -> u64 {
  SKIPPABLE_HOOK_CALLS.load(Ordering::Relaxed)
}

#[no_mangle]
pub extern "C" fn http_skipped_hooks_stream_calls() -> u64 {
  STREAM_HOOK_CALLS.load(Ordering::Relaxed)
}

// Envoy calls the hooks of one filter on its worker thread, and the tests and the speed test run
// one stream at a time, so a plain load and store counts every call without the locked add a
// `fetch_add` compiles to, which would time the counter instead of the call into the module.
fn increment(counter: &AtomicU64) {
  counter.store(counter.load(Ordering::Relaxed) + 1, Ordering::Relaxed);
}

fn count_stream_call() {
  increment(&STREAM_HOOK_CALLS);
}

fn count_skippable_call() {
  increment(&SKIPPABLE_HOOK_CALLS);
  count_stream_call();
}

fn init() -> bool {
  true
}

fn new_http_filter_config_fn<EC: EnvoyHttpFilterConfig, EHF: EnvoyHttpFilter>(
  _envoy_filter_config: &mut EC,
  _name: &str,
  config: &[u8],
) -> Option<Box<dyn HttpFilterConfig<EHF>>> {
  let skipped_hooks = std::str::from_utf8(config).ok()?.parse().ok()?;
  Some(Box::new(SkippedHooksFilterConfig { skipped_hooks }))
}

struct SkippedHooksFilterConfig {
  skipped_hooks: u64,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for SkippedHooksFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    count_stream_call();
    Box::new(SkippedHooksFilter)
  }

  fn skipped_hooks(&self) -> u64 {
    self.skipped_hooks
  }
}

struct SkippedHooksFilter;

impl Drop for SkippedHooksFilter {
  fn drop(&mut self) {
    count_stream_call();
  }
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for SkippedHooksFilter {
  fn on_request_headers(
    &self,
    _envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    count_stream_call();
    abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::Continue
  }

  fn on_request_body(
    &self,
    _envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_body_status {
    count_skippable_call();
    abi::envoy_dynamic_module_type_on_http_filter_request_body_status::Continue
  }

  fn on_request_trailers(
    &self,
    _envoy_filter: &mut EHF,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status {
    count_skippable_call();
    abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status::Continue
  }

  fn on_response_headers(
    &self,
    _envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
    count_skippable_call();
    abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::Continue
  }

  fn on_response_body(
    &self,
    _envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_body_status {
    count_skippable_call();
    abi::envoy_dynamic_module_type_on_http_filter_response_body_status::Continue
  }

  fn on_response_trailers(
    &self,
    _envoy_filter: &mut EHF,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_trailers_status {
    count_skippable_call();
    abi::envoy_dynamic_module_type_on_http_filter_response_trailers_status::Continue
  }

  fn on_stream_complete(&self, _envoy_filter: &mut EHF) {
    count_skippable_call();
  }
}
