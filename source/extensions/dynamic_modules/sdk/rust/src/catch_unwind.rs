/// Opt-in panic guard that wraps a filter and catches panics at the trait boundary.
///
/// When a wrapped filter method panics, `CatchUnwind`:
/// 1. Marks the wrapper poisoned so no later callback re-enters the (possibly inconsistent) filter.
/// 2. Logs the panic payload.
/// 3. Fails closed — sends a 500 response and/or returns `StopIteration` for HTTP filters, closes
///    the connection for network filters, etc.
///
/// Subsequent callbacks on a poisoned wrapper are not forwarded to the filter:
/// - Status-returning callbacks fail closed (apply the same fail-closed action as a panic).
/// - Late async, event, and cleanup callbacks are silently skipped, except that the next scheduled
///   event carries out a stream reset or connection close that a panic scheduled.
///
/// An HTTP filter that panics in an asynchronous or event hook ends the stream, so the stream fails
/// closed even when no later hook that returns a status runs to fail it, such as when the filter
/// waits for a callout stream after the whole request arrived. A panic in `on_http_callout_done`,
/// `on_scheduled` or a callout stream headers, data or trailers hook resets the stream from that
/// hook. A panic in a callout stream complete or reset hook, or in a downstream or upstream
/// watermark hook, schedules the reset instead, which the next scheduled event of the poisoned
/// wrapper carries out, since a watermark hook runs inside a write, and a callout stream
/// complete or reset hook runs before the module's send or reset of the callout returns, which a
/// watermark hook can make. A hook that returns a status and runs a nested hook that resets the
/// stream or schedules a reset ends the stream itself, as a panic in its own call does, and
/// whenever the wrapper ends the stream itself, it drops a reset that is still scheduled. Envoy
/// drops the reset once the stream has completed. The reset needs the wrapper's own
/// `on_scheduled`, so the wrapper must be the filter that Envoy calls rather than a part of one.
///
/// Network data-path hooks and `on_http_callout_done`, `on_scheduled`, `on_timer_fired` and
/// `on_write_buffer_drained` close the connection if they panic or if a nested hook poisons the
/// wrapper while they run. Data-path hooks also return `StopIteration`. Panics in network
/// watermark hooks or `on_event` while the connection is open schedule a close instead, so the
/// connection fails closed even if no later data-path hook runs, without closing it during a
/// write-buffer or connection-event notification. Panic closes use `Abort`, discarding buffered
/// output instead of waiting for a stalled peer to drain it. A data-path or asynchronous hook that
/// closes the connection takes over any pending close. Connection-close events cancel the pending
/// close too, and Envoy drops scheduled events after the filter is destroyed. As with HTTP, the
/// wrapper must receive its own `on_scheduled` calls.
///
/// Listener filter `on_accept`, `on_data`, `on_http_callout_done` and `on_scheduled` close the
/// socket and end the listener filter chain if they panic or if a nested hook poisons the wrapper
/// while they run, which is what a panic in `max_read_bytes` answered from inside one of them does.
/// `on_accept` and `on_data` also return `StopIteration`. A successful continue from the other two
/// takes effect at once, before the wrapper can fail the hook, so the connection then goes on to
/// the rest of the chain. A panic in `max_read_bytes` returns a limit of zero and schedules the
/// close, since Envoy can ask for the limit outside any other hook and may call no other hook of a
/// filter that asks for no data. A hook that closes the socket takes over the pending close, and
/// `on_close` cancels it. As with HTTP, the wrapper must receive its own `on_scheduled` calls.
///
/// The filter is borrowed in place for each callback rather than moved out, so synchronous
/// re-entrancy (Envoy calling back into the same wrapper while a callback is still on the stack,
/// e.g. `on_stream_complete` fired inline while completing a response from `on_scheduled`) sees a
/// live filter instead of being misread as poisoned.
///
/// # Usage
///
/// ```
/// use envoy_proxy_dynamic_modules_rust_sdk::*;
///
/// struct MyFilter;
///
/// impl<EHF: EnvoyHttpFilter> HttpFilter<EHF> for MyFilter {}
///
/// struct MyFilterConfig;
///
/// impl<EHF: EnvoyHttpFilter> HttpFilterConfig<EHF> for MyFilterConfig {
///   fn new_http_filter(&self, _envoy: &mut EHF) -> Box<dyn HttpFilter<EHF>> {
///     Box::new(CatchUnwind::new(MyFilter))
///   }
/// }
/// ```
pub struct CatchUnwind<F> {
  filter: F,
  // Cell so the hooks, which all take `&self`, can still mark the wrapper poisoned.
  poisoned: std::cell::Cell<bool>,
  // Set when a panic scheduled a stream reset that the next `on_scheduled` carries out.
  reset_scheduled: std::cell::Cell<bool>,
  // Set once the wrapper reset the stream itself, from the hook that panicked or from a scheduled
  // event.
  stream_reset: std::cell::Cell<bool>,
  // Network watermark panics defer closing until a scheduled event or an enclosing hook returns.
  network_close_scheduled: std::cell::Cell<bool>,
  // Set before requesting a close (which can re-enter hooks), or on a connection-close event.
  network_close_started: std::cell::Cell<bool>,
  // Set when a panic in the listener `max_read_bytes` scheduled a close that the next
  // `on_scheduled` carries out.
  listener_close_scheduled: std::cell::Cell<bool>,
  // Set once the wrapper closed the listener socket, or Envoy is closing it.
  listener_close_started: std::cell::Cell<bool>,
}

enum CatchError {
  Panicked,
  Poisoned,
}

impl<F> CatchUnwind<F> {
  pub fn new(filter: F) -> Self {
    Self {
      filter,
      poisoned: std::cell::Cell::new(false),
      reset_scheduled: std::cell::Cell::new(false),
      stream_reset: std::cell::Cell::new(false),
      network_close_scheduled: std::cell::Cell::new(false),
      network_close_started: std::cell::Cell::new(false),
      listener_close_scheduled: std::cell::Cell::new(false),
      listener_close_started: std::cell::Cell::new(false),
    }
  }

  /// Runs `f` on the inner filter, catching any panic, for the request and response headers,
  /// body and trailers hooks, each of which applies its fail-closed action on `Err`.
  ///
  /// A call that returns normally after a nested hook of the same wrapper reset the stream or
  /// scheduled a reset fails closed too, so the status hook ends the stream itself rather than
  /// returning the filter's own status for a stream that is ending. Since every `Err` ends the
  /// stream, it also drops a reset that is still scheduled, which would otherwise reset the stream
  /// a second time.
  fn catch_ref<R>(&self, name: &str, f: impl FnOnce(&F) -> R) -> Result<R, ()> {
    let result = if self.poisoned.get() {
      Err(())
    } else {
      match std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| f(&self.filter))) {
        // The wrapper resets or schedules a reset only once it is poisoned, which it was not on
        // entry, so either one here comes from a nested hook of this call.
        Ok(_) if self.reset_scheduled.get() || self.stream_reset.get() => Err(()),
        Ok(val) => Ok(val),
        Err(panic) => {
          crate::envoy_log_error!(
            "{}: caught panic: {}",
            name,
            crate::panic_payload_to_string(panic)
          );
          self.poisoned.set(true);
          Err(())
        },
      }
    };
    if result.is_err() {
      self.reset_scheduled.set(false);
    }
    result
  }

  /// Runs `f` on the inner filter, reporting skip and panic separately, for the asynchronous,
  /// event and cleanup hooks that Envoy may still call after a prior fail-closed.
  fn catch_or_skip_ref<R>(&self, name: &str, f: impl FnOnce(&F) -> R) -> Result<R, CatchError> {
    if self.poisoned.get() {
      return Err(CatchError::Poisoned);
    }
    match std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| f(&self.filter))) {
      Ok(val) => Ok(val),
      Err(panic) => {
        crate::envoy_log_error!(
          "{}: caught panic: {}",
          name,
          crate::panic_payload_to_string(panic)
        );
        self.poisoned.set(true);
        Err(CatchError::Panicked)
      },
    }
  }

  /// Fails closed even if a nested hook caught the panic and the outer hook returned normally,
  /// so a panic while this call ran counts as its own. A previously poisoned wrapper is skipped.
  ///
  /// Used by the network hooks that close the connection and the listener hooks that close the
  /// socket, since Envoy can answer a call either makes with a hook of the same filter.
  fn catch_fail_closed<R>(&self, name: &str, f: impl FnOnce(&F) -> R) -> Result<R, CatchError> {
    let result = self.catch_or_skip_ref(name, f)?;
    if self.poisoned.get() {
      Err(CatchError::Panicked)
    } else {
      Ok(result)
    }
  }
}

use crate::abi;
use crate::buffer::EnvoyBuffer;
// ---------------------------------------------------------------------------
// HttpFilter
// ---------------------------------------------------------------------------
use crate::http::{EnvoyHttpFilter, EnvoyHttpFilterScheduler, HttpFilter};

/// Fail-closed 500 response sent when an HTTP filter panics on the request path.
pub(crate) fn send_500<EHF: EnvoyHttpFilter>(envoy: &mut EHF) {
  envoy.send_response(
    500,
    &[("content-type", b"text/plain")],
    Some(b"Internal Server Error: filter panic"),
    Some("dynamic_module_filter_panic"),
  );
}

/// Reset the stream when an HTTP filter panics on the response path.
/// We can't send a 500 at this point because response headers may already be sent downstream.
pub(crate) fn reset_stream<EHF: EnvoyHttpFilter>(envoy: &mut EHF) {
  envoy.reset_stream(
    abi::envoy_dynamic_module_type_http_filter_stream_reset_reason::LocalReset,
    "filter panic",
  );
}

impl<F> CatchUnwind<F> {
  /// Resets the HTTP stream from a scheduled event, which `on_scheduled` carries out once the
  /// current callback has returned.
  fn schedule_reset<EHF: EnvoyHttpFilter>(&self, envoy: &mut EHF) {
    self.reset_scheduled.set(true);
    envoy.new_scheduler().commit(0);
  }

  /// Resets the HTTP stream now, which takes over a reset that is still scheduled.
  fn reset_now<EHF: EnvoyHttpFilter>(&self, envoy: &mut EHF) {
    self.reset_scheduled.set(false);
    self.stream_reset.set(true);
    reset_stream(envoy);
  }
}

impl<EHF: EnvoyHttpFilter, F: HttpFilter<EHF>> HttpFilter<EHF> for CatchUnwind<F> {
  // Request-path panics: send a 500 local reply which terminates the downstream request.
  // sendLocalReply sets `sent_local_reply_` on the C++ side, preventing further filter
  // iteration on the request path. The `on_local_reply` callback is handled below.
  fn on_request_headers(
    &self,
    envoy_filter: &mut EHF,
    end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_headers_status {
    self
      .catch_ref("on_request_headers", |f| {
        f.on_request_headers(envoy_filter, end_of_stream)
      })
      .unwrap_or_else(|_| {
        send_500(envoy_filter);
        abi::envoy_dynamic_module_type_on_http_filter_request_headers_status::StopIteration
      })
  }

  fn on_request_body(
    &self,
    envoy_filter: &mut EHF,
    end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_body_status {
    self
      .catch_ref("on_request_body", |f| {
        f.on_request_body(envoy_filter, end_of_stream)
      })
      .unwrap_or_else(|_| {
        send_500(envoy_filter);
        abi::envoy_dynamic_module_type_on_http_filter_request_body_status::StopIterationNoBuffer
      })
  }

  fn on_request_trailers(
    &self,
    envoy_filter: &mut EHF,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status {
    self
      .catch_ref("on_request_trailers", |f| {
        f.on_request_trailers(envoy_filter)
      })
      .unwrap_or_else(|_| {
        send_500(envoy_filter);
        abi::envoy_dynamic_module_type_on_http_filter_request_trailers_status::StopIteration
      })
  }

  // Response-path panics: can't send a 500 because response headers may already be sent
  // downstream. Instead, reset the stream (LocalReset) which tears down the connection.
  fn on_response_headers(
    &self,
    envoy_filter: &mut EHF,
    end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_headers_status {
    self
      .catch_ref("on_response_headers", |f| {
        f.on_response_headers(envoy_filter, end_of_stream)
      })
      .unwrap_or_else(|_| {
        reset_stream(envoy_filter);
        abi::envoy_dynamic_module_type_on_http_filter_response_headers_status::StopIteration
      })
  }

  fn on_response_body(
    &self,
    envoy_filter: &mut EHF,
    end_of_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_body_status {
    self
      .catch_ref("on_response_body", |f| {
        f.on_response_body(envoy_filter, end_of_stream)
      })
      .unwrap_or_else(|_| {
        reset_stream(envoy_filter);
        abi::envoy_dynamic_module_type_on_http_filter_response_body_status::StopIterationNoBuffer
      })
  }

  fn on_response_trailers(
    &self,
    envoy_filter: &mut EHF,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_response_trailers_status {
    self
      .catch_ref("on_response_trailers", |f| {
        f.on_response_trailers(envoy_filter)
      })
      .unwrap_or_else(|_| {
        reset_stream(envoy_filter);
        abi::envoy_dynamic_module_type_on_http_filter_response_trailers_status::StopIteration
      })
  }

  // Void callbacks: cleanup/event notifications that Envoy may invoke after the stream is
  // already terminated. Safe to skip on a poisoned filter.
  fn on_stream_complete(&self, envoy_filter: &mut EHF) {
    let _ = self.catch_or_skip_ref("on_stream_complete", |f| f.on_stream_complete(envoy_filter));
  }

  fn on_http_callout_done(
    &self,
    envoy_filter: &mut EHF,
    callout_id: u64,
    result: abi::envoy_dynamic_module_type_http_callout_result,
    response_headers: Option<&[(EnvoyBuffer, EnvoyBuffer)]>,
    response_body: Option<&[EnvoyBuffer]>,
  ) {
    if matches!(
      self.catch_or_skip_ref("on_http_callout_done", |f| {
        f.on_http_callout_done(
          envoy_filter,
          callout_id,
          result,
          response_headers,
          response_body,
        )
      }),
      Err(CatchError::Panicked)
    ) {
      self.reset_now(envoy_filter);
    }
  }

  fn on_http_stream_headers(
    &self,
    envoy_filter: &mut EHF,
    stream_handle: u64,
    response_headers: &[(EnvoyBuffer, EnvoyBuffer)],
    end_stream: bool,
  ) {
    if matches!(
      self.catch_or_skip_ref("on_http_stream_headers", |f| {
        f.on_http_stream_headers(envoy_filter, stream_handle, response_headers, end_stream)
      }),
      Err(CatchError::Panicked)
    ) {
      self.reset_now(envoy_filter);
    }
  }

  fn on_http_stream_data(
    &self,
    envoy_filter: &mut EHF,
    stream_handle: u64,
    response_data: &[EnvoyBuffer],
    end_stream: bool,
  ) {
    if matches!(
      self.catch_or_skip_ref("on_http_stream_data", |f| {
        f.on_http_stream_data(envoy_filter, stream_handle, response_data, end_stream)
      }),
      Err(CatchError::Panicked)
    ) {
      self.reset_now(envoy_filter);
    }
  }

  fn on_http_stream_trailers(
    &self,
    envoy_filter: &mut EHF,
    stream_handle: u64,
    response_trailers: &[(EnvoyBuffer, EnvoyBuffer)],
  ) {
    if matches!(
      self.catch_or_skip_ref("on_http_stream_trailers", |f| {
        f.on_http_stream_trailers(envoy_filter, stream_handle, response_trailers)
      }),
      Err(CatchError::Panicked)
    ) {
      self.reset_now(envoy_filter);
    }
  }

  // The callout stream end hooks run before the module's send of the last data or reset of the
  // callout returns, which a watermark hook can make, so a panic in them schedules the reset, as
  // the watermark hooks do, rather than resetting the stream from inside that call. Envoy drops a
  // reset once the stream has completed.
  fn on_http_stream_complete(&self, envoy_filter: &mut EHF, stream_handle: u64) {
    if matches!(
      self.catch_or_skip_ref("on_http_stream_complete", |f| {
        f.on_http_stream_complete(envoy_filter, stream_handle)
      }),
      Err(CatchError::Panicked)
    ) {
      self.schedule_reset(envoy_filter);
    }
  }

  fn on_http_stream_reset(
    &self,
    envoy_filter: &mut EHF,
    stream_handle: u64,
    reset_reason: abi::envoy_dynamic_module_type_http_stream_reset_reason,
  ) {
    if matches!(
      self.catch_or_skip_ref("on_http_stream_reset", |f| {
        f.on_http_stream_reset(envoy_filter, stream_handle, reset_reason)
      }),
      Err(CatchError::Panicked)
    ) {
      self.schedule_reset(envoy_filter);
    }
  }

  fn on_scheduled(&self, envoy_filter: &mut EHF, event_id: u64) {
    match self.catch_or_skip_ref("on_scheduled", |f| f.on_scheduled(envoy_filter, event_id)) {
      Err(CatchError::Panicked) => self.reset_now(envoy_filter),
      Err(CatchError::Poisoned) if self.reset_scheduled.get() => self.reset_now(envoy_filter),
      _ => {},
    }
  }

  // The watermark hooks run inside the codec's write of the downstream stream, so a panic there
  // schedules the reset rather than resetting the stream under that write.
  fn on_downstream_above_write_buffer_high_watermark(&self, envoy_filter: &mut EHF) {
    if matches!(
      self.catch_or_skip_ref("on_downstream_above_write_buffer_high_watermark", |f| {
        f.on_downstream_above_write_buffer_high_watermark(envoy_filter)
      }),
      Err(CatchError::Panicked)
    ) {
      self.schedule_reset(envoy_filter);
    }
  }

  fn on_downstream_below_write_buffer_low_watermark(&self, envoy_filter: &mut EHF) {
    if matches!(
      self.catch_or_skip_ref("on_downstream_below_write_buffer_low_watermark", |f| {
        f.on_downstream_below_write_buffer_low_watermark(envoy_filter)
      }),
      Err(CatchError::Panicked)
    ) {
      self.schedule_reset(envoy_filter);
    }
  }

  // The upstream watermark hooks run inside the router's write of the upstream request, which can
  // be inside the filter chain, so a panic there schedules the reset as the downstream ones do.
  fn on_upstream_above_write_buffer_high_watermark(&self, envoy_filter: &mut EHF) {
    if matches!(
      self.catch_or_skip_ref("on_upstream_above_write_buffer_high_watermark", |f| {
        f.on_upstream_above_write_buffer_high_watermark(envoy_filter)
      }),
      Err(CatchError::Panicked)
    ) {
      self.schedule_reset(envoy_filter);
    }
  }

  fn on_upstream_below_write_buffer_low_watermark(&self, envoy_filter: &mut EHF) {
    if matches!(
      self.catch_or_skip_ref("on_upstream_below_write_buffer_low_watermark", |f| {
        f.on_upstream_below_write_buffer_low_watermark(envoy_filter)
      }),
      Err(CatchError::Panicked)
    ) {
      self.schedule_reset(envoy_filter);
    }
  }

  // on_local_reply is invoked synchronously by sendLocalReply (triggered by send_500 above),
  // so it may be called while the filter is already poisoned. Must not abort in that case.
  fn on_local_reply(
    &self,
    envoy_filter: &mut EHF,
    response_code: u32,
    details: EnvoyBuffer,
    reset_imminent: bool,
  ) -> abi::envoy_dynamic_module_type_on_http_filter_local_reply_status {
    // send_500 triggers sendLocalReply synchronously, so this may be invoked while the
    // filter is already poisoned.
    self
      .catch_or_skip_ref("on_local_reply", |f| {
        f.on_local_reply(envoy_filter, response_code, details, reset_imminent)
      })
      .unwrap_or(abi::envoy_dynamic_module_type_on_http_filter_local_reply_status::Continue)
  }
}

// ---------------------------------------------------------------------------
// NetworkFilter
// ---------------------------------------------------------------------------

use crate::network::{
  EnvoyNetworkFilter,
  EnvoyNetworkFilterScheduler,
  EnvoyNetworkFilterTimer,
  NetworkFilter,
};

impl<F> CatchUnwind<F> {
  fn schedule_network_close<ENF: EnvoyNetworkFilter>(&self, envoy: &mut ENF) {
    if !self.network_close_started.get() && !self.network_close_scheduled.replace(true) {
      envoy.new_scheduler().commit(0);
    }
  }

  /// Takes over a pending scheduled close. Set the guard before closing, since close can
  /// synchronously re-enter the wrapper through a connection event or watermark notification.
  /// Abort discards buffered output so a poisoned connection cannot wait on a stalled peer.
  fn close_network_now<ENF: EnvoyNetworkFilter>(&self, envoy: &mut ENF) {
    self.network_close_scheduled.set(false);
    if !self.network_close_started.replace(true) {
      envoy.close(abi::envoy_dynamic_module_type_network_connection_close_type::Abort);
    }
  }
}

impl<ENF: EnvoyNetworkFilter, F: NetworkFilter<ENF>> NetworkFilter<ENF> for CatchUnwind<F> {
  // Data-path panics: abort the connection without writing buffered output.
  // After close, Envoy fires on_event(LocalClose) and on_destroy as cleanup.
  fn on_new_connection(
    &self,
    envoy_filter: &mut ENF,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    self
      .catch_fail_closed("on_new_connection", |f| f.on_new_connection(envoy_filter))
      .unwrap_or_else(|_| {
        self.close_network_now(envoy_filter);
        abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
      })
  }

  fn on_read(
    &self,
    envoy_filter: &mut ENF,
    data_length: usize,
    end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    self
      .catch_fail_closed("on_read", |f| {
        f.on_read(envoy_filter, data_length, end_stream)
      })
      .unwrap_or_else(|_| {
        self.close_network_now(envoy_filter);
        abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
      })
  }

  fn on_write(
    &self,
    envoy_filter: &mut ENF,
    data_length: usize,
    end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    self
      .catch_fail_closed("on_write", |f| {
        f.on_write(envoy_filter, data_length, end_stream)
      })
      .unwrap_or_else(|_| {
        self.close_network_now(envoy_filter);
        abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
      })
  }

  // Void callbacks: event/cleanup notifications that Envoy may invoke after close.
  fn on_event(
    &self,
    envoy_filter: &mut ENF,
    event: abi::envoy_dynamic_module_type_network_connection_event,
  ) {
    if matches!(
      event,
      abi::envoy_dynamic_module_type_network_connection_event::LocalClose
        | abi::envoy_dynamic_module_type_network_connection_event::RemoteClose
    ) {
      self.network_close_scheduled.set(false);
      self.network_close_started.set(true);
    }
    if matches!(
      self.catch_or_skip_ref("on_event", |f| f.on_event(envoy_filter, event)),
      Err(CatchError::Panicked)
    ) {
      self.schedule_network_close(envoy_filter);
    }
  }

  fn on_http_callout_done(
    &self,
    envoy_filter: &mut ENF,
    callout_id: u64,
    result: abi::envoy_dynamic_module_type_http_callout_result,
    headers: Vec<(EnvoyBuffer, EnvoyBuffer)>,
    body_chunks: Vec<EnvoyBuffer>,
  ) {
    if matches!(
      self.catch_fail_closed("on_http_callout_done", |f| {
        f.on_http_callout_done(envoy_filter, callout_id, result, headers, body_chunks)
      }),
      Err(CatchError::Panicked)
    ) {
      self.close_network_now(envoy_filter);
    }
  }

  fn on_destroy(&self, envoy_filter: &mut ENF) {
    let _ = self.catch_or_skip_ref("on_destroy", |f| f.on_destroy(envoy_filter));
  }

  fn on_scheduled(&self, envoy_filter: &mut ENF, event_id: u64) {
    if self.network_close_scheduled.get() {
      self.close_network_now(envoy_filter);
      return;
    }
    if matches!(
      self.catch_fail_closed("on_scheduled", |f| f.on_scheduled(envoy_filter, event_id)),
      Err(CatchError::Panicked)
    ) {
      self.close_network_now(envoy_filter);
    }
  }

  // These callbacks run during write-buffer changes, so defer a close until the notification
  // unwinds. An enclosing data or async hook can take over the close as soon as it returns.
  fn on_above_write_buffer_high_watermark(&self, envoy_filter: &mut ENF) {
    if matches!(
      self.catch_or_skip_ref("on_above_write_buffer_high_watermark", |f| {
        f.on_above_write_buffer_high_watermark(envoy_filter)
      }),
      Err(CatchError::Panicked)
    ) {
      self.schedule_network_close(envoy_filter);
    }
  }

  fn on_below_write_buffer_low_watermark(&self, envoy_filter: &mut ENF) {
    if matches!(
      self.catch_or_skip_ref("on_below_write_buffer_low_watermark", |f| {
        f.on_below_write_buffer_low_watermark(envoy_filter)
      }),
      Err(CatchError::Panicked)
    ) {
      self.schedule_network_close(envoy_filter);
    }
  }

  fn on_write_buffer_drained(&self, envoy_filter: &mut ENF) {
    if matches!(
      self.catch_fail_closed("on_write_buffer_drained", |f| {
        f.on_write_buffer_drained(envoy_filter)
      }),
      Err(CatchError::Panicked)
    ) {
      self.close_network_now(envoy_filter);
    }
  }

  fn on_timer_fired(&self, envoy_filter: &mut ENF, timer: &dyn EnvoyNetworkFilterTimer) {
    if matches!(
      self.catch_fail_closed("on_timer_fired", |f| f.on_timer_fired(envoy_filter, timer)),
      Err(CatchError::Panicked)
    ) {
      self.close_network_now(envoy_filter);
    }
  }
}

// ---------------------------------------------------------------------------
// ListenerFilter
// ---------------------------------------------------------------------------

use crate::listener::{EnvoyListenerFilter, EnvoyListenerFilterScheduler, ListenerFilter};

impl<F> CatchUnwind<F> {
  /// Closes the socket and ends the filter chain, once. The filter may have closed the socket
  /// itself before it failed, which the wrapper cannot see, and Envoy skips a second close.
  /// Outside of `on_accept` and `on_data`, closing the socket alone would leave the connection to
  /// the listener filter timeout. Inside them, ending the chain replaces a successful continue that
  /// the hook asked for before it failed, which Envoy applies once the hook returns.
  fn reject_listener_connection<ELF: EnvoyListenerFilter>(&self, envoy_filter: &mut ELF) {
    if !self.listener_close_started.replace(true) {
      envoy_filter.close_socket(Some("filter panic"));
      envoy_filter.continue_filter_chain(false);
    }
  }
}

impl<ELF: EnvoyListenerFilter, F: ListenerFilter<ELF>> ListenerFilter<ELF> for CatchUnwind<F> {
  // Status-returning hooks: close the socket to reject the connection immediately. Envoy answers
  // `EnvoyListenerFilter::max_read_bytes` with the module's own `max_read_bytes` hook, so a panic
  // there poisons the wrapper while one of these hooks is still running and it fails closed too.
  fn on_accept(
    &self,
    envoy_filter: &mut ELF,
  ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
    self
      .catch_fail_closed("on_accept", |f| f.on_accept(envoy_filter))
      .unwrap_or_else(|_| {
        self.reject_listener_connection(envoy_filter);
        abi::envoy_dynamic_module_type_on_listener_filter_status::StopIteration
      })
  }

  fn on_data(
    &self,
    envoy_filter: &mut ELF,
    data_length: usize,
  ) -> abi::envoy_dynamic_module_type_on_listener_filter_status {
    self
      .catch_fail_closed("on_data", |f| f.on_data(envoy_filter, data_length))
      .unwrap_or_else(|_| {
        self.reject_listener_connection(envoy_filter);
        abi::envoy_dynamic_module_type_on_listener_filter_status::StopIteration
      })
  }

  // A panic here means we cannot know how many bytes the filter wants: return 0 so the
  // filter does not receive any data. Envoy may be in the middle of setting up the read, so
  // schedule the close instead of closing the socket under it. A hook that asked for the limit
  // takes over the close as soon as it returns.
  fn max_read_bytes(&self, envoy_filter: &mut ELF) -> usize {
    match self.catch_or_skip_ref("max_read_bytes", |f| f.max_read_bytes(envoy_filter)) {
      Ok(limit) => limit,
      Err(CatchError::Panicked) => {
        self.listener_close_scheduled.set(true);
        envoy_filter.new_scheduler().commit(0);
        0
      },
      Err(CatchError::Poisoned) => 0,
    }
  }

  // Envoy closes the socket as soon as this returns, so a panic here has nothing left to close.
  fn on_close(&self, envoy_filter: &mut ELF) {
    self.listener_close_started.set(true);
    let _ = self.catch_or_skip_ref("on_close", |f| f.on_close(envoy_filter));
  }

  fn on_http_callout_done(
    &self,
    envoy_filter: &mut ELF,
    callout_id: u64,
    result: abi::envoy_dynamic_module_type_http_callout_result,
    response_headers: Vec<(EnvoyBuffer, EnvoyBuffer)>,
    response_body: Vec<EnvoyBuffer>,
  ) {
    if matches!(
      self.catch_fail_closed("on_http_callout_done", |f| {
        f.on_http_callout_done(
          envoy_filter,
          callout_id,
          result,
          response_headers,
          response_body,
        )
      }),
      Err(CatchError::Panicked)
    ) {
      self.reject_listener_connection(envoy_filter);
    }
  }

  fn on_scheduled(&self, envoy_filter: &mut ELF, event_id: u64) {
    if self.listener_close_scheduled.get() {
      self.reject_listener_connection(envoy_filter);
      return;
    }
    if matches!(
      self.catch_fail_closed("on_scheduled", |f| f.on_scheduled(envoy_filter, event_id)),
      Err(CatchError::Panicked)
    ) {
      self.reject_listener_connection(envoy_filter);
    }
  }
}
