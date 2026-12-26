//! Integration test module for health checker dynamic modules.
//!
//! A single `.so` registers a health checker factory that dispatches by `health_checker_name`. The
//! configured mode, one of those `parse_mode` lists, controls what the session reports. On each
//! interval the session exercises every host accessor. Most modes report from a thread that the
//! first interval starts, mirroring how a real module would do its check off the main thread. The
//! timeout modes never report, and the "inline" and "on_destroy" modes report from a hook on the
//! main thread.

use envoy_proxy_dynamic_modules_rust_sdk::health_checker::*;
use envoy_proxy_dynamic_modules_rust_sdk::*;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;

declare_all_init_functions!(init, health_checker: new_health_checker_config_fn);

fn init() -> bool {
  true
}

#[derive(Clone, Copy)]
enum Mode {
  Healthy,
  Degraded,
  Unhealthy,
  Timeout,
  Double,
  // Sets metadata on the first interval only, then reports healthy.
  Metadata,
  // Sets metadata on every interval and never reports, so the timeout resolves the check.
  MetadataTimeout,
  // Reports healthy from the interval hook itself, so the report is queued when the hook returns.
  Inline,
  // Reports healthy from another thread until the session is destroyed.
  Repeat,
  // Reports healthy only while the session is destroyed.
  OnDestroy,
}

fn parse_mode(config: &[u8]) -> Mode {
  match std::str::from_utf8(config).unwrap_or("healthy").trim() {
    "degraded" => Mode::Degraded,
    "unhealthy" => Mode::Unhealthy,
    "timeout" => Mode::Timeout,
    "double" => Mode::Double,
    "metadata" => Mode::Metadata,
    "metadata_timeout" => Mode::MetadataTimeout,
    "inline" => Mode::Inline,
    "repeat" => Mode::Repeat,
    "on_destroy" => Mode::OnDestroy,
    _ => Mode::Healthy,
  }
}

/// Health checker factory: dispatches by `health_checker_name`. Returning `None` for an unknown
/// name causes Envoy to reject the health-check configuration at config load time.
fn new_health_checker_config_fn(name: &str, config: &[u8]) -> Option<Box<dyn HealthCheckerConfig>> {
  match name {
    "test_health_checker" => Some(Box::new(TestHealthCheckerConfig {
      mode: parse_mode(config),
    })),
    _ => None,
  }
}

struct TestHealthCheckerConfig {
  mode: Mode,
}

impl HealthCheckerConfig for TestHealthCheckerConfig {
  fn new_session(&self, host: &HealthCheckHost) -> Box<dyn HealthCheckerSession> {
    // Exercise host accessors on the main thread during session creation.
    let _ = host.address();
    Box::new(TestHealthCheckerSession {
      mode: self.mode,
      thread: None,
      stop: Arc::new(AtomicBool::new(false)),
      destroy_reporter: None,
    })
  }
}

struct TestHealthCheckerSession {
  mode: Mode,
  // The reporting thread is joined on drop so it never outlives the session (and thus the checker
  // and dispatcher it posts to).
  thread: Option<std::thread::JoinHandle<()>>,
  // Ends the reporting thread of the repeat mode.
  stop: Arc<AtomicBool>,
  // Set by the on_destroy mode.
  destroy_reporter: Option<Reporter>,
}

impl Drop for TestHealthCheckerSession {
  fn drop(&mut self) {
    if let Some(reporter) = self.destroy_reporter.take() {
      reporter.report(HostHealth::Healthy);
    }
    self.stop.store(true, Ordering::Relaxed);
    if let Some(handle) = self.thread.take() {
      let _ = handle.join();
    }
  }
}

impl HealthCheckerSession for TestHealthCheckerSession {
  fn on_interval(&mut self, host: &HealthCheckHost, reporter: Reporter) {
    // Exercise every host accessor on the main thread before going asynchronous: present keys,
    // a wrong-typed lookup, a missing key, and the current health.
    let _ = host.address();
    let _ = host.metadata_string("envoy.lb", "str_key");
    let _ = host.metadata_number("envoy.lb", "num_key");
    let _ = host.metadata_bool("envoy.lb", "bool_key");
    let _ = host.metadata_string("envoy.lb", "num_key"); // wrong type -> None
    let _ = host.metadata_number("envoy.lb", "str_key"); // wrong type -> None
    let _ = host.metadata_bool("envoy.lb", "str_key"); // wrong type -> None
    let _ = host.metadata_string("envoy.lb", "missing"); // missing key -> None
    let _ = host.metadata_string("missing.ns", "k"); // missing namespace -> None
    let _ = host.health();

    // Metadata is staged by Envoy and applied when the check resolves. The reserved key is
    // rejected.
    match self.mode {
      Mode::Metadata if self.thread.is_none() => {
        host.set_health_metadata("probe", "ok");
        host.set_health_metadata("http_status_code", "200");
      },
      Mode::MetadataTimeout => {
        host.set_health_metadata("probe", "timed_out");
      },
      _ => {},
    }

    // Start at most one thread, although the interval keeps firing, so that teardown has a single
    // thread to join.
    if self.thread.is_some() {
      return;
    }
    let mode = self.mode;
    match mode {
      // Never report; Envoy's timeout fires and records a failure.
      Mode::Timeout | Mode::MetadataTimeout => {},
      // Report twice from another thread; the second result is ignored by Envoy.
      Mode::Double => {
        self.thread = Some(std::thread::spawn(move || {
          reporter.report(HostHealth::Healthy);
          reporter.report(HostHealth::Healthy);
        }));
      },
      Mode::Inline => reporter.report(HostHealth::Healthy),
      Mode::OnDestroy => self.destroy_reporter = Some(reporter),
      Mode::Repeat => {
        let stop = self.stop.clone();
        self.thread = Some(std::thread::spawn(move || {
          while !stop.load(Ordering::Relaxed) {
            reporter.report(HostHealth::Healthy);
            // Keeps the queue of the main thread short.
            std::thread::sleep(std::time::Duration::from_micros(100));
          }
          // The session is being destroyed and waits for this thread.
          reporter.report(HostHealth::Healthy);
        }));
      },
      _ => {
        let health = match mode {
          Mode::Degraded => HostHealth::Degraded,
          Mode::Unhealthy => HostHealth::Unhealthy,
          _ => HostHealth::Healthy,
        };
        self.thread = Some(std::thread::spawn(move || {
          reporter.report(health);
        }));
      },
    }
  }

  fn on_timeout(&mut self) {}
}
