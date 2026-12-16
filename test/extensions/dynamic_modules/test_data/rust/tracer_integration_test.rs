//! Integration test module for tracer dynamic modules.
//!
//! Registers a tracer, selecting the implementation by `name`. Metrics are defined once at
//! config-creation time, and every span lifecycle hook maintains per-span state: baggage
//! round-trips through an in-memory map, span ids are generated per span, and context injection
//! writes back into the Envoy-side span.
//!
//! Pinned test values:
//! - Trace/span ids are `"trace-{id}"`/`"span-{id}"`, where `id` comes from one counter per
//!   tracer config. A child shares its parent's trace id.
//! - `"null_span"` as `operation_name`/`name` makes `start_span`/`spawn_child` return `None`.
//! - Baggage keys equal the hook's parameter name (e.g. `operation` from `set_operation`), except
//!   `set_tag`/`set_baggage`, which use the caller's key directly.
//! - `reason` matches `Tracing::Reason`'s enumerator spellings.
//! - Context keys: `"x-test-header"` (read by `start_span`), `"x-test-trace-id"` (written by
//!   `inject_context`).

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
    "test_tracer" => Some(Box::new(TracerConfigImpl {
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

struct TracerConfigImpl {
  metrics: Arc<TracerMetrics>,
}

impl TracerConfig for TracerConfigImpl {
  fn start_span(
    &self,
    envoy_span: &dyn EnvoyTracerSpan,
    operation_name: &str,
    traced: bool,
    reason: TraceReason,
  ) -> Option<Box<dyn TracerSpan>> {
    if operation_name == "null_span" {
      return None;
    }
    let _ = self
      .metrics
      .ctx
      .increment_counter(self.metrics.spans_started, 1);
    let id = self.metrics.next_id.fetch_add(1, Ordering::Relaxed);
    let trace_id = format!("trace-{}", id);
    let mut span = TracerSpanImpl::new(self.metrics.clone(), trace_id, id);
    span
      .baggage
      .insert("operation_name".to_string(), operation_name.to_string());
    span
      .baggage
      .insert("traced".to_string(), traced.to_string());
    span
      .baggage
      .insert("reason".to_string(), format!("{:?}", reason));
    if let Some(value) = envoy_span.get_context_value("x-test-header") {
      span.baggage.insert(
        "x-test-header".to_string(),
        String::from_utf8(value).unwrap(),
      );
    }
    Some(Box::new(span))
  }
}

struct TracerSpanImpl {
  metrics: Arc<TracerMetrics>,
  trace_id: String,
  id: u64,
  baggage: HashMap<String, String>,
}

impl TracerSpanImpl {
  fn new(metrics: Arc<TracerMetrics>, trace_id: String, id: u64) -> Self {
    Self {
      metrics,
      trace_id,
      id,
      baggage: HashMap::new(),
    }
  }
}

impl TracerSpan for TracerSpanImpl {
  fn set_operation(&mut self, operation: &str) {
    self
      .baggage
      .insert("operation".to_string(), operation.to_string());
  }

  fn set_tag(&mut self, key: &str, value: &str) {
    let _ = self.metrics.ctx.increment_counter(self.metrics.tags_set, 1);
    self.baggage.insert(key.to_string(), value.to_string());
  }

  fn reserve_tags(&mut self, size: usize) {
    self.baggage.insert("size".to_string(), size.to_string());
  }

  fn log(&mut self, timestamp_ns: i64, event: &str) {
    self
      .baggage
      .insert("timestamp_ns".to_string(), timestamp_ns.to_string());
    self.baggage.insert("event".to_string(), event.to_string());
  }

  fn finish(&mut self) {
    let _ = self
      .metrics
      .ctx
      .increment_counter(self.metrics.spans_finished, 1);
  }

  fn inject_context(&mut self, envoy_span: &dyn EnvoyTracerSpan) {
    if let Some(trace_id) = self.get_trace_id() {
      envoy_span.set_context_value("x-test-trace-id", trace_id.as_bytes());
    }
  }

  fn spawn_child(&mut self, name: &str, start_time_ns: i64) -> Option<Box<dyn TracerSpan>> {
    if name == "null_span" {
      return None;
    }
    let _ = self
      .metrics
      .ctx
      .increment_counter(self.metrics.children_spawned, 1);

    let id = self.metrics.next_id.fetch_add(1, Ordering::Relaxed);
    let mut child = TracerSpanImpl::new(self.metrics.clone(), self.trace_id.clone(), id);
    child.baggage.insert("name".to_string(), name.to_string());
    child
      .baggage
      .insert("start_time_ns".to_string(), start_time_ns.to_string());
    Some(Box::new(child))
  }

  fn set_sampled(&mut self, sampled: bool) {
    self
      .baggage
      .insert("sampled".to_string(), sampled.to_string());
  }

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
    Some(self.trace_id.clone())
  }

  fn get_span_id(&self) -> Option<String> {
    Some(format!("span-{}", self.id))
  }
}
