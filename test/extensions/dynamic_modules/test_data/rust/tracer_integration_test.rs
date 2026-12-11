//! Integration test module for tracer dynamic modules.
//!
//! Registers a tracer, selecting the implementation by `tracer_name`. Metrics are defined once at
//! config-creation time, and every span lifecycle hook maintains per-span state: baggage
//! round-trips through an in-memory map, trace/span ids are generated per span, and context
//! injection writes back into the Envoy-side span.

use envoy_proxy_dynamic_modules_rust_sdk::tracer::*;
use envoy_proxy_dynamic_modules_rust_sdk::*;
use std::collections::HashMap;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;

declare_all_init_functions!(init, tracer: new_tracer_config_fn);

fn init() -> bool {
  true
}

/// Tracer factory: selects the implementation by `tracer_name`. Returning `None` for an
/// unknown name causes Envoy to reject the tracer configuration at config load time.
fn new_tracer_config_fn(
  ctx: TracerConfigContext,
  name: &str,
  _config: &[u8],
) -> Option<Box<dyn TracerConfig>> {
  match name {
    "test_tracer" => Some(Box::new(RustTracerConfig {
      metrics: Arc::new(TracerMetrics::new(ctx)),
    })),
    _ => None,
  }
}

/// Counter handles shared by every span created from this config, so each lifecycle hook can
/// report metrics back to Envoy's stats tree.
struct TracerMetrics {
  ctx: TracerConfigContext,
  spans_started: TracerCounterHandle,
  spans_finished: TracerCounterHandle,
  tags_set: TracerCounterHandle,
  children_spawned: TracerCounterHandle,
  next_id: AtomicU64,
}

impl TracerMetrics {
  fn new(ctx: TracerConfigContext) -> Self {
    let spans_started = ctx
      .define_counter("spans_started")
      .expect("define spans_started");
    let spans_finished = ctx
      .define_counter("spans_finished")
      .expect("define spans_finished");
    let tags_set = ctx.define_counter("tags_set").expect("define tags_set");
    let children_spawned = ctx
      .define_counter("children_spawned")
      .expect("define children_spawned");
    Self {
      ctx,
      spans_started,
      spans_finished,
      tags_set,
      children_spawned,
      next_id: AtomicU64::new(0),
    }
  }
}

struct RustTracerConfig {
  metrics: Arc<TracerMetrics>,
}

impl TracerConfig for RustTracerConfig {
  fn start_span(
    &self,
    _envoy_span: &dyn EnvoyTracerSpan,
    _operation_name: &str,
    _traced: bool,
    _reason: TraceReason,
  ) -> Option<Box<dyn TracerSpan>> {
    let _ = self
      .metrics
      .ctx
      .increment_counter(self.metrics.spans_started, 1);
    let id = self.metrics.next_id.fetch_add(1, Ordering::Relaxed);
    Some(Box::new(RustTracerSpan::new(self.metrics.clone(), id)))
  }
}

struct RustTracerSpan {
  metrics: Arc<TracerMetrics>,
  id: u64,
  baggage: HashMap<String, String>,
}

impl RustTracerSpan {
  fn new(metrics: Arc<TracerMetrics>, id: u64) -> Self {
    Self {
      metrics,
      id,
      baggage: HashMap::new(),
    }
  }
}

impl TracerSpan for RustTracerSpan {
  fn set_operation(&mut self, _operation: &str) {}

  fn set_tag(&mut self, _key: &str, _value: &str) {
    let _ = self.metrics.ctx.increment_counter(self.metrics.tags_set, 1);
  }

  fn log(&mut self, _timestamp_ns: i64, _event: &str) {}

  fn finish(&mut self) {
    let _ = self
      .metrics
      .ctx
      .increment_counter(self.metrics.spans_finished, 1);
  }

  fn inject_context(&mut self, envoy_span: &dyn EnvoyTracerSpan) {
    if let Some(trace_id) = self.get_trace_id() {
      envoy_span.set_context_value("x-rust-trace-id", trace_id.as_bytes());
    }
  }

  fn spawn_child(&mut self, _name: &str, _start_time_ns: i64) -> Option<Box<dyn TracerSpan>> {
    let _ = self
      .metrics
      .ctx
      .increment_counter(self.metrics.children_spawned, 1);
    let id = self.metrics.next_id.fetch_add(1, Ordering::Relaxed);
    Some(Box::new(RustTracerSpan::new(self.metrics.clone(), id)))
  }

  fn set_sampled(&mut self, _sampled: bool) {}

  // Deliberately overrides the SDK's `true` default.
  fn use_local_decision(&self) -> bool {
    false
  }

  fn get_baggage(&self, key: &str) -> Option<String> {
    self.baggage.get(key).cloned()
  }

  fn set_baggage(&mut self, key: &str, value: &str) {
    self.baggage.insert(key.to_string(), value.to_string());
  }

  fn get_trace_id(&self) -> Option<String> {
    Some(format!("rust-trace-{}", self.id))
  }

  fn get_span_id(&self) -> Option<String> {
    Some(format!("rust-span-{}", self.id))
  }
}
