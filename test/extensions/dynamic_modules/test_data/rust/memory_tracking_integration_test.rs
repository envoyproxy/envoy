use abi::*;
use envoy_proxy_dynamic_modules_rust_sdk::memory::{
  report_memory_usage,
  MemoryResourceMonitor,
  TrackingAllocator,
};
use envoy_proxy_dynamic_modules_rust_sdk::resource_monitor::{
  EnvoyResourceMonitorConfig,
  ResourceMonitor,
};
use envoy_proxy_dynamic_modules_rust_sdk::*;
use std::num::NonZeroU64;
use std::sync::{Arc, Mutex};

#[global_allocator]
static ALLOCATOR: TrackingAllocator = TrackingAllocator::new(std::alloc::System);

declare_all_init_functions!(
  init,
  http: new_http_filter_config_fn,
  resource_monitor: new_resource_monitor_fn,
);

fn init() -> bool {
  report_memory_usage(&ALLOCATOR);
  true
}

/// Creates a monitor that reports the memory of the module against the heap size in bytes that the
/// configuration holds. Envoy sets the hard limit of the allocator from `memory_limit_bytes`, and a
/// load without it leaves the limit in place. The module stays loaded between the tests of a test
/// binary, so a configuration that ends with `remove_limit` removes the limit that an earlier test
/// set.
fn new_resource_monitor_fn(
  name: &str,
  config: &[u8],
  _envoy_config: &mut EnvoyResourceMonitorConfig,
) -> Option<Box<dyn ResourceMonitor>> {
  if name != "memory" {
    return None;
  }
  let mut words = std::str::from_utf8(config).ok()?.split_whitespace();
  let max_heap_size_bytes: NonZeroU64 = words.next()?.parse().ok()?;
  match words.next() {
    Some("remove_limit") => ALLOCATOR.remove_limit(),
    Some(_) => return None,
    None => {},
  }
  Some(Box::new(MemoryResourceMonitor::new(
    &ALLOCATOR,
    max_heap_size_bytes,
  )))
}

/// The memory retained by the module until a request releases it.
static RETAINED: Mutex<Vec<Vec<u8>>> = Mutex::new(Vec::new());

/// Creates the `memory` filter. A non-empty configuration names the load shed point that the
/// filter checks before it retains memory, which must exist.
fn new_http_filter_config_fn<EC: EnvoyHttpFilterConfig, EHF: EnvoyHttpFilter>(
  envoy_filter_config: &mut EC,
  name: &str,
  config: &[u8],
) -> Option<Box<dyn HttpFilterConfig<EHF>>> {
  if name != "memory" {
    return None;
  }
  let retain_load_shed_point = match std::str::from_utf8(config).ok()? {
    "" => None,
    load_shed_point_name => Some(Arc::from(
      envoy_filter_config.get_load_shed_point(load_shed_point_name)?,
    )),
  };
  Some(Box::new(MemoryFilterConfig {
    retain_load_shed_point,
  }))
}

struct MemoryFilterConfig {
  retain_load_shed_point: Option<Arc<dyn EnvoyLoadShedPoint>>,
}

impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for MemoryFilterConfig {
  fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
    Box::new(MemoryFilter {
      retain_load_shed_point: self.retain_load_shed_point.clone(),
    })
  }
}

/// Retains the number of bytes in the `x-retain-bytes` request header, releases all the retained
/// memory when the `x-release` request header is present, and replies without an upstream. A
/// retention that the load shed point sheds is replied to with a 503, and one that the memory
/// limit refuses with a 507.
struct MemoryFilter {
  retain_load_shed_point: Option<Arc<dyn EnvoyLoadShedPoint>>,
}

impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for MemoryFilter {
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    _end_of_stream: bool,
  ) -> envoy_dynamic_module_type_on_http_filter_request_headers_status {
    let retain_bytes = envoy_filter
      .get_request_header_value("x-retain-bytes")
      .and_then(|value| {
        std::str::from_utf8(value.as_slice())
          .ok()?
          .parse::<usize>()
          .ok()
      });
    if let Some(bytes) = retain_bytes {
      if self
        .retain_load_shed_point
        .as_ref()
        .is_some_and(|load_shed_point| load_shed_point.should_shed_load())
      {
        envoy_filter.send_response(503, &[], Some(b"shed"), None);
        return envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration;
      }
      let mut memory = Vec::new();
      if memory.try_reserve_exact(bytes).is_err() {
        envoy_filter.send_response(507, &[], None, None);
        return envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration;
      }
      memory.resize(bytes, 1);
      RETAINED.lock().unwrap().push(memory);
    }
    if envoy_filter.get_request_header_value("x-release").is_some() {
      // Replacing the vector frees its buffer as well, which would otherwise outlive the module.
      *RETAINED.lock().unwrap() = Vec::new();
    }
    envoy_filter.send_response(200, &[], None, None);
    envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
  }
}
